#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "raftkv/net/event_loop.h"
#include "raftproxy/coro/task.h"
#include "raftproxy/protocol/resp_value.h"
#include "raftproxy/server/session_handler.h"
#include "../../src/server/pipeline_dispatcher.h"

namespace raftproxy {
namespace {

using namespace std::chrono_literals;

// 在独立线程中运行 EventLoop，供 PipelineDispatcher 绑定。
class LoopThread {
 public:
  LoopThread() {
    std::promise<raftkv::EventLoop*> ready;
    std::future<raftkv::EventLoop*> ready_future = ready.get_future();
    thread_ = std::thread([this, &ready] {
      raftkv::EventLoop loop;
      loop_ = &loop;
      ready.set_value(&loop);
      loop.Loop();
      finished_.store(true, std::memory_order_release);
    });
    ready_future.wait();
  }

  ~LoopThread() {
    if (thread_.joinable()) {
      if (!finished_.load(std::memory_order_acquire)) {
        loop_->Quit();
      }
      thread_.join();
    }
  }

  LoopThread(const LoopThread&) = delete;
  LoopThread& operator=(const LoopThread&) = delete;

  raftkv::EventLoop* Get() const { return loop_; }

 private:
  raftkv::EventLoop* loop_ = nullptr;
  std::thread thread_;
  std::atomic<bool> finished_{false};
};

template <typename Fn>
auto OnLoop(raftkv::EventLoop* loop, Fn&& fn)
    -> std::invoke_result_t<std::decay_t<Fn>> {
  using Result = std::invoke_result_t<std::decay_t<Fn>>;
  auto callable =
      std::make_shared<std::decay_t<Fn>>(std::forward<Fn>(fn));
  auto promise = std::make_shared<std::promise<Result>>();
  std::future<Result> future = promise->get_future();
  loop->QueueInLoop([callable, promise]() mutable {
    try {
      if constexpr (std::is_void_v<Result>) {
        (*callable)();
        promise->set_value();
      } else {
        promise->set_value((*callable)());
      }
    } catch (...) {
      promise->set_exception(std::current_exception());
    }
  });
  return future.get();
}

template <typename Predicate>
void WaitUntilOnLoop(raftkv::EventLoop* loop,
                     Predicate predicate,
                     int timeout_ms = 2000) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (OnLoop(loop, [&] { return predicate(); })) {
      return;
    }
    std::this_thread::sleep_for(1ms);
  }
  FAIL() << "等待条件超时";
}

template <typename Predicate>
bool WaitForMain(Predicate predicate, int timeout_ms = 2000) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(1ms);
  }
  return false;
}

RespValue MakeBulk(std::string text) {
  RespValue value;
  value.type = RespType::kBulkString;
  value.text = std::move(text);
  return value;
}

RespValue MakeCommand(std::string name, int id) {
  RespValue command;
  command.type = RespType::kArray;
  command.elements.push_back(MakeBulk(std::move(name)));
  command.elements.push_back(MakeBulk(std::to_string(id)));
  return command;
}

RespValue MakeCommandWithFirstArg(RespValue name, int id = 0) {
  RespValue command;
  command.type = RespType::kArray;
  command.elements.push_back(std::move(name));
  command.elements.push_back(MakeBulk(std::to_string(id)));
  return command;
}

int CommandId(const RespValue& command) {
  if (command.elements.size() < 2) {
    throw std::logic_error("测试命令缺少 id");
  }
  return std::stoi(command.elements[1].text);
}

// 收集 on_response 回调输出，主线程与 loop 线程共享。
class ResponseCollector {
 public:
  void Add(const RespValue& response) {
    std::lock_guard<std::mutex> lock(mutex_);
    responses_.push_back(response);
    cv_.notify_all();
  }

  bool WaitForSize(std::size_t expected, int timeout_ms = 3000) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] {
      return responses_.size() >= expected;
    });
  }

  std::size_t Size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return responses_.size();
  }

  std::vector<RespValue> Snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return responses_;
  }

 private:
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::vector<RespValue> responses_;
};

// 可手动控制完成顺序的 SessionHandler。
class ManualHandler final : public SessionHandler {
 public:
  Task<RespValue> Execute(const RespValue& command) override {
    const int id = CommandId(command);
    start_order_.push_back(id);
    ++active_;
    if (active_ > max_active_) {
      max_active_ = active_;
    }
    co_return co_await GateAwaiter{this, id};
  }

  void Complete(int id, RespValue response) {
    auto it = handles_.find(id);
    if (it == handles_.end()) {
      throw std::logic_error("ManualHandler: 命令尚未启动");
    }
    std::coroutine_handle<> handle = it->second;
    handles_.erase(it);
    results_[id] = std::move(response);
    if (active_ > 0) {
      --active_;
    }
    handle.resume();
  }

  bool HasStarted(int id) const {
    for (int started : start_order_) {
      if (started == id) {
        return true;
      }
    }
    return false;
  }

  std::vector<int> StartOrder() const { return start_order_; }
  std::size_t MaxActive() const { return max_active_; }

 private:
  struct GateAwaiter {
    ManualHandler* handler;
    int id;

    bool await_ready() const noexcept { return false; }

    void await_suspend(std::coroutine_handle<> handle) {
      handler->handles_[id] = handle;
    }

    RespValue await_resume() {
      return std::move(handler->results_[id]);
    }
  };

  std::vector<int> start_order_;
  std::map<int, std::coroutine_handle<>> handles_;
  std::map<int, RespValue> results_;
  std::size_t active_ = 0;
  std::size_t max_active_ = 0;
};

// 同步立即完成的 SessionHandler，可按 id 注入动作或异常。
class SyncHandler final : public SessionHandler {
 public:
  std::function<RespValue(int)> action;
  std::vector<int> start_order;

  Task<RespValue> Execute(const RespValue& command) override {
    const int id = CommandId(command);
    start_order.push_back(id);
    ++active_;
    if (active_ > max_active_) {
      max_active_ = active_;
    }
    RespValue response;
    try {
      response = action ? action(id) : MakeSimpleOk();
    } catch (...) {
      --active_;
      throw;
    }
    --active_;
    co_return response;
  }

  std::size_t active_ = 0;
  std::size_t max_active_ = 0;
};

struct DispatcherSnapshot {
  std::size_t in_flight = 0;
  std::size_t running = 0;
  std::size_t pending_commands = 0;
  std::size_t pending_bytes = 0;
  bool concurrent = false;
  bool drained = false;
  bool paused = false;
};

DispatcherSnapshot Snapshot(const PipelineDispatcher& dispatcher) {
  return DispatcherSnapshot{
      dispatcher.InFlightCount(),
      dispatcher.RunningCount(),
      dispatcher.PendingCommandCount(),
      dispatcher.PendingResponseBytes(),
      dispatcher.IsConcurrentModeActive(),
      dispatcher.IsDrained(),
      dispatcher.IsPaused(),
  };
}

void CloseAndJoin(raftkv::EventLoop* loop,
                  std::unique_ptr<PipelineDispatcher>& dispatcher) {
  OnLoop(loop, [&] {
    if (!dispatcher) {
      return;
    }
    dispatcher->Close();
#if RAFTPROXY_USE_TE_CORO
    auto driver = DriveTask(dispatcher->Join());
    driver.Resume();
    if (!driver.Done()) {
      throw std::runtime_error("PipelineDispatcher::Join 未完成");
    }
    std::move(driver).Result();
#endif
    dispatcher.reset();
  });
}

