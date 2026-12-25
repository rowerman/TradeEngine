#include "te/coro/async_scope.h"
#include "te/coro/callback_awaiter.h"
#include "te/coro/executor.h"
#include "te/coro/sync_wait.h"
#include "te/coro/task.h"
#include "te/net/base/current_thread.h"
#include "te/net/base/logging.h"
#include "te/net/buffer.h"
#include "te/net/event_loop.h"
#include "te/net/inet_address.h"
#include "te/net/tcp_client.h"
#include "te/net/tcp_connection.h"
#include "te/net/tcp_server.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cassert>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

// One-way integration test: common/net and common/coro must stay independent.
// Verify with:
//   grep -rn "te/coro" common/net/ || true
//   grep -rn "te/net" common/coro/ || true

class NetEventLoopExecutor final : public te::coro::Executor {
 public:
  explicit NetEventLoopExecutor(te::net::EventLoop* loop) noexcept
      : loop_(loop) {
    assert(loop_ != nullptr);
  }

  void Post(std::function<void()> task) override {
    if (!task) {
      return;
    }
    loop_->QueueInLoop(std::move(task));
  }

  void Resume(std::coroutine_handle<> h) override {
    if (!h || h == std::noop_coroutine() || h.done()) {
      return;
    }
    Post([h]() mutable {
      if (h && h != std::noop_coroutine() && !h.done()) {
        h.resume();
      }
    });
  }

 private:
  te::net::EventLoop* loop_;
};

struct CompletedCoro {
  struct promise_type {
    CompletedCoro get_return_object() noexcept {
      return CompletedCoro{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }
    std::suspend_never initial_suspend() const noexcept { return {}; }
    std::suspend_always final_suspend() const noexcept { return {}; }
    void return_void() const noexcept {}
    void unhandled_exception() const noexcept { std::terminate(); }
  };

  explicit CompletedCoro(std::coroutine_handle<promise_type> h) noexcept
      : handle(h) {}
  CompletedCoro(const CompletedCoro&) = delete;
  CompletedCoro& operator=(const CompletedCoro&) = delete;
  ~CompletedCoro() {
    if (handle) {
      handle.destroy();
    }
  }

  std::coroutine_handle<promise_type> handle{};
};

CompletedCoro MakeCompletedCoro() { co_return; }

[[nodiscard]] auto AsyncSleep(te::net::EventLoop* loop, double delay_seconds) {
  return te::coro::FromCallback<void>(
      [loop, delay_seconds](te::coro::Callback<void> cb) {
        loop->RunAfter(delay_seconds,
                       [cb = std::move(cb)]() mutable { cb.SetValue(); });
      });
}

te::coro::Task<void> TimerAndSwitchToCoro(
    te::net::EventLoop* loop, NetEventLoopExecutor& executor, int test_tid,
    int& tid_before_switch, int& tid_after_switch, int& tid_after_sleep,
    std::chrono::steady_clock::duration& elapsed) {
  tid_before_switch = te::net::current_thread::Tid();

  co_await te::coro::SwitchTo(executor);
  tid_after_switch = te::net::current_thread::Tid();

  const auto start = std::chrono::steady_clock::now();
  co_await AsyncSleep(loop, 0.03);
  const auto finish = std::chrono::steady_clock::now();

  tid_after_sleep = te::net::current_thread::Tid();
  elapsed = finish - start;

  // Hop back through SwitchTo while already on the loop thread and verify we
  // stay on the loop thread (and never regress onto the test thread).
  co_await te::coro::SwitchTo(executor);
  EXPECT_NE(te::net::current_thread::Tid(), test_tid);
}

// Loop-thread-only coroutine adapter over te::net::TcpClient.
class AsyncEchoClient {
 public:
  AsyncEchoClient(te::net::EventLoop* loop,
                  const te::net::InetAddress& server_addr)
      : loop_(loop),
        client_(std::make_unique<te::net::TcpClient>(loop, server_addr,
                                                     "coro-echo-client")) {
    client_->SetConnectionCallback(
        [this](const te::net::TcpConnectionPtr& conn) { OnConnection(conn); });
    client_->SetMessageCallback(
        [this](const te::net::TcpConnectionPtr& conn, te::net::Buffer* buf,
               te::net::Timestamp) { OnMessage(conn, buf); });
    client_->SetWriteCompleteCallback(
        [this](const te::net::TcpConnectionPtr& conn) {
          OnWriteComplete(conn);
        });
  }

  ~AsyncEchoClient() { loop_->AssertInLoopThread(); }

