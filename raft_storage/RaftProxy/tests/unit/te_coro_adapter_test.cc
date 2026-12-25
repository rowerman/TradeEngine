#include <gtest/gtest.h>

#include <atomic>
#include <coroutine>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

#include "raftkv/net/event_loop.h"
#include "raftkv/rpc/rpc_client.h"
#include "raftkv/rpc/rpc_server.h"
#include "raftproxy/common/status_or.h"
#include "raftproxy/coro/event_loop_executor.h"
#include "raftproxy/coro/te_rpc_awaiter.h"
#include "rpc_kv.pb.h"
#include "te/coro/async_scope.h"
#include "te/coro/executor.h"
#include "te/coro/sync_wait.h"
#include "te/coro/task.h"

namespace raftproxy {
namespace {

constexpr uint32_t kEchoMethod = 801;
constexpr uint32_t kErrorMethod = 802;
constexpr uint32_t kTimeoutMethod = 803;

// Runs a dedicated raftkv::EventLoop on a background thread.
class LoopThread {
 public:
  LoopThread() {
    std::promise<raftkv::EventLoop*> ready;
    std::future<raftkv::EventLoop*> ready_future = ready.get_future();
    thread_ = std::thread([this, &ready] {
      raftkv::EventLoop loop;
      loop_ = &loop;
      thread_id_ = std::this_thread::get_id();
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

  raftkv::EventLoop* Get() const { return loop_; }
  std::thread::id ThreadId() const { return thread_id_; }
  void Join() { thread_.join(); }

 private:
  raftkv::EventLoop* loop_ = nullptr;
  std::thread::id thread_id_;
  std::thread thread_;
  std::atomic<bool> finished_{false};
};

// Minimal coroutine handle exposing a done handle for Resume() checks.
struct DoneCoroutine {
  struct promise_type {
    DoneCoroutine get_return_object() noexcept {
      return DoneCoroutine{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_never initial_suspend() noexcept { return {}; }
    std::suspend_always final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept {}
  };

  explicit DoneCoroutine(std::coroutine_handle<promise_type> h) noexcept
      : handle(h) {}
  DoneCoroutine(const DoneCoroutine&) = delete;
  DoneCoroutine& operator=(const DoneCoroutine&) = delete;
  ~DoneCoroutine() {
    if (handle) {
      handle.destroy();
    }
  }

  std::coroutine_handle<promise_type> handle;
};

DoneCoroutine MakeAlreadyDoneCoroutine() { co_return; }

raftkv::RpcFrame MakeGetResponseFrame(const std::string& value) {
  raftkv::proto::KvGetResponse response;
  response.set_status(raftkv::proto::STATUS_CODE_OK);
  response.set_value(value);

  raftkv::RpcFrame frame;
  frame.msg_type = static_cast<uint8_t>(raftkv::RpcMessageType::kResponse);
  EXPECT_TRUE(response.SerializeToString(&frame.payload));
  return frame;
}

void RunWhenConnected(raftkv::EventLoop* loop,
                      raftkv::RpcClient* client,
                      std::function<void()> action) {
  auto timer = std::make_shared<raftkv::TimerId>(0);
  *timer = loop->RunEvery(
      5, [loop, client, timer, action = std::move(action)]() mutable {
        if (!client->Connected()) {
          return;
        }
        loop->CancelTimer(*timer);
        action();
      });
}

TEST(EventLoopExecutorTest, RejectsNullLoop) {
  EXPECT_THROW(EventLoopExecutor(nullptr), std::invalid_argument);
}

TEST(EventLoopExecutorTest, PostExecutesOnLoopThreadAndIgnoresEmptyTask) {
  LoopThread loop_thread;
  EventLoopExecutor executor(loop_thread.Get());
  EXPECT_EQ(executor.loop(), loop_thread.Get());
  EXPECT_FALSE(executor.IsInExecutorThread());

  std::atomic<bool> ran{false};
  std::atomic<bool> on_loop_thread{false};
  std::atomic<bool> helper_agrees{false};

  // Empty tasks must be safely ignored (EventLoop::DoPendingFunctors invokes
  // queued functors unconditionally).
  executor.Post(nullptr);
  executor.Post({});

  executor.Post([&] {
    on_loop_thread.store(std::this_thread::get_id() == loop_thread.ThreadId(),
                         std::memory_order_release);
    helper_agrees.store(executor.IsInExecutorThread(),
                        std::memory_order_release);
    ran.store(true, std::memory_order_release);
    loop_thread.Get()->Quit();
  });

  loop_thread.Join();
  EXPECT_TRUE(ran.load(std::memory_order_acquire));
  EXPECT_TRUE(on_loop_thread.load(std::memory_order_acquire));
  EXPECT_TRUE(helper_agrees.load(std::memory_order_acquire));
}

TEST(EventLoopExecutorTest, SwitchToResumesCoroutineOnLoopThread) {
  LoopThread loop_thread;
  EventLoopExecutor executor(loop_thread.Get());
  std::thread::id resumed_thread_id;

  auto task = [&]() -> te::coro::Task<void> {
    co_await te::coro::SwitchTo(executor);
    resumed_thread_id = std::this_thread::get_id();
    loop_thread.Get()->Quit();
  };

  te::coro::SyncWait(task());
  loop_thread.Join();
  EXPECT_EQ(resumed_thread_id, loop_thread.ThreadId());
}

TEST(EventLoopExecutorTest, ResumeIgnoresNullNoopAndDoneHandles) {
  LoopThread loop_thread;
  EventLoopExecutor executor(loop_thread.Get());
  DoneCoroutine already_done = MakeAlreadyDoneCoroutine();
  ASSERT_TRUE(already_done.handle.done());

  executor.Resume({});
  executor.Resume(std::noop_coroutine());
  executor.Resume(already_done.handle);

  std::atomic<bool> drained{false};
  executor.Post([&] {
    drained.store(true, std::memory_order_release);
    loop_thread.Get()->Quit();
  });
  loop_thread.Join();
  EXPECT_TRUE(drained.load(std::memory_order_acquire));
}

TEST(TeRpcAwaiterTest, SynchronousInlineCompletionSuccess) {
  auto task = []() -> te::coro::Task<StatusOr<raftkv::proto::KvGetResponse>> {
    co_return co_await MakeTeRpcAwaiter<raftkv::proto::KvGetResponse>(
        nullptr, [](raftkv::RpcResponseCallback cb) {
          cb(raftkv::Status::OK(), MakeGetResponseFrame("inline-value"));
        });
  };

  StatusOr<raftkv::proto::KvGetResponse> result = te::coro::SyncWait(task());
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(result.value().status(), raftkv::proto::STATUS_CODE_OK);
  EXPECT_EQ(result.value().value(), "inline-value");
}

TEST(TeRpcAwaiterTest, SynchronousInlineCompletionError) {
  auto task = []() -> te::coro::Task<StatusOr<raftkv::proto::KvGetResponse>> {
    co_return co_await MakeTeRpcAwaiter<raftkv::proto::KvGetResponse>(
        nullptr, [](raftkv::RpcResponseCallback cb) {
          cb(raftkv::Status::NotLeader("not leader"), raftkv::RpcFrame{});
        });
  };

  StatusOr<raftkv::proto::KvGetResponse> result = te::coro::SyncWait(task());
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.status().code(), raftkv::Code::kNotLeader);
}

TEST(TeRpcAwaiterTest, SynchronousInlineCompletionOnLoopThread) {
  LoopThread loop_thread;
  std::thread::id resumed_thread_id;
  std::optional<StatusOr<raftkv::proto::KvGetResponse>> output;

  auto run = [&]() -> te::coro::Task<void> {
    output.emplace(
        co_await MakeTeRpcAwaiter<raftkv::proto::KvGetResponse>(
            loop_thread.Get(), [](raftkv::RpcResponseCallback cb) {
              cb(raftkv::Status::OK(),
                 MakeGetResponseFrame("same-loop-inline"));
            }));
    resumed_thread_id = std::this_thread::get_id();
    loop_thread.Get()->Quit();
  };

  te::coro::AsyncScope scope;
  loop_thread.Get()->QueueInLoop([&] { scope.Spawn(run()); });
  loop_thread.Join();
  te::coro::SyncWait(scope.Join());

  EXPECT_EQ(resumed_thread_id, loop_thread.ThreadId());
  ASSERT_TRUE(output.has_value());
  ASSERT_TRUE(output->ok());
  EXPECT_EQ(output->value().value(), "same-loop-inline");
}

TEST(TeRpcAwaiterTest, CorruptionOnMissingResponseFrameAndBadPayload) {
  auto missing_frame =
      []() -> te::coro::Task<StatusOr<raftkv::proto::KvGetResponse>> {
    raftkv::RpcFrame frame;
    frame.msg_type = static_cast<uint8_t>(raftkv::RpcMessageType::kRequest);
    co_return co_await MakeTeRpcAwaiter<raftkv::proto::KvGetResponse>(
        nullptr, [frame](raftkv::RpcResponseCallback cb) {
          cb(raftkv::Status::OK(), frame);
        });
  };
  auto bad_payload =
      []() -> te::coro::Task<StatusOr<raftkv::proto::KvGetResponse>> {
    raftkv::RpcFrame frame;
    frame.msg_type = static_cast<uint8_t>(raftkv::RpcMessageType::kResponse);
    frame.payload = "\xff\xff\xff\xff";
    co_return co_await MakeTeRpcAwaiter<raftkv::proto::KvGetResponse>(
        nullptr, [frame](raftkv::RpcResponseCallback cb) {
          cb(raftkv::Status::OK(), frame);
        });
  };

  auto missing_res = te::coro::SyncWait(missing_frame());
  ASSERT_FALSE(missing_res.ok());
  EXPECT_EQ(missing_res.status().code(), raftkv::Code::kCorruption);

  auto bad_res = te::coro::SyncWait(bad_payload());
  ASSERT_FALSE(bad_res.ok());
  EXPECT_EQ(bad_res.status().code(), raftkv::Code::kCorruption);
}

TEST(TeRpcAwaiterTest, CrossThreadCallbackResumesOnLoopThread) {
  LoopThread loop_thread;
  std::thread worker;
  std::thread::id resumed_thread_id;
  std::thread::id callback_thread_id;
  std::optional<StatusOr<raftkv::proto::KvGetResponse>> output;

  auto run = [&]() -> te::coro::Task<void> {
    output.emplace(
        co_await MakeTeRpcAwaiter<raftkv::proto::KvGetResponse>(
            loop_thread.Get(), [&](raftkv::RpcResponseCallback cb) {
              worker = std::thread([cb = std::move(cb), &callback_thread_id] {
                callback_thread_id = std::this_thread::get_id();
                cb(raftkv::Status::OK(),
                   MakeGetResponseFrame("cross-thread-value"));
              });
            }));
    resumed_thread_id = std::this_thread::get_id();
    loop_thread.Get()->Quit();
  };

  te::coro::AsyncScope scope;
  loop_thread.Get()->QueueInLoop([&] { scope.Spawn(run()); });
  loop_thread.Join();
  if (worker.joinable()) {
    worker.join();
  }
  te::coro::SyncWait(scope.Join());

  EXPECT_NE(callback_thread_id, loop_thread.ThreadId());
  EXPECT_EQ(resumed_thread_id, loop_thread.ThreadId());
  ASSERT_TRUE(output.has_value());
  ASSERT_TRUE(output->ok());
  EXPECT_EQ(output->value().value(), "cross-thread-value");
}

TEST(TeRpcAwaiterTest, DuplicateCallbacksOnlyCompleteOnce) {
  LoopThread loop_thread;
  std::thread worker_a;
  std::thread worker_b;
  std::atomic<int> resume_count{0};
  std::optional<StatusOr<raftkv::proto::KvGetResponse>> output;

  auto run = [&]() -> te::coro::Task<void> {
    output.emplace(
        co_await MakeTeRpcAwaiter<raftkv::proto::KvGetResponse>(
            loop_thread.Get(), [&](raftkv::RpcResponseCallback cb) {
              raftkv::RpcResponseCallback cb_a = cb;
              raftkv::RpcResponseCallback cb_b = std::move(cb);
              worker_a = std::thread([cb_a = std::move(cb_a)] {
                cb_a(raftkv::Status::OK(), MakeGetResponseFrame("from-a"));
              });
              worker_b = std::thread([cb_b = std::move(cb_b)] {
                cb_b(raftkv::Status::OK(), MakeGetResponseFrame("from-b"));
              });
            }));
    resume_count.fetch_add(1, std::memory_order_relaxed);
    loop_thread.Get()->Quit();
  };

  te::coro::AsyncScope scope;
  loop_thread.Get()->QueueInLoop([&] { scope.Spawn(run()); });
  loop_thread.Join();
  if (worker_a.joinable()) {
    worker_a.join();
  }
  if (worker_b.joinable()) {
    worker_b.join();
  }
  te::coro::SyncWait(scope.Join());

  EXPECT_EQ(resume_count.load(std::memory_order_relaxed), 1);
  ASSERT_TRUE(output.has_value());
  ASSERT_TRUE(output->ok());
  const std::string& value = output->value().value();
  EXPECT_TRUE(value == "from-a" || value == "from-b") << "value=" << value;
}

TEST(TeRpcAwaiterTest, RealRpcRoundTripSuccessErrorAndTimeout) {
  raftkv::EventLoop loop;
  raftkv::RpcServer server(&loop, "te-rpc-awaiter-server", 0);
  ASSERT_TRUE(
      server
          .RegisterMethod(kEchoMethod,
                          [&loop](const raftkv::RpcFrame& frame,
                                  raftkv::RpcReplyCallback done) {
                            raftkv::proto::KvGetRequest request;
                            if (!request.ParseFromString(frame.payload)) {
                              done(raftkv::Status::InvalidArgument(
                                       "invalid request"),
                                   nullptr);
                              return;
                            }
                            auto response = std::make_shared<
                                raftkv::proto::KvGetResponse>();
                            response->set_status(raftkv::proto::STATUS_CODE_OK);
                            response->set_value("echo:" + request.key());
                            loop.RunAfter(
                                1, [done = std::move(done), response]() mutable {
                                  done(raftkv::Status::OK(), response.get());
                                });
                          })
          .ok());
  ASSERT_TRUE(
      server
          .RegisterMethod(
              kErrorMethod,
              [](const raftkv::RpcFrame&, raftkv::RpcReplyCallback done) {
                done(raftkv::Status::NotLeader("leader moved"), nullptr);
              })
          .ok());
  ASSERT_TRUE(
      server
          .RegisterMethod(
              kTimeoutMethod,
              [&loop](const raftkv::RpcFrame&, raftkv::RpcReplyCallback done) {
                auto response =
                    std::make_shared<raftkv::proto::KvGetResponse>();
                response->set_status(raftkv::proto::STATUS_CODE_OK);
                response->set_value("late");
                loop.RunAfter(
                    200, [done = std::move(done), response]() mutable {
                      done(raftkv::Status::OK(), response.get());
                    });
              })
          .ok());
  ASSERT_TRUE(server.Start().ok());

  raftkv::RpcClient client(&loop, "te-rpc-awaiter-client", "127.0.0.1",
                           server.Port());
  std::optional<StatusOr<raftkv::proto::KvGetResponse>> ok_res;
  std::optional<StatusOr<raftkv::proto::KvGetResponse>> err_res;
  std::optional<StatusOr<raftkv::proto::KvGetResponse>> timeout_res;
  std::optional<StatusOr<raftkv::proto::KvGetResponse>> null_res;
  std::optional<StatusOr<raftkv::proto::KvGetResponse>> zero_timeout_res;
  bool timed_out = false;

  auto driver = [&]() -> te::coro::Task<void> {
    raftkv::proto::KvGetRequest req;
    req.set_key("hello");
    ok_res.emplace(co_await TeCoCall<raftkv::proto::KvGetResponse>(
        &client, kEchoMethod, req, 2000, &loop));
    err_res.emplace(co_await TeCoCall<raftkv::proto::KvGetResponse>(
        &client, kErrorMethod, req, 2000, &loop));
    timeout_res.emplace(co_await TeCoCall<raftkv::proto::KvGetResponse>(
        &client, kTimeoutMethod, req, 20, &loop));
    null_res.emplace(co_await TeCoCall<raftkv::proto::KvGetResponse>(
        nullptr, kEchoMethod, req, 100, &loop));
    zero_timeout_res.emplace(co_await TeCoCall<raftkv::proto::KvGetResponse>(
        &client, kEchoMethod, req, 0, &loop));
    loop.Quit();
  };

  te::coro::AsyncScope scope;
  RunWhenConnected(&loop, &client, [&] { scope.Spawn(driver()); });
  loop.RunAfter(5000, [&] {
    timed_out = true;
    loop.Quit();
  });
  client.Connect();
  loop.Loop();
  te::coro::SyncWait(scope.Join());

  client.Disconnect();
  server.Stop();

  ASSERT_FALSE(timed_out);
  ASSERT_TRUE(ok_res.has_value());
  ASSERT_TRUE(ok_res->ok());
  EXPECT_EQ(ok_res->value().value(), "echo:hello");

  ASSERT_TRUE(err_res.has_value());
  ASSERT_FALSE(err_res->ok());
  EXPECT_EQ(err_res->status().code(), raftkv::Code::kNotLeader);

  ASSERT_TRUE(timeout_res.has_value());
  ASSERT_FALSE(timeout_res->ok());
  EXPECT_EQ(timeout_res->status().code(), raftkv::Code::kTimeout);

  ASSERT_TRUE(null_res.has_value());
  ASSERT_FALSE(null_res->ok());
  EXPECT_EQ(null_res->status().code(), raftkv::Code::kInvalidArgument);

  ASSERT_TRUE(zero_timeout_res.has_value());
  ASSERT_FALSE(zero_timeout_res->ok());
  EXPECT_EQ(zero_timeout_res->status().code(), raftkv::Code::kInvalidArgument);
}

}  // namespace
}  // namespace raftproxy