TEST(PipelineDispatcherTest, ReadOnlyCommandWhitelistAndBarriers) {
  const char* allowed[] = {"GET", "get", "GeT", "MGET", "mget",
                           "PING", "ping", "INFO", "info"};
  for (const char* name : allowed) {
    EXPECT_TRUE(IsPipelineReadOnlyCommand(
        MakeCommandWithFirstArg(MakeBulk(name))));
  }
  // SimpleString 作为命令名同样允许。
  RespValue simple_get;
  simple_get.type = RespType::kSimpleString;
  simple_get.text = "get";
  EXPECT_TRUE(IsPipelineReadOnlyCommand(
      MakeCommandWithFirstArg(simple_get)));

  const char* barriers[] = {"SET", "DEL", "MSET", "SCAN", "RSCAN", "MULTI",
                            "BEGIN", "EXEC", "COMMIT", "DISCARD", "ROLLBACK",
                            "AUTH", "UNKNOWN", "", " GET"};
  for (const char* name : barriers) {
    EXPECT_FALSE(IsPipelineReadOnlyCommand(
        MakeCommandWithFirstArg(MakeBulk(name))))
        << "命令应作为顺序屏障: " << name;
  }

  // 非数组、空数组、非法首元素类型均视为屏障。
  RespValue not_array = MakeBulk("GET");
  EXPECT_FALSE(IsPipelineReadOnlyCommand(not_array));

  RespValue empty_array;
  empty_array.type = RespType::kArray;
  EXPECT_FALSE(IsPipelineReadOnlyCommand(empty_array));

  RespValue integer_name;
  integer_name.type = RespType::kInteger;
  integer_name.integer = 1;
  EXPECT_FALSE(IsPipelineReadOnlyCommand(
      MakeCommandWithFirstArg(integer_name)));

  RespValue error_name;
  error_name.type = RespType::kError;
  error_name.text = "GET";
  EXPECT_FALSE(IsPipelineReadOnlyCommand(
      MakeCommandWithFirstArg(error_name)));

  RespValue null_name;
  null_name.type = RespType::kNull;
  EXPECT_FALSE(IsPipelineReadOnlyCommand(
      MakeCommandWithFirstArg(null_name)));

  RespValue array_name;
  array_name.type = RespType::kArray;
  EXPECT_FALSE(IsPipelineReadOnlyCommand(
      MakeCommandWithFirstArg(array_name)));
}

TEST(PipelineDispatcherTest, EstimateRespResponseBytesBasicsAndNested) {
  RespValue simple;
  simple.type = RespType::kSimpleString;
  simple.text = "OK";
  EXPECT_EQ(EstimateRespResponseBytes(simple), 5U);

  RespValue error;
  error.type = RespType::kError;
  error.text = "ERR x";
  EXPECT_EQ(EstimateRespResponseBytes(error), 8U);

  RespValue integer;
  integer.type = RespType::kInteger;
  integer.integer = 0;
  EXPECT_EQ(EstimateRespResponseBytes(integer), 4U);
  integer.integer = 42;
  EXPECT_EQ(EstimateRespResponseBytes(integer), 5U);
  integer.integer = -42;
  EXPECT_EQ(EstimateRespResponseBytes(integer), 6U);

  RespValue null_value;
  null_value.type = RespType::kNull;
  EXPECT_EQ(EstimateRespResponseBytes(null_value), 5U);

  EXPECT_EQ(EstimateRespResponseBytes(MakeBulk("hello")), 11U);
  EXPECT_EQ(EstimateRespResponseBytes(MakeBulk("")), 6U);
  EXPECT_EQ(EstimateRespResponseBytes(MakeBulk("abcdefghij")), 17U);

  RespValue empty_array;
  empty_array.type = RespType::kArray;
  EXPECT_EQ(EstimateRespResponseBytes(empty_array), 4U);

  // *3\r\n(4) + $1\r\na\r\n(7) + :1\r\n(4) + +OK\r\n(5) = 20
  RespValue array;
  array.type = RespType::kArray;
  array.elements.push_back(MakeBulk("a"));
  RespValue one;
  one.type = RespType::kInteger;
  one.integer = 1;
  array.elements.push_back(one);
  RespValue ok;
  ok.type = RespType::kSimpleString;
  ok.text = "OK";
  array.elements.push_back(ok);
  EXPECT_EQ(EstimateRespResponseBytes(array), 20U);

  // 嵌套: 外层 *2\r\n(4) + 内层 *1\r\n(4)+$1\r\nx\r\n(7) + $2\r\nhi\r\n(8)
  // = 23
  RespValue inner;
  inner.type = RespType::kArray;
  inner.elements.push_back(MakeBulk("x"));
  RespValue nested;
  nested.type = RespType::kArray;
  nested.elements.push_back(std::move(inner));
  nested.elements.push_back(MakeBulk("hi"));
  EXPECT_EQ(EstimateRespResponseBytes(nested), 23U);
}

TEST(PipelineDispatcherTest, InvalidConstructorArgumentsThrow) {
  SyncHandler handler;
  LoopThread loop_thread;
  raftkv::EventLoop* loop = loop_thread.Get();
  ResponseCallback callback = [](const RespValue&) {};

  EXPECT_THROW(PipelineDispatcher(nullptr, &handler, callback),
               std::invalid_argument);
  EXPECT_THROW(PipelineDispatcher(loop, nullptr, callback),
               std::invalid_argument);
  EXPECT_THROW(PipelineDispatcher(loop, &handler, ResponseCallback{}),
               std::invalid_argument);

  PipelineDispatcherOptions zero_depth;
  zero_depth.max_pipeline_depth = 0;
  EXPECT_THROW(PipelineDispatcher(loop, &handler, callback, zero_depth),
               std::invalid_argument);

  PipelineDispatcherOptions zero_bytes;
  zero_bytes.max_pending_response_bytes = 0;
  EXPECT_THROW(PipelineDispatcher(loop, &handler, callback, zero_bytes),
               std::invalid_argument);
}