  AsyncEchoClient(const AsyncEchoClient&) = delete;
  AsyncEchoClient& operator=(const AsyncEchoClient&) = delete;

  [[nodiscard]] auto AsyncConnect() {
    return te::coro::FromCallback<void>([this](te::coro::Callback<void> cb) {
      loop_->AssertInLoopThread();
      if (conn_ && conn_->Connected()) {
        cb.SetValue();
        return;
      }
      connect_cb_ = std::move(cb);
      client_->Connect();
    });
  }

  [[nodiscard]] auto AsyncSend(std::string_view payload) {
    return te::coro::FromCallback<void>(
        [this, body = std::string(payload)](te::coro::Callback<void> cb) {
          loop_->AssertInLoopThread();
          if (!conn_ || !conn_->Connected()) {
            cb.SetException(
                std::make_exception_ptr(std::runtime_error("not connected")));
            return;
          }
          te::net::Buffer buf;
          buf.AppendInt32(static_cast<int32_t>(body.size()));
          buf.Append(body);
          write_cb_ = std::move(cb);
          conn_->Send(&buf);
        });
  }

  [[nodiscard]] auto AsyncReceive() {
    return te::coro::FromCallback<std::string>(
        [this](te::coro::Callback<std::string> cb) {
          loop_->AssertInLoopThread();
          if (!read_queue_.empty()) {
            std::string frame = std::move(read_queue_.front());
            read_queue_.pop_front();
            cb.SetValue(std::move(frame));
            return;
          }
          if (!conn_ || !conn_->Connected()) {
            cb.SetException(std::make_exception_ptr(
                std::runtime_error("connection closed before receive")));
            return;
          }
          read_cb_ = std::move(cb);
        });
  }

  [[nodiscard]] auto AsyncDisconnect() {
    return te::coro::FromCallback<void>([this](te::coro::Callback<void> cb) {
      loop_->AssertInLoopThread();
      if (!conn_ || conn_->Disconnected()) {
        cb.SetValue();
        return;
      }
      disconnect_cb_ = std::move(cb);
      client_->Disconnect();
    });
  }

  bool saw_connected() const noexcept { return saw_connected_; }

 private:
  void OnConnection(const te::net::TcpConnectionPtr& conn) {
    loop_->AssertInLoopThread();
    if (conn->Connected()) {
      conn_ = conn;
      conn_->SetTcpNoDelay(true);
      saw_connected_ = true;
      if (connect_cb_.has_value()) {
        auto cb = std::move(*connect_cb_);
        connect_cb_.reset();
        cb.SetValue();
      }
      return;
    }

    conn_.reset();
    if (disconnect_cb_.has_value()) {
      auto cb = std::move(*disconnect_cb_);
      disconnect_cb_.reset();
      cb.SetValue();
    }
    const auto err = std::make_exception_ptr(
        std::runtime_error("connection closed unexpectedly"));
    if (connect_cb_.has_value()) {
      auto cb = std::move(*connect_cb_);
      connect_cb_.reset();
      cb.SetException(err);
    }
    if (write_cb_.has_value()) {
      auto cb = std::move(*write_cb_);
      write_cb_.reset();
      cb.SetException(err);
    }
    if (read_cb_.has_value()) {
      auto cb = std::move(*read_cb_);
      read_cb_.reset();
      cb.SetException(err);
    }
  }

  void OnWriteComplete(const te::net::TcpConnectionPtr&) {
    loop_->AssertInLoopThread();
    if (write_cb_.has_value()) {
      auto cb = std::move(*write_cb_);
      write_cb_.reset();
      cb.SetValue();
    }
  }

  void OnMessage(const te::net::TcpConnectionPtr& conn, te::net::Buffer* buf) {
    loop_->AssertInLoopThread();
    while (buf->ReadableBytes() >= sizeof(int32_t)) {
      const int32_t len = buf->PeekInt32();
      if (len < 0) {
        conn->ForceClose();
        return;
      }
      const auto frame_len = static_cast<std::size_t>(len);
      if (buf->ReadableBytes() < sizeof(int32_t) + frame_len) {
        break;
      }
      buf->RetrieveInt32();
      read_queue_.push_back(buf->RetrieveAsString(frame_len));
    }
    while (read_cb_.has_value() && !read_queue_.empty()) {
      auto cb = std::move(*read_cb_);
      read_cb_.reset();
      std::string frame = std::move(read_queue_.front());
      read_queue_.pop_front();
      cb.SetValue(std::move(frame));
    }
  }