TEST(PipelineDispatcherTest, ConcurrentReadOnlyResponsesPreserveOrder) {
  ManualHandler handler;
  ResponseCollector collector;
  LoopThread loop_thread;
  raftkv::EventLoop* loop = loop_thread.Get();

  PipelineDispatcherOptions options;
  options.max_pipeline_depth = 16;
  options.max_pending_response_bytes = 1U << 20;
  std::unique_ptr<PipelineDispatcher> dispatcher;
  OnLoop(loop, [&] {
    dispatcher = std::make_unique<PipelineDispatcher>(
        loop, &handler,
        [&collector](const RespValue& response) { collector.Add(response); },
        options);
  });

  OnLoop(loop, [&] {
    for (int id = 1; id <= 5; ++id) {
      dispatcher->Submit(MakeCommand("GET", id));
    }
  });

#if RAFTPROXY_USE_TE_CORO
  auto initial = OnLoop(loop, [&] {
    return std::make_tuple(Snapshot(*dispatcher), handler.StartOrder(),
                           handler.MaxActive());
  });
  const DispatcherSnapshot& initial_state = std::get<0>(initial);
  EXPECT_TRUE(initial_state.concurrent);
  EXPECT_EQ(std::get<1>(initial),
            (std::vector<int>{1, 2, 3, 4, 5}));
  EXPECT_GT(std::get<2>(initial), 1U);
  EXPECT_EQ(initial_state.in_flight, 5U);
  EXPECT_EQ(initial_state.running, 5U);
  EXPECT_EQ(initial_state.pending_commands, 0U);

  // 先唤醒 5..2：队头 1 未完成，任何响应不得刷出。
  for (int id = 5; id >= 2; --id) {
    OnLoop(loop, [&] {
      handler.Complete(id, MakeBulk("v" + std::to_string(id)));
    });
  }
  EXPECT_EQ(collector.Size(), 0U);
  auto mid = OnLoop(loop, [&] { return Snapshot(*dispatcher); });
  EXPECT_GT(mid.pending_bytes, 0U);
  EXPECT_EQ(mid.running, 1U);

  OnLoop(loop, [&] { handler.Complete(1, MakeBulk("v1")); });
#else
  auto initial = OnLoop(loop, [&] {
    return std::make_tuple(Snapshot(*dispatcher), handler.StartOrder(),
                           handler.MaxActive());
  });
  const DispatcherSnapshot& initial_state = std::get<0>(initial);
  EXPECT_FALSE(initial_state.concurrent);
  EXPECT_EQ(std::get<1>(initial), (std::vector<int>{1}));
  EXPECT_EQ(std::get<2>(initial), 1U);
  EXPECT_EQ(initial_state.in_flight, 1U);
  EXPECT_EQ(initial_state.running, 1U);
  EXPECT_EQ(initial_state.pending_commands, 4U);

  for (int id = 1; id <= 5; ++id) {
    WaitUntilOnLoop(loop, [&] { return handler.HasStarted(id); });
    OnLoop(loop, [&] {
      handler.Complete(id, MakeBulk("v" + std::to_string(id)));
    });
    EXPECT_TRUE(collector.WaitForSize(static_cast<std::size_t>(id)));
  }
  auto final_state = OnLoop(loop, [&] {
    return std::make_tuple(Snapshot(*dispatcher), handler.StartOrder(),
                           handler.MaxActive());
  });
  EXPECT_FALSE(std::get<0>(final_state).concurrent);
  EXPECT_EQ(std::get<1>(final_state),
            (std::vector<int>{1, 2, 3, 4, 5}));
  EXPECT_EQ(std::get<2>(final_state), 1U);
  EXPECT_TRUE(std::get<0>(final_state).drained);
#endif

  EXPECT_TRUE(collector.WaitForSize(5));
  const std::vector<RespValue> responses = collector.Snapshot();
  ASSERT_EQ(responses.size(), 5U);
  for (int id = 1; id <= 5; ++id) {
    EXPECT_EQ(responses[static_cast<std::size_t>(id - 1)].text,
              "v" + std::to_string(id));
  }
  auto drained = OnLoop(loop, [&] { return Snapshot(*dispatcher); });
  EXPECT_TRUE(drained.drained);
  EXPECT_EQ(drained.pending_bytes, 0U);

  CloseAndJoin(loop, dispatcher);
}

TEST(PipelineDispatcherTest, SetThenGetPreservesReadYourWrites) {
  std::string value = "old";
  SyncHandler handler;
  handler.action = [&value](int id) {
    if (id == 1) {
      value = "new";
      return MakeSimpleOk();
    }
    return MakeBulk(value);
  };
  ResponseCollector collector;
  LoopThread loop_thread;
  raftkv::EventLoop* loop = loop_thread.Get();

  std::unique_ptr<PipelineDispatcher> dispatcher;
  OnLoop(loop, [&] {
    dispatcher = std::make_unique<PipelineDispatcher>(
        loop, &handler,
        [&collector](const RespValue& response) { collector.Add(response); });
    dispatcher->Submit(MakeCommand("SET", 1));
    dispatcher->Submit(MakeCommand("GET", 2));
  });

  EXPECT_TRUE(collector.WaitForSize(2));
  const std::vector<RespValue> responses = collector.Snapshot();
  ASSERT_EQ(responses.size(), 2U);
  EXPECT_EQ(responses[0].type, RespType::kSimpleString);
  EXPECT_EQ(responses[0].text, "OK");
  EXPECT_EQ(responses[1].type, RespType::kBulkString);
  EXPECT_EQ(responses[1].text, "new");

  auto snapshot = OnLoop(loop, [&] {
    return std::make_tuple(handler.start_order, handler.max_active_,
                           Snapshot(*dispatcher));
  });
  EXPECT_EQ(std::get<0>(snapshot), (std::vector<int>{1, 2}));
  EXPECT_EQ(std::get<1>(snapshot), 1U);
  EXPECT_TRUE(std::get<2>(snapshot).drained);

  CloseAndJoin(loop, dispatcher);
}

TEST(PipelineDispatcherTest, MultiSetExecBarriersDoNotInterleave) {
  ManualHandler handler;
  ResponseCollector collector;
  LoopThread loop_thread;
  raftkv::EventLoop* loop = loop_thread.Get();

  std::unique_ptr<PipelineDispatcher> dispatcher;
  OnLoop(loop, [&] {
    dispatcher = std::make_unique<PipelineDispatcher>(
        loop, &handler,
        [&collector](const RespValue& response) { collector.Add(response); });
    dispatcher->Submit(MakeCommand("GET", 1));
    dispatcher->Submit(MakeCommand("MULTI", 2));
    dispatcher->Submit(MakeCommand("SET", 3));
    dispatcher->Submit(MakeCommand("EXEC", 4));
  });

  for (int id = 1; id <= 4; ++id) {
    WaitUntilOnLoop(loop, [&] { return handler.HasStarted(id); });
    auto state = OnLoop(loop, [&] {
      return std::make_tuple(handler.StartOrder(), Snapshot(*dispatcher));
    });
    const std::vector<int>& starts = std::get<0>(state);
    ASSERT_EQ(starts.size(), static_cast<std::size_t>(id));
    for (int i = 1; i <= id; ++i) {
      EXPECT_EQ(starts[static_cast<std::size_t>(i - 1)], i);
    }
    EXPECT_EQ(std::get<1>(state).running, 1U);
    OnLoop(loop, [&] {
      handler.Complete(id, MakeBulk("r" + std::to_string(id)));
    });
    EXPECT_TRUE(collector.WaitForSize(static_cast<std::size_t>(id)));
  }

  auto final_state = OnLoop(loop, [&] {
    return std::make_tuple(handler.StartOrder(), handler.MaxActive(),
                           Snapshot(*dispatcher));
  });
  EXPECT_EQ(std::get<0>(final_state), (std::vector<int>{1, 2, 3, 4}));
  EXPECT_EQ(std::get<1>(final_state), 1U);
  EXPECT_TRUE(std::get<2>(final_state).drained);

  CloseAndJoin(loop, dispatcher);
}