  te::net::EventLoop* loop_;
  std::unique_ptr<te::net::TcpClient> client_;
  te::net::TcpConnectionPtr conn_;
  bool saw_connected_{false};
  std::deque<std::string> read_queue_;
  std::optional<te::coro::Callback<void>> connect_cb_;
  std::optional<te::coro::Callback<void>> write_cb_;
  std::optional<te::coro::Callback<std::string>> read_cb_;
  std::optional<te::coro::Callback<void>> disconnect_cb_;
};

te::coro::Task<void> EchoRoundTripCoro(
    te::net::EventLoop* loop, NetEventLoopExecutor& executor,
    AsyncEchoClient& client, int num_messages, int& verified_count,
    std::vector<std::string>& mismatched_replies, bool& all_on_loop_thread) {
  co_await te::coro::SwitchTo(executor);
  all_on_loop_thread = all_on_loop_thread && loop->IsInLoopThread();
  loop->AssertInLoopThread();

  co_await client.AsyncConnect();
  all_on_loop_thread = all_on_loop_thread && loop->IsInLoopThread();

  for (int i = 0; i < num_messages; ++i) {
    const std::string msg = "echo-roundtrip-msg-" + std::to_string(i);
    co_await client.AsyncSend(msg);
    all_on_loop_thread = all_on_loop_thread && loop->IsInLoopThread();

    std::string reply = co_await client.AsyncReceive();
    all_on_loop_thread = all_on_loop_thread && loop->IsInLoopThread();

    if (reply == msg) {
      ++verified_count;
    } else {
      mismatched_replies.push_back(std::move(reply));
    }
  }

  co_await client.AsyncDisconnect();
  all_on_loop_thread = all_on_loop_thread && loop->IsInLoopThread();
}

te::coro::Task<void> JoinAndTeardownCoro(
    te::net::EventLoop* loop, NetEventLoopExecutor& executor,
    te::coro::AsyncScope& work_scope, std::exception_ptr& session_error,
    std::unique_ptr<AsyncEchoClient>& client,
    std::unique_ptr<te::net::TcpServer>& server,
    bool& destroyed_on_loop_thread) {
  co_await te::coro::SwitchTo(executor);
  try {
    co_await work_scope.Join();
  } catch (...) {
    session_error = std::current_exception();
  }

  // Defer teardown to subsequent pending-functor passes so both AsyncScope
  // frames finish unwinding and any queued ConnectDestroyed() callbacks drain
  // before EventLoop::Quit() exits Loop().
  loop->QueueInLoop([loop, &client, &server, &destroyed_on_loop_thread] {
    loop->AssertInLoopThread();
    destroyed_on_loop_thread = loop->IsInLoopThread();
    client.reset();
    server.reset();
    loop->QueueInLoop([loop] { loop->Quit(); });
  });
}

class NetCoroIntegrationTest : public ::testing::Test {
 protected:
  void SetUp() override {
    prev_log_level_ = te::net::GetLogLevel();
    te::net::SetLogLevel(te::net::Logger::kWarn);
  }

  void TearDown() override { te::net::SetLogLevel(prev_log_level_); }