TEST(PipelineDispatcherTest, TransactionActiveForcesReadOnlySerial) {
  ManualHandler handler;
  ResponseCollector collector;
  LoopThread loop_thread;
  raftkv::EventLoop* loop = loop_thread.Get();

  std::unique_ptr<PipelineDispatcher> dispatcher;
  OnLoop(loop, [&] {
    dispatcher = std::make_unique<PipelineDispatcher>(
        loop, &handler,
        [&collector](const RespValue& response) { collector.Add(response); },
        PipelineDispatcherOptions{},
        BoolPredicate{}, [] { return true; });
    for (int id = 1; id <= 3; ++id) {
      dispatcher->Submit(MakeCommand("GET", id));
    }
  });

  for (int id = 1; id <= 3; ++id) {
    WaitUntilOnLoop(loop, [&] { return handler.HasStarted(id); });
    auto state = OnLoop(loop, [&] {
      return std::make_tuple(handler.StartOrder(), Snapshot(*dispatcher));
    });
    ASSERT_EQ(std::get<0>(state).size(), static_cast<std::size_t>(id));
    EXPECT_EQ(std::get<0>(state).back(), id);
    EXPECT_EQ(std::get<1>(state).running, 1U);
    OnLoop(loop, [&] {
      handler.Complete(id, MakeBulk("v" + std::to_string(id)));
    });
    EXPECT_TRUE(collector.WaitForSize(static_cast<std::size_t>(id)));
  }

  auto final_state = OnLoop(loop, [&] {
    return std::make_tuple(handler.StartOrder(), handler.MaxActive(),
                           Snapshot(*dispatcher));
  });
  EXPECT_EQ(std::get<0>(final_state), (std::vector<int>{1, 2, 3}));
  EXPECT_EQ(std::get<1>(final_state), 1U);
  EXPECT_TRUE(std::get<2>(final_state).drained);

  CloseAndJoin(loop, dispatcher);
}

TEST(PipelineDispatcherTest, UnauthenticatedAndAuthBarrierKeepSerial) {
  ManualHandler handler;
  ResponseCollector collector;
  LoopThread loop_thread;
  raftkv::EventLoop* loop = loop_thread.Get();

  std::unique_ptr<PipelineDispatcher> dispatcher;
  OnLoop(loop, [&] {
    dispatcher = std::make_unique<PipelineDispatcher>(
        loop, &handler,
        [&collector](const RespValue& response) { collector.Add(response); },
        PipelineDispatcherOptions{},
        [] { return false; }, BoolPredicate{});
    dispatcher->Submit(MakeCommand("GET", 1));
    dispatcher->Submit(MakeCommand("GET", 2));
    dispatcher->Submit(MakeCommand("AUTH", 3));
    dispatcher->Submit(MakeCommand("GET", 4));
  });

  for (int id = 1; id <= 4; ++id) {
    WaitUntilOnLoop(loop, [&] { return handler.HasStarted(id); });
    auto state = OnLoop(loop, [&] {
      return std::make_tuple(handler.StartOrder(), Snapshot(*dispatcher));
    });
    ASSERT_EQ(std::get<0>(state).size(), static_cast<std::size_t>(id));
    EXPECT_EQ(std::get<0>(state).back(), id);
    EXPECT_EQ(std::get<1>(state).running, 1U);
    OnLoop(loop, [&] {
      handler.Complete(id, MakeBulk("v" + std::to_string(id)));
    });
    EXPECT_TRUE(collector.WaitForSize(static_cast<std::size_t>(id)));
  }

  auto final_state = OnLoop(loop, [&] {
    return std::make_tuple(handler.StartOrder(), handler.MaxActive(),
                           Snapshot(*dispatcher));
  });
  EXPECT_EQ(std::get<0>(final_state), (std::vector<int>{1, 2, 3, 4}));
  EXPECT_EQ(std::get<1>(final_state), 1U);
  EXPECT_TRUE(std::get<2>(final_state).drained);

  CloseAndJoin(loop, dispatcher);
}

TEST(PipelineDispatcherTest, PendingResponseByteLimitPreventsHeadOfLineOom) {
  ManualHandler handler;
  ResponseCollector collector;
  LoopThread loop_thread;
  raftkv::EventLoop* loop = loop_thread.Get();

  PipelineDispatcherOptions options;
  options.max_pipeline_depth = 16;
  options.max_pending_response_bytes = 64;
  std::unique_ptr<PipelineDispatcher> dispatcher;
  OnLoop(loop, [&] {
    dispatcher = std::make_unique<PipelineDispatcher>(
        loop, &handler,
        [&collector](const RespValue& response) { collector.Add(response); },
        options);
  });

#if RAFTPROXY_USE_TE_CORO
  const std::string large_text(200, 'x');
  OnLoop(loop, [&] {
    dispatcher->Submit(MakeCommand("GET", 1));
    dispatcher->Submit(MakeCommand("GET", 2));
  });

  // 队头 1 阻塞时，2 的大响应滞留并超出字节上限。
  OnLoop(loop, [&] { handler.Complete(2, MakeBulk(large_text)); });
  auto after_big = OnLoop(loop, [&] { return Snapshot(*dispatcher); });
  EXPECT_EQ(collector.Size(), 0U);
  EXPECT_GT(after_big.pending_bytes, 64U);
  EXPECT_EQ(after_big.running, 1U);

  // 后续命令因字节上限暂停派发。
  OnLoop(loop, [&] {
    dispatcher->Submit(MakeCommand("GET", 3));
    dispatcher->Submit(MakeCommand("GET", 4));
  });
  auto blocked = OnLoop(loop, [&] {
    return std::make_tuple(Snapshot(*dispatcher), handler.StartOrder());
  });
  EXPECT_EQ(std::get<1>(blocked), (std::vector<int>{1, 2}));
  EXPECT_EQ(std::get<0>(blocked).pending_commands, 2U);
  EXPECT_EQ(std::get<0>(blocked).running, 1U);
  EXPECT_EQ(std::get<0>(blocked).in_flight, 2U);

  // 释放队头后按序刷出 1、2 并恢复派发 3、4。
  OnLoop(loop, [&] { handler.Complete(1, MakeBulk("v1")); });
  EXPECT_TRUE(collector.WaitForSize(2));
  WaitUntilOnLoop(loop, [&] { return handler.HasStarted(4); });

  OnLoop(loop, [&] { handler.Complete(4, MakeBulk("v4")); });
  OnLoop(loop, [&] { handler.Complete(3, MakeBulk("v3")); });
  EXPECT_TRUE(collector.WaitForSize(4));

  auto final_state = OnLoop(loop, [&] { return Snapshot(*dispatcher); });
  EXPECT_EQ(final_state.pending_bytes, 0U);
  EXPECT_EQ(final_state.pending_commands, 0U);
  EXPECT_EQ(final_state.in_flight, 0U);
  EXPECT_TRUE(final_state.drained);

  const std::vector<RespValue> responses = collector.Snapshot();
  ASSERT_EQ(responses.size(), 4U);
  EXPECT_EQ(responses[0].text, "v1");
  EXPECT_EQ(responses[1].text, large_text);
  EXPECT_EQ(responses[2].text, "v3");
  EXPECT_EQ(responses[3].text, "v4");
#else
  const std::string large_text(200, 'x');
  OnLoop(loop, [&] {
    dispatcher->Submit(MakeCommand("GET", 1));
    dispatcher->Submit(MakeCommand("GET", 2));
  });
  auto initial = OnLoop(loop, [&] {
    return std::make_tuple(Snapshot(*dispatcher), handler.StartOrder());
  });
  EXPECT_FALSE(std::get<0>(initial).concurrent);
  EXPECT_EQ(std::get<1>(initial), (std::vector<int>{1}));

  OnLoop(loop, [&] { handler.Complete(1, MakeBulk(large_text)); });
  EXPECT_TRUE(collector.WaitForSize(1));
  WaitUntilOnLoop(loop, [&] { return handler.HasStarted(2); });
  OnLoop(loop, [&] { handler.Complete(2, MakeBulk("v2")); });
  EXPECT_TRUE(collector.WaitForSize(2));

  auto final_state = OnLoop(loop, [&] { return Snapshot(*dispatcher); });
  EXPECT_EQ(final_state.pending_bytes, 0U);
  EXPECT_TRUE(final_state.drained);
  const std::vector<RespValue> responses = collector.Snapshot();
  ASSERT_EQ(responses.size(), 2U);
  EXPECT_EQ(responses[0].text, large_text);
  EXPECT_EQ(responses[1].text, "v2");
#endif

  CloseAndJoin(loop, dispatcher);
}

TEST(PipelineDispatcherTest, MaxPipelineDepthLimitsInFlightSlots) {
  ManualHandler handler;
  ResponseCollector collector;
  LoopThread loop_thread;
  raftkv::EventLoop* loop = loop_thread.Get();

  PipelineDispatcherOptions options;
  options.max_pipeline_depth = 2;
  options.max_pending_response_bytes = 1U << 20;
  std::unique_ptr<PipelineDispatcher> dispatcher;
  OnLoop(loop, [&] {
    dispatcher = std::make_unique<PipelineDispatcher>(
        loop, &handler,
        [&collector](const RespValue& response) { collector.Add(response); },
        options);
    for (int id = 1; id <= 5; ++id) {
      dispatcher->Submit(MakeCommand("GET", id));
    }
  });

#if RAFTPROXY_USE_TE_CORO
  auto initial = OnLoop(loop, [&] {
    return std::make_tuple(Snapshot(*dispatcher), handler.StartOrder());
  });
  EXPECT_EQ(std::get<1>(initial), (std::vector<int>{1, 2}));
  EXPECT_EQ(std::get<0>(initial).in_flight, 2U);
  EXPECT_EQ(std::get<0>(initial).running, 2U);
  EXPECT_EQ(std::get<0>(initial).pending_commands, 3U);

  // 2 先完成但队头 1 未完成，槽位仍占满深度上限，不再派发。
  OnLoop(loop, [&] { handler.Complete(2, MakeBulk("v2")); });
  auto waiting = OnLoop(loop, [&] {
    return std::make_tuple(Snapshot(*dispatcher), handler.StartOrder());
  });
  EXPECT_EQ(std::get<1>(waiting), (std::vector<int>{1, 2}));
  EXPECT_EQ(std::get<0>(waiting).in_flight, 2U);
  EXPECT_EQ(std::get<0>(waiting).pending_commands, 3U);

  OnLoop(loop, [&] { handler.Complete(1, MakeBulk("v1")); });
  EXPECT_TRUE(collector.WaitForSize(2));
  auto resumed = OnLoop(loop, [&] {
    return std::make_tuple(Snapshot(*dispatcher), handler.StartOrder());
  });
  EXPECT_EQ(std::get<1>(resumed), (std::vector<int>{1, 2, 3, 4}));
  EXPECT_EQ(std::get<0>(resumed).in_flight, 2U);
  EXPECT_EQ(std::get<0>(resumed).running, 2U);
  EXPECT_EQ(std::get<0>(resumed).pending_commands, 1U);

  OnLoop(loop, [&] { handler.Complete(4, MakeBulk("v4")); });
  OnLoop(loop, [&] { handler.Complete(3, MakeBulk("v3")); });
  EXPECT_TRUE(collector.WaitForSize(4));
  WaitUntilOnLoop(loop, [&] { return handler.HasStarted(5); });
  OnLoop(loop, [&] { handler.Complete(5, MakeBulk("v5")); });

  auto final_state = OnLoop(loop, [&] {
    return std::make_tuple(Snapshot(*dispatcher), handler.StartOrder(),
                           handler.MaxActive());
  });
  EXPECT_EQ(std::get<1>(final_state), (std::vector<int>{1, 2, 3, 4, 5}));
  EXPECT_LE(std::get<2>(final_state), 2U);
  EXPECT_TRUE(std::get<0>(final_state).drained);
#else
  auto initial = OnLoop(loop, [&] {
    return std::make_tuple(Snapshot(*dispatcher), handler.StartOrder());
  });
  EXPECT_EQ(std::get<1>(initial), (std::vector<int>{1}));
  EXPECT_EQ(std::get<0>(initial).pending_commands, 4U);

  for (int id = 1; id <= 5; ++id) {
    WaitUntilOnLoop(loop, [&] { return handler.HasStarted(id); });
    OnLoop(loop, [&] {
      handler.Complete(id, MakeBulk("v" + std::to_string(id)));
    });
    EXPECT_TRUE(collector.WaitForSize(static_cast<std::size_t>(id)));
  }
  auto final_state = OnLoop(loop, [&] {
    return std::make_tuple(Snapshot(*dispatcher), handler.StartOrder(),
                           handler.MaxActive());
  });
  EXPECT_EQ(std::get<1>(final_state), (std::vector<int>{1, 2, 3, 4, 5}));
  EXPECT_LE(std::get<2>(final_state), 2U);
  EXPECT_TRUE(std::get<0>(final_state).drained);
#endif

  EXPECT_TRUE(collector.WaitForSize(5));
  const std::vector<RespValue> responses = collector.Snapshot();
  ASSERT_EQ(responses.size(), 5U);
  for (int id = 1; id <= 5; ++id) {
    EXPECT_EQ(responses[static_cast<std::size_t>(id - 1)].text,
              "v" + std::to_string(id));
  }

  CloseAndJoin(loop, dispatcher);
}

TEST(PipelineDispatcherTest, SetPausedStopsAndResumesDispatch) {
  ManualHandler handler;
  ResponseCollector collector;
  LoopThread loop_thread;
  raftkv::EventLoop* loop = loop_thread.Get();

  std::unique_ptr<PipelineDispatcher> dispatcher;
  OnLoop(loop, [&] {
    dispatcher = std::make_unique<PipelineDispatcher>(
        loop, &handler,
        [&collector](const RespValue& response) { collector.Add(response); });
    dispatcher->Submit(MakeCommand("GET", 1));
  });

  OnLoop(loop, [&] {
    dispatcher->SetPaused(true);
    dispatcher->Submit(MakeCommand("GET", 2));
  });
  auto paused = OnLoop(loop, [&] {
    return std::make_tuple(Snapshot(*dispatcher), handler.StartOrder());
  });
  EXPECT_TRUE(std::get<0>(paused).paused);
  EXPECT_EQ(std::get<1>(paused), (std::vector<int>{1}));
  EXPECT_EQ(std::get<0>(paused).pending_commands, 1U);
  EXPECT_EQ(std::get<0>(paused).running, 1U);

  // 完成在途命令后，暂停期间仍不派发队列中的新命令。
  OnLoop(loop, [&] { handler.Complete(1, MakeBulk("v1")); });
  EXPECT_TRUE(collector.WaitForSize(1));
  auto still_paused = OnLoop(loop, [&] {
    return std::make_tuple(Snapshot(*dispatcher), handler.StartOrder());
  });
  EXPECT_EQ(std::get<1>(still_paused), (std::vector<int>{1}));
  EXPECT_EQ(std::get<0>(still_paused).pending_commands, 1U);
  EXPECT_EQ(std::get<0>(still_paused).running, 0U);

  OnLoop(loop, [&] { dispatcher->SetPaused(false); });
  auto resumed = OnLoop(loop, [&] {
    return std::make_tuple(Snapshot(*dispatcher), handler.StartOrder());
  });
  EXPECT_FALSE(std::get<0>(resumed).paused);
  EXPECT_EQ(std::get<1>(resumed), (std::vector<int>{1, 2}));
  EXPECT_EQ(std::get<0>(resumed).pending_commands, 0U);
  EXPECT_EQ(std::get<0>(resumed).running, 1U);

  OnLoop(loop, [&] { handler.Complete(2, MakeBulk("v2")); });
  EXPECT_TRUE(collector.WaitForSize(2));
  const std::vector<RespValue> responses = collector.Snapshot();
  ASSERT_EQ(responses.size(), 2U);
  EXPECT_EQ(responses[0].text, "v1");
  EXPECT_EQ(responses[1].text, "v2");

  CloseAndJoin(loop, dispatcher);
}