 private:
  te::net::Logger::LogLevel prev_log_level_{te::net::Logger::kInfo};
};

TEST_F(NetCoroIntegrationTest, AsyncTimerAndSwitchTo) {
  std::promise<te::net::EventLoop*> loop_ready;
  auto loop_future = loop_ready.get_future();
  std::atomic<int> loop_tid{0};

  std::thread loop_thread([&] {
    te::net::EventLoop loop;
    loop_tid.store(te::net::current_thread::Tid(), std::memory_order_release);
    loop_ready.set_value(&loop);
    loop.Loop();
  });

  te::net::EventLoop* loop = loop_future.get();
  ASSERT_NE(loop, nullptr);
  NetEventLoopExecutor executor(loop);

  // Resume() must safely ignore null, noop, and already-completed handles.
  executor.Resume(std::coroutine_handle<>{});
  executor.Resume(std::noop_coroutine());
  {
    CompletedCoro completed = MakeCompletedCoro();
    ASSERT_TRUE(completed.handle.done());
    executor.Resume(completed.handle);
  }
  executor.Post({});

  const int test_tid = te::net::current_thread::Tid();
  int tid_before_switch = 0;
  int tid_after_switch = 0;
  int tid_after_sleep = 0;
  std::chrono::steady_clock::duration elapsed{};

  te::coro::SyncWait(TimerAndSwitchToCoro(loop, executor, test_tid,
                                          tid_before_switch, tid_after_switch,
                                          tid_after_sleep, elapsed));

  loop->Quit();
  loop_thread.join();

  const int expected_loop_tid = loop_tid.load(std::memory_order_acquire);
  EXPECT_EQ(tid_before_switch, test_tid);
  EXPECT_NE(expected_loop_tid, test_tid);
  EXPECT_EQ(tid_after_switch, expected_loop_tid);
  EXPECT_EQ(tid_after_sleep, expected_loop_tid);
  EXPECT_GE(elapsed, std::chrono::milliseconds(20));
}

TEST_F(NetCoroIntegrationTest, AsyncTcpEchoRoundTrip) {
  constexpr int kNumMessages = 50;

  struct LoopContext {
    te::net::EventLoop* loop = nullptr;
    uint16_t port = 0;
    bool server_started = false;
  };

  std::promise<LoopContext> ready;
  auto ready_future = ready.get_future();

  std::unique_ptr<te::net::TcpServer> server;
  std::unique_ptr<AsyncEchoClient> client;
  std::atomic<int> server_conns{0};
  std::atomic<int> server_echoed{0};

  std::thread loop_thread([&] {
    te::net::EventLoop loop;

    server = std::make_unique<te::net::TcpServer>(
        &loop, te::net::InetAddress("127.0.0.1", 0), "coro-echo-server");
    server->SetConnectionCallback(
        [&server_conns](const te::net::TcpConnectionPtr& conn) {
          if (conn->Connected()) {
            conn->SetTcpNoDelay(true);
            server_conns.fetch_add(1, std::memory_order_relaxed);
          }
        });
    server->SetMessageCallback(
        [&server_echoed](const te::net::TcpConnectionPtr& conn,
                         te::net::Buffer* buf, te::net::Timestamp) {
          while (buf->ReadableBytes() >= sizeof(int32_t)) {
            const int32_t len = buf->PeekInt32();
            if (len < 0) {
              conn->ForceClose();
              return;
            }
            const auto frame_len = static_cast<std::size_t>(len);
            if (buf->ReadableBytes() < sizeof(int32_t) + frame_len) {
              break;
            }
            buf->RetrieveInt32();
            const std::string payload = buf->RetrieveAsString(frame_len);
            te::net::Buffer reply;
            reply.AppendInt32(len);
            reply.Append(payload);
            conn->Send(&reply);
            server_echoed.fetch_add(1, std::memory_order_relaxed);
          }
        });

    const bool started = server->Start();
    uint16_t port = 0;
    if (started) {
      port = server->LocalAddress().Port();
      client = std::make_unique<AsyncEchoClient>(
          &loop, te::net::InetAddress("127.0.0.1", port));
    }
    ready.set_value(LoopContext{&loop, port, started});
    if (started) {
      loop.Loop();
    } else {
      client.reset();
      server.reset();
    }
  });

  const LoopContext ctx = ready_future.get();
  if (!ctx.server_started) {
    loop_thread.join();
    FAIL() << "TcpServer::Start() failed on ephemeral loopback port";
  }
  ASSERT_GT(ctx.port, 0);

  NetEventLoopExecutor executor(ctx.loop);
  te::coro::AsyncScope work_scope;
  te::coro::AsyncScope driver_scope;

  int verified_count = 0;
  std::vector<std::string> mismatched_replies;
  bool all_on_loop_thread = true;
  bool destroyed_on_loop_thread = false;
  std::exception_ptr session_error;

  ctx.loop->QueueInLoop([&] {
    work_scope.Spawn(EchoRoundTripCoro(
        ctx.loop, executor, *client, kNumMessages, verified_count,
        mismatched_replies, all_on_loop_thread));
    driver_scope.Spawn(JoinAndTeardownCoro(
        ctx.loop, executor, work_scope, session_error, client, server,
        destroyed_on_loop_thread));
  });

  loop_thread.join();

  if (session_error) {
    try {
      std::rethrow_exception(session_error);
    } catch (const std::exception& e) {
      FAIL() << "Echo session threw exception: " << e.what();
    }
  }

  EXPECT_EQ(work_scope.ActiveCount(), 0U);
  EXPECT_EQ(driver_scope.ActiveCount(), 0U);
  EXPECT_TRUE(all_on_loop_thread);
  EXPECT_TRUE(destroyed_on_loop_thread);
  EXPECT_EQ(server_conns.load(std::memory_order_relaxed), 1);
  EXPECT_EQ(server_echoed.load(std::memory_order_relaxed), kNumMessages);
  EXPECT_EQ(verified_count, kNumMessages);
  EXPECT_TRUE(mismatched_replies.empty());
  EXPECT_EQ(client, nullptr);
  EXPECT_EQ(server, nullptr);
}

}  // namespace