TEST(PipelineDispatcherTest, HandlerExceptionBecomesErrorWithoutBlockingNext) {
  SyncHandler handler;
  handler.action = [](int id) {
    if (id == 1) {
      throw std::runtime_error("boom");
    }
    return MakeBulk("v" + std::to_string(id));
  };
  ResponseCollector collector;
  LoopThread loop_thread;
  raftkv::EventLoop* loop = loop_thread.Get();

  std::unique_ptr<PipelineDispatcher> dispatcher;
  OnLoop(loop, [&] {
    dispatcher = std::make_unique<PipelineDispatcher>(
        loop, &handler,
        [&collector](const RespValue& response) { collector.Add(response); });
    dispatcher->Submit(MakeCommand("GET", 1));
    dispatcher->Submit(MakeCommand("GET", 2));
  });

  EXPECT_TRUE(collector.WaitForSize(2));
  const std::vector<RespValue> responses = collector.Snapshot();
  ASSERT_EQ(responses.size(), 2U);
  EXPECT_EQ(responses[0].type, RespType::kError);
  EXPECT_NE(responses[0].text.find("ERR"), std::string::npos);
  EXPECT_NE(responses[0].text.find("boom"), std::string::npos);
  EXPECT_EQ(responses[1].type, RespType::kBulkString);
  EXPECT_EQ(responses[1].text, "v2");

  auto snapshot = OnLoop(loop, [&] {
    return std::make_tuple(handler.start_order, Snapshot(*dispatcher));
  });
  EXPECT_EQ(std::get<0>(snapshot), (std::vector<int>{1, 2}));
  EXPECT_TRUE(std::get<1>(snapshot).drained);
  EXPECT_EQ(std::get<1>(snapshot).running, 0U);

  CloseAndJoin(loop, dispatcher);
}

TEST(PipelineDispatcherTest, CloseClearsPendingAndFiresDrainCallbackOnce) {
  ManualHandler handler;
  ResponseCollector collector;
  std::atomic<int> drain_count{0};
  LoopThread loop_thread;
  raftkv::EventLoop* loop = loop_thread.Get();

  PipelineDispatcherOptions options;
  options.max_pipeline_depth = 1;
  std::unique_ptr<PipelineDispatcher> dispatcher;
  OnLoop(loop, [&] {
    dispatcher = std::make_unique<PipelineDispatcher>(
        loop, &handler,
        [&collector](const RespValue& response) { collector.Add(response); },
        options);
    dispatcher->SetDrainCallback(
        [&drain_count] { drain_count.fetch_add(1); });
    dispatcher->Submit(MakeCommand("GET", 1));
    dispatcher->Submit(MakeCommand("GET", 2));
    dispatcher->Submit(MakeCommand("GET", 3));
  });

  auto before_close = OnLoop(loop, [&] {
    return std::make_tuple(Snapshot(*dispatcher), handler.StartOrder());
  });
  EXPECT_EQ(std::get<1>(before_close), (std::vector<int>{1}));
  EXPECT_EQ(std::get<0>(before_close).in_flight, 1U);
  EXPECT_EQ(std::get<0>(before_close).pending_commands, 2U);
  EXPECT_FALSE(std::get<0>(before_close).drained);
  EXPECT_EQ(drain_count.load(), 0);

  OnLoop(loop, [&] {
    dispatcher->Close();
    // 关闭后新提交命令必须忽略。
    dispatcher->Submit(MakeCommand("GET", 4));
  });
  auto after_close = OnLoop(loop, [&] {
    return std::make_tuple(Snapshot(*dispatcher), handler.StartOrder());
  });
  EXPECT_EQ(std::get<1>(after_close), (std::vector<int>{1}));
  EXPECT_EQ(std::get<0>(after_close).in_flight, 1U);
  EXPECT_EQ(std::get<0>(after_close).pending_commands, 0U);
  EXPECT_FALSE(std::get<0>(after_close).drained);
  EXPECT_EQ(drain_count.load(), 0);

  // 在途槽位收尾后触发一次 drain 回调且不再回写响应。
  OnLoop(loop, [&] { handler.Complete(1, MakeBulk("v1")); });
  EXPECT_TRUE(WaitForMain([&] { return drain_count.load() == 1; }));
  auto drained = OnLoop(loop, [&] { return Snapshot(*dispatcher); });
  EXPECT_TRUE(drained.drained);
  EXPECT_EQ(drained.in_flight, 0U);
  EXPECT_EQ(drained.pending_commands, 0U);
  EXPECT_EQ(collector.Size(), 0U);

  // 回调已清空，再次关闭不重复触发。
  OnLoop(loop, [&] { dispatcher->Close(); });
  EXPECT_EQ(drain_count.load(), 1);

  // 已关闭且已排空时注册回调，立即触发一次。
  OnLoop(loop, [&] {
    dispatcher->SetDrainCallback(
        [&drain_count] { drain_count.fetch_add(10); });
  });
  EXPECT_EQ(drain_count.load(), 11);
  EXPECT_EQ(collector.Size(), 0U);

  CloseAndJoin(loop, dispatcher);
}

TEST(PipelineDispatcherTest, EstimateRespResponseBytesHandlesInt64Extremes) {
  RespValue integer;
  integer.type = RespType::kInteger;

  // ":-9223372036854775808\r\n" = 1 + 20 + 2
  integer.integer = std::numeric_limits<std::int64_t>::min();
  EXPECT_EQ(EstimateRespResponseBytes(integer), 23U);

  // ":9223372036854775807\r\n" = 1 + 19 + 2
  integer.integer = std::numeric_limits<std::int64_t>::max();
  EXPECT_EQ(EstimateRespResponseBytes(integer), 22U);
}

TEST(PipelineDispatcherTest, DisableConcurrentReadsForcesSerialEvenWhenCoroEnabled) {
  ManualHandler handler;
  ResponseCollector collector;
  LoopThread loop_thread;
  raftkv::EventLoop* loop = loop_thread.Get();

  PipelineDispatcherOptions options;
  options.enable_concurrent_reads = false;
  std::unique_ptr<PipelineDispatcher> dispatcher;
  OnLoop(loop, [&] {
    dispatcher = std::make_unique<PipelineDispatcher>(
        loop, &handler,
        [&collector](const RespValue& response) { collector.Add(response); },
        options);
    for (int id = 1; id <= 3; ++id) {
      dispatcher->Submit(MakeCommand("GET", id));
    }
  });

  for (int id = 1; id <= 3; ++id) {
    WaitUntilOnLoop(loop, [&] { return handler.HasStarted(id); });
    auto state = OnLoop(loop, [&] {
      return std::make_tuple(handler.StartOrder(), handler.MaxActive(),
                             Snapshot(*dispatcher));
    });
    const std::vector<int>& starts = std::get<0>(state);
    ASSERT_EQ(starts.size(), static_cast<std::size_t>(id));
    EXPECT_EQ(starts.back(), id);
    EXPECT_EQ(std::get<1>(state), 1U);
    EXPECT_EQ(std::get<2>(state).running, 1U);
    OnLoop(loop, [&] {
      handler.Complete(id, MakeBulk("v" + std::to_string(id)));
    });
    EXPECT_TRUE(collector.WaitForSize(static_cast<std::size_t>(id)));
  }

  auto final_state = OnLoop(loop, [&] {
    return std::make_tuple(handler.StartOrder(), handler.MaxActive(),
                           Snapshot(*dispatcher));
  });
  EXPECT_EQ(std::get<0>(final_state), (std::vector<int>{1, 2, 3}));
  EXPECT_EQ(std::get<1>(final_state), 1U);
  EXPECT_TRUE(std::get<2>(final_state).drained);
  CloseAndJoin(loop, dispatcher);
}

TEST(PipelineDispatcherTest, BarrierWaitsUntilLingeringCompletedSlotsDrained) {
  ManualHandler handler;
  ResponseCollector collector;
  LoopThread loop_thread;
  raftkv::EventLoop* loop = loop_thread.Get();

  std::unique_ptr<PipelineDispatcher> dispatcher;
  OnLoop(loop, [&] {
    dispatcher = std::make_unique<PipelineDispatcher>(
        loop, &handler,
        [&collector](const RespValue& response) { collector.Add(response); });
  });

#if RAFTPROXY_USE_TE_CORO
  OnLoop(loop, [&] {
    dispatcher->Submit(MakeCommand("GET", 1));
    dispatcher->Submit(MakeCommand("GET", 2));
  });
  // 2 已完成但队头 1 未完成，响应滞留在 slots_ 中。
  OnLoop(loop, [&] { handler.Complete(2, MakeBulk("v2")); });
  auto lingering = OnLoop(loop, [&] {
    return std::make_tuple(Snapshot(*dispatcher), handler.StartOrder());
  });
  EXPECT_EQ(std::get<0>(lingering).in_flight, 2U);
  EXPECT_EQ(std::get<0>(lingering).running, 1U);
  EXPECT_GT(std::get<0>(lingering).pending_bytes, 0U);
  EXPECT_EQ(std::get<1>(lingering), (std::vector<int>{1, 2}));

  // 屏障 SET 3 必须等待 slots_ 完全清空才能启动。
  OnLoop(loop, [&] { dispatcher->Submit(MakeCommand("SET", 3)); });
  auto blocked = OnLoop(loop, [&] {
    return std::make_tuple(Snapshot(*dispatcher), handler.StartOrder());
  });
  EXPECT_EQ(std::get<1>(blocked), (std::vector<int>{1, 2}));
  EXPECT_EQ(std::get<0>(blocked).pending_commands, 1U);
  EXPECT_EQ(std::get<0>(blocked).in_flight, 2U);

  OnLoop(loop, [&] { handler.Complete(1, MakeBulk("v1")); });
  EXPECT_TRUE(collector.WaitForSize(2));
  WaitUntilOnLoop(loop, [&] { return handler.HasStarted(3); });
  auto launched = OnLoop(loop, [&] {
    return std::make_tuple(Snapshot(*dispatcher), handler.StartOrder());
  });
  EXPECT_EQ(std::get<1>(launched), (std::vector<int>{1, 2, 3}));
  EXPECT_EQ(std::get<0>(launched).in_flight, 1U);
  EXPECT_EQ(std::get<0>(launched).running, 1U);
  EXPECT_EQ(std::get<0>(launched).pending_bytes, 0U);

  OnLoop(loop, [&] { handler.Complete(3, MakeBulk("v3")); });
  EXPECT_TRUE(collector.WaitForSize(3));
#else
  // 串行模式下 GET2 本身需等待 GET1，SET3 同样必须等前序槽位排空。
  OnLoop(loop, [&] {
    dispatcher->Submit(MakeCommand("GET", 1));
    dispatcher->Submit(MakeCommand("GET", 2));
    dispatcher->Submit(MakeCommand("SET", 3));
  });
  for (int id = 1; id <= 3; ++id) {
    WaitUntilOnLoop(loop, [&] { return handler.HasStarted(id); });
    auto state = OnLoop(loop, [&] {
      return std::make_tuple(Snapshot(*dispatcher), handler.StartOrder());
    });
    EXPECT_EQ(std::get<1>(state).size(), static_cast<std::size_t>(id));
    EXPECT_EQ(std::get<1>(state).back(), id);
    EXPECT_EQ(std::get<0>(state).running, 1U);
    if (id == 3) {
      EXPECT_EQ(std::get<0>(state).pending_bytes, 0U);
    }
    OnLoop(loop, [&] {
      handler.Complete(id, MakeBulk("v" + std::to_string(id)));
    });
    EXPECT_TRUE(collector.WaitForSize(static_cast<std::size_t>(id)));
  }
#endif

  const auto responses = collector.Snapshot();
  ASSERT_EQ(responses.size(), 3U);
  EXPECT_EQ(responses[0].text, "v1");
  EXPECT_EQ(responses[1].text, "v2");
  EXPECT_EQ(responses[2].text, "v3");
  auto drained = OnLoop(loop, [&] { return Snapshot(*dispatcher); });
  EXPECT_TRUE(drained.drained);
  EXPECT_EQ(drained.pending_bytes, 0U);
  CloseAndJoin(loop, dispatcher);
}

TEST(PipelineDispatcherTest, OnResponseCallbackExceptionIsIsolated) {
  SyncHandler handler;
  ResponseCollector collector;
  LoopThread loop_thread;
  raftkv::EventLoop* loop = loop_thread.Get();
  std::atomic<int> callback_calls{0};
  std::unique_ptr<PipelineDispatcher> dispatcher;
  OnLoop(loop, [&] {
    dispatcher = std::make_unique<PipelineDispatcher>(
        loop, &handler,
        [&](const RespValue& response) {
          if (callback_calls.fetch_add(1) == 0) {
            throw std::runtime_error("callback boom");
          }
          collector.Add(response);
        });
    dispatcher->Submit(MakeCommand("SET", 1));
    dispatcher->Submit(MakeCommand("GET", 2));
  });

  EXPECT_TRUE(collector.WaitForSize(1));
  auto state = OnLoop(loop, [&] {
    return std::make_tuple(handler.start_order, callback_calls.load(),
                           Snapshot(*dispatcher));
  });
  EXPECT_EQ(std::get<0>(state), (std::vector<int>{1, 2}));
  EXPECT_EQ(std::get<1>(state), 2);
  EXPECT_TRUE(std::get<2>(state).drained);
  const auto responses = collector.Snapshot();
  ASSERT_EQ(responses.size(), 1U);
  EXPECT_EQ(responses[0].type, RespType::kSimpleString);
  EXPECT_EQ(responses[0].text, "OK");
  CloseAndJoin(loop, dispatcher);
}

TEST(PipelineDispatcherTest, OnResponseCallbackReentrantCloseIsSafe) {
  SyncHandler handler;
  ResponseCollector collector;
  LoopThread loop_thread;
  raftkv::EventLoop* loop = loop_thread.Get();
  std::unique_ptr<PipelineDispatcher> dispatcher;
  OnLoop(loop, [&] {
    dispatcher = std::make_unique<PipelineDispatcher>(
        loop, &handler,
        [&](const RespValue& response) {
          collector.Add(response);
          dispatcher->Close();
        });
    dispatcher->Submit(MakeCommand("SET", 1));
    dispatcher->Submit(MakeCommand("GET", 2));
  });

  EXPECT_TRUE(collector.WaitForSize(1));
  auto state = OnLoop(loop, [&] {
    return std::make_tuple(handler.start_order, Snapshot(*dispatcher));
  });
  EXPECT_EQ(std::get<0>(state), (std::vector<int>{1}));
  EXPECT_EQ(std::get<1>(state).pending_commands, 0U);
  EXPECT_TRUE(std::get<1>(state).drained);
  EXPECT_EQ(collector.Size(), 1U);
  CloseAndJoin(loop, dispatcher);
}

TEST(PipelineDispatcherTest, OnResponseCallbackReentrantSetPausedIsSafe) {
  SyncHandler handler;
  ResponseCollector collector;
  LoopThread loop_thread;
  raftkv::EventLoop* loop = loop_thread.Get();
  std::unique_ptr<PipelineDispatcher> dispatcher;
  OnLoop(loop, [&] {
    dispatcher = std::make_unique<PipelineDispatcher>(
        loop, &handler,
        [&](const RespValue& response) {
          collector.Add(response);
          dispatcher->SetPaused(true);
        });
    dispatcher->Submit(MakeCommand("SET", 1));
    dispatcher->Submit(MakeCommand("GET", 2));
  });

  EXPECT_TRUE(collector.WaitForSize(1));
  auto paused = OnLoop(loop, [&] {
    return std::make_tuple(handler.start_order, Snapshot(*dispatcher));
  });
  EXPECT_EQ(std::get<0>(paused), (std::vector<int>{1}));
  EXPECT_TRUE(std::get<1>(paused).paused);
  EXPECT_EQ(std::get<1>(paused).pending_commands, 1U);
  EXPECT_EQ(std::get<1>(paused).running, 0U);

  OnLoop(loop, [&] { dispatcher->SetPaused(false); });
  EXPECT_TRUE(collector.WaitForSize(2));
  auto resumed = OnLoop(loop, [&] {
    return std::make_tuple(handler.start_order, Snapshot(*dispatcher));
  });
  EXPECT_EQ(std::get<0>(resumed), (std::vector<int>{1, 2}));
  EXPECT_TRUE(std::get<1>(resumed).drained);
  CloseAndJoin(loop, dispatcher);
}

TEST(PipelineDispatcherTest, OnResponseCallbackReentrantSubmitIsSafe) {
  SyncHandler handler;
  ResponseCollector collector;
  LoopThread loop_thread;
  raftkv::EventLoop* loop = loop_thread.Get();
  bool submitted = false;
  std::unique_ptr<PipelineDispatcher> dispatcher;
  OnLoop(loop, [&] {
    dispatcher = std::make_unique<PipelineDispatcher>(
        loop, &handler,
        [&](const RespValue& response) {
          collector.Add(response);
          if (!submitted) {
            submitted = true;
            dispatcher->Submit(MakeCommand("SET", 3));
          }
        });
    dispatcher->Submit(MakeCommand("SET", 1));
  });

  EXPECT_TRUE(collector.WaitForSize(2));
  auto state = OnLoop(loop, [&] {
    return std::make_tuple(handler.start_order, Snapshot(*dispatcher));
  });
  EXPECT_EQ(std::get<0>(state), (std::vector<int>{1, 3}));
  EXPECT_TRUE(std::get<1>(state).drained);
  const auto responses = collector.Snapshot();
  ASSERT_EQ(responses.size(), 2U);
  EXPECT_EQ(responses[0].type, RespType::kSimpleString);
  EXPECT_EQ(responses[1].type, RespType::kSimpleString);
  CloseAndJoin(loop, dispatcher);
}

TEST(PipelineDispatcherTest, OnResponseCallbackDestroyDispatcherIsSafe) {
  SyncHandler handler;
  LoopThread loop_thread;
  raftkv::EventLoop* loop = loop_thread.Get();
  std::atomic<bool> destroyed{false};
  std::unique_ptr<PipelineDispatcher> dispatcher;
  OnLoop(loop, [&] {
    dispatcher = std::make_unique<PipelineDispatcher>(
        loop, &handler,
        [&](const RespValue&) {
          dispatcher.reset();
          destroyed.store(true, std::memory_order_release);
        });
    dispatcher->Submit(MakeCommand("SET", 1));
  });

  EXPECT_TRUE(WaitForMain([&] {
    return destroyed.load(std::memory_order_acquire);
  }));
  const bool is_null = OnLoop(loop, [&] { return dispatcher == nullptr; });
  EXPECT_TRUE(is_null);
}

TEST(PipelineDispatcherTest, CloseWhenAlreadyDrainedFiresDrainCallbackImmediately) {
  ManualHandler handler;
  LoopThread loop_thread;
  raftkv::EventLoop* loop = loop_thread.Get();
  int drain_count = 0;
  std::unique_ptr<PipelineDispatcher> dispatcher;
  OnLoop(loop, [&] {
    dispatcher = std::make_unique<PipelineDispatcher>(
        loop, &handler, [](const RespValue&) {});
    EXPECT_TRUE(dispatcher->IsDrained());
    dispatcher->SetDrainCallback([&drain_count] { ++drain_count; });
    EXPECT_EQ(drain_count, 0);
    dispatcher->Close();
    EXPECT_EQ(drain_count, 1);
    dispatcher->Close();
    EXPECT_EQ(drain_count, 1);
  });
  EXPECT_EQ(drain_count, 1);
  CloseAndJoin(loop, dispatcher);
}

TEST(PipelineDispatcherTest, ErrorMessageWithCrlfIsSanitizedToSingleLine) {
  SyncHandler handler;
  handler.action = [](int) -> RespValue {
    throw std::runtime_error("bad\r\nline");
  };
  ResponseCollector collector;
  LoopThread loop_thread;
  raftkv::EventLoop* loop = loop_thread.Get();
  std::unique_ptr<PipelineDispatcher> dispatcher;
  OnLoop(loop, [&] {
    dispatcher = std::make_unique<PipelineDispatcher>(
        loop, &handler,
        [&collector](const RespValue& response) { collector.Add(response); });
    dispatcher->Submit(MakeCommand("SET", 1));
  });

  EXPECT_TRUE(collector.WaitForSize(1));
  const auto responses = collector.Snapshot();
  ASSERT_EQ(responses.size(), 1U);
  EXPECT_EQ(responses[0].type, RespType::kError);
  EXPECT_EQ(responses[0].text.find_first_of("\r\n"), std::string::npos);
  EXPECT_NE(responses[0].text.find("ERR"), std::string::npos);
  EXPECT_NE(responses[0].text.find("bad"), std::string::npos);
  EXPECT_NE(responses[0].text.find("line"), std::string::npos);
  CloseAndJoin(loop, dispatcher);
}

}  // namespace
}  // namespace raftproxy
