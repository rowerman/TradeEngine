#include "raftproxy/server/te_net_proxy_server.h"

#if RAFTPROXY_USE_TE_NET

#include <algorithm>
#include <any>
#include <atomic>
#include <chrono>
#include <condition_variable>
#if !RAFTPROXY_USE_TE_CORO
#include <coroutine>
#endif
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "raftkv/net/buffer.h"
#include "raftkv/net/event_loop.h"
#include "raftproxy/protocol/resp_parser.h"
#include "raftproxy/protocol/resp_value.h"
#include "raftproxy/server/session_handler.h"
#include "te/net/buffer.h"
#include "te/net/callbacks.h"
#include "te/net/event_loop.h"
#include "te/net/inet_address.h"
#include "te/net/tcp_connection.h"
#include "te/net/tcp_server.h"

#if RAFTPROXY_USE_TE_CORO
#include "raftproxy/coro/event_loop_executor.h"
#include "te/coro/async_scope.h"
#endif

namespace raftproxy {
namespace {

// 返回单调时钟毫秒时间戳，用于前端会话空闲超时判断。
std::int64_t SteadyNowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// 在指定 EventLoop 线程同步执行 fn，并等待其完成；保留异常语义。
template <typename Loop, typename Fn>
void RunSyncOnLoop(Loop* loop, Fn&& fn) {
  if (loop == nullptr) {
    throw std::invalid_argument("EventLoop 不能为空");
  }
  std::mutex mutex;
  std::condition_variable cv;
  bool done = false;
  std::exception_ptr error;
  loop->QueueInLoop(
      [&mutex, &cv, &done, &error, fn = std::forward<Fn>(fn)]() mutable {
        try {
          fn();
        } catch (...) {
          error = std::current_exception();
        }
        {
          std::lock_guard<std::mutex> lock(mutex);
          done = true;
          // 持锁通知，避免等待方提前返回并销毁栈上条件变量。
          cv.notify_all();
        }
      });
  std::unique_lock<std::mutex> lock(mutex);
  cv.wait(lock, [&done] { return done; });
  if (error) {
    std::rethrow_exception(error);
  }
}

}  // namespace

class TeNetProxyServer::Impl {
 public:
  Impl(te::net::EventLoop* frontend_loop,
       raftkv::EventLoop* backend_loop,
       TeNetProxyServerOptions options,
       SessionFactory session_factory,
       TokenBucketRateLimiter* rate_limiter);
  ~Impl();

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;

  raftkv::Status Start();
  void Stop();
  std::uint16_t Port() const;
  std::size_t InFlightTaskCount() const;
  std::size_t ActiveSessionCount() const;
  std::vector<SlowLogEntry> GetSlowLogEntries(std::size_t limit) const;
  std::size_t RejectedConnectionCount() const;
  std::size_t HighWaterMarkEventCount() const;
  std::size_t BackpressureResumeCount() const;

 private:
  // 前端 EventLoop 存活门：后端回写响应前必须通过它投递，防止裸抓 EventLoop*。
  struct LoopAlive {
    explicit LoopAlive(te::net::EventLoop* target_loop)
        : loop(target_loop) {}

    // 持锁检查存活后入队；停机禁用后调用直接丢弃。
    void Post(std::function<void()> callback) {
      std::lock_guard<std::mutex> lock(mutex);
      if (alive && loop != nullptr) {
        loop->QueueInLoop(std::move(callback));
      }
    }

    // 仅在存活门仍启用时返回 true，供回调先于一切 this 访问做守卫。
    bool IsAlive() const {
      std::lock_guard<std::mutex> lock(mutex);
      return alive && loop != nullptr;
    }

    // 必须在 frontend_loop 线程调用。
    void Disable() {
      std::lock_guard<std::mutex> lock(mutex);
      alive = false;
      loop = nullptr;
    }

    mutable std::mutex mutex;
    bool alive = true;
    te::net::EventLoop* loop = nullptr;
  };

  // 跨线程共享的背压观测计数；回调捕获 shared_ptr 保证停机后依然安全。
  struct BackpressureStats {
    std::atomic<std::size_t> high_water_mark_events{0};
    std::atomic<std::size_t> backpressure_resume_events{0};
  };

  // 前端连接会话：由 TcpConnection context 与 server map 共同持有，
  // 后端仅持有 weak_ptr，避免跨 Loop 强引用环。
  struct FrontendSession {
    explicit FrontendSession(std::uint64_t id)
        : session_id(id), last_active_steady_ms(SteadyNowMs()) {}

    std::atomic<bool> closing{false};
    std::atomic<bool> backpressured{false};
    std::weak_ptr<te::net::TcpConnection> connection;
    const std::uint64_t session_id;
    // 最近活跃时间（单调时钟毫秒），建连与每次收到消息时更新。
    std::atomic<std::int64_t> last_active_steady_ms{0};
  };

  // 后端会话：仅在 backend_loop 线程创建、执行、析构。
  class BackendSession
      : public std::enable_shared_from_this<BackendSession> {
   public:
    BackendSession(std::uint64_t session_id,
                   std::weak_ptr<FrontendSession> frontend_session,
                   std::weak_ptr<LoopAlive> frontend_alive,
                   Impl* owner,
                   std::unique_ptr<SessionHandler> handler,
                   TokenBucketRateLimiter* rate_limiter);

    // 追加命令并在无排空任务时启动串行 Drain。
    void EnqueueCommand(RespValue command);

    // 标记关闭并清空待执行队列。
    void MarkClosing();

    // 是否存在尚未收尾的 Drain 任务。
    bool IsDraining() const;

    // 通过前端存活门回写响应（只捕获 weak_ptr 与响应负载）。
    void SendResponse(const RespValue& response);

    // 背压解除后在 backend_loop 线程恢复未完成的排空。
    void ResumeDrain();

    void StartDrain();
    void FinishDrain();

#if RAFTPROXY_USE_TE_CORO
    static Task<void> Drain(std::shared_ptr<BackendSession> self);
#else
    class FinishDrainAwaiter;

    Task<void> Drain();
#endif

   private:
    // 前端会话处于背压时暂停排空；会话失效时视为未背压。
    static bool IsBackpressured(
        const std::weak_ptr<FrontendSession>& frontend_session);

    std::uint64_t session_id_;
    std::weak_ptr<FrontendSession> frontend_session_;
    std::weak_ptr<LoopAlive> frontend_alive_;
    Impl* owner_;
    std::unique_ptr<SessionHandler> handler_;
    TokenBucketRateLimiter* rate_limiter_;
    std::deque<RespValue> commands_;
    bool closing_ = false;
#if RAFTPROXY_USE_TE_CORO
    bool draining_ = false;
#else
    std::optional<Task<void>> drain_task_;
#endif
  };

  void HandleConnection(const te::net::TcpConnectionPtr& connection);
  void HandleMessage(const te::net::TcpConnectionPtr& connection,
                     te::net::Buffer* input);
  void CheckIdleFrontendSessions();
  void HandleBackendConnected(
      std::uint64_t session_id,
      std::weak_ptr<FrontendSession> weak_session);
  void HandleBackendDisconnected(std::uint64_t session_id);
  void DispatchCommand(std::uint64_t session_id, RespValue command);
  void HandleBackendResume(std::uint64_t session_id,
                           std::weak_ptr<FrontendSession> weak_session);

  void RemoveBackendSession(std::uint64_t session_id);
  void AddInFlightTask();
  void RemoveInFlightTask();

#if RAFTPROXY_USE_TE_CORO
  void SpawnDrain(std::shared_ptr<BackendSession> session);
  Task<void> JoinDrainScope();
#endif

  te::net::EventLoop* frontend_loop_;
  raftkv::EventLoop* backend_loop_;
  TeNetProxyServerOptions options_;
  SessionFactory session_factory_;
  TokenBucketRateLimiter* rate_limiter_;
  std::shared_ptr<LoopAlive> frontend_alive_;
  std::shared_ptr<BackpressureStats> backpressure_stats_ =
      std::make_shared<BackpressureStats>();
  SlowLog slow_log_;

  // 仅在 frontend_loop 线程创建与析构。
  std::unique_ptr<te::net::TcpServer> tcp_server_;
  // 空闲超时扫描定时器，仅在 frontend_loop 线程访问。
  te::net::TimerId idle_timer_id_;

  std::atomic<std::uint64_t> next_session_id_{1};
  std::atomic<std::uint16_t> bound_port_{0};
  std::atomic<std::uint64_t> rejected_connections_{0};
  std::atomic<bool> started_{false};
  std::atomic<bool> stopped_{false};
  std::atomic<bool> stopping_{false};

  // 串行化 Start/Stop 生命周期。
  std::mutex stop_lifecycle_mutex_;
  // 提交门：保证 stopping 置位后不会再有新的跨 Loop 后端任务入队，
  // 从而所有已提交任务都在停机排空任务之前。
  std::mutex submit_mutex_;

  mutable std::mutex frontend_sessions_mutex_;
  std::unordered_map<std::string, std::shared_ptr<FrontendSession>>
      frontend_sessions_;

  // 仅 backend_loop 线程访问。
  std::unordered_map<std::uint64_t, std::shared_ptr<BackendSession>>
      backend_sessions_;

  mutable std::mutex drain_mutex_;
  mutable std::condition_variable drain_cv_;
  std::size_t in_flight_tasks_ = 0;

#if RAFTPROXY_USE_TE_CORO
  // 后端 Loop 执行器：确保 Drain 协程在 handler 跨线程恢复后切回 backend_loop。
  std::optional<EventLoopExecutor> backend_executor_;
  te::coro::AsyncScope drain_scope_;
  te::coro::AsyncScope shutdown_scope_;
  bool scope_joined_ = false;
#endif
};

#if !RAFTPROXY_USE_TE_CORO
class TeNetProxyServer::Impl::BackendSession::FinishDrainAwaiter {
 public:
  FinishDrainAwaiter(raftkv::EventLoop* loop,
                     std::shared_ptr<BackendSession> self);
  bool await_ready() const noexcept { return false; }
  void await_suspend(std::coroutine_handle<> handle);
  void await_resume() const noexcept {}

 private:
  raftkv::EventLoop* loop_;
  std::shared_ptr<BackendSession> self_;
};
#endif

TeNetProxyServer::Impl::Impl(
    te::net::EventLoop* frontend_loop,
    raftkv::EventLoop* backend_loop,
    TeNetProxyServerOptions options,
    SessionFactory session_factory,
    TokenBucketRateLimiter* rate_limiter)
    : frontend_loop_(frontend_loop),
      backend_loop_(backend_loop),
      options_(std::move(options)),
      session_factory_(std::move(session_factory)),
      rate_limiter_(rate_limiter),
      frontend_alive_(std::make_shared<LoopAlive>(frontend_loop)),
      slow_log_(options_.slowlog_options) {
#if RAFTPROXY_USE_TE_CORO
  // backend_loop_ 可能为空（Start 时才校验），仅在非空时构造执行器。
  if (backend_loop_ != nullptr) {
    backend_executor_.emplace(backend_loop_);
  }
#endif
}

TeNetProxyServer::Impl::~Impl() {
  Stop();
}

raftkv::Status TeNetProxyServer::Impl::Start() {
  std::lock_guard<std::mutex> lifecycle_lock(stop_lifecycle_mutex_);
  if (started_.load(std::memory_order_acquire)) {
    return raftkv::Status::OK();
  }
  if (stopped_.load(std::memory_order_acquire) ||
      stopping_.load(std::memory_order_acquire)) {
    return raftkv::Status::InvalidArgument(
        "TeNetProxyServer 停止后不能重新启动");
  }
  if (frontend_loop_ == nullptr) {
    return raftkv::Status::InvalidArgument(
        "TeNetProxyServer 缺少前端 EventLoop");
  }
  if (frontend_loop_->IsInLoopThread()) {
    return raftkv::Status::InvalidArgument(
        "TeNetProxyServer::Start 不能在 frontend EventLoop 线程调用");
  }
  if (backend_loop_ == nullptr) {
    return raftkv::Status::InvalidArgument(
        "TeNetProxyServer 缺少后端 EventLoop");
  }
  if (!session_factory_) {
    return raftkv::Status::InvalidArgument(
        "TeNetProxyServer 缺少会话工厂");
  }
  if (options_.listen_ip.empty()) {
    return raftkv::Status::InvalidArgument(
        "TeNetProxyServer 监听地址不能为空");
  }
  if (options_.high_water_mark == 0) {
    return raftkv::Status::InvalidArgument(
        "TeNetProxyServer 高水位不能为 0");
  }
  if (options_.io_threads < 0) {
    return raftkv::Status::InvalidArgument(
        "TeNetProxyServer IO 线程数不能为负");
  }

  raftkv::Status result = raftkv::Status::OK();
  try {
    // 在 frontend_loop 线程创建并启动 TcpServer，确保其生命周期契约满足。
    RunSyncOnLoop(frontend_loop_, [this, &result] {
      auto server = std::make_unique<te::net::TcpServer>(
          frontend_loop_,
          te::net::InetAddress(options_.listen_ip, options_.port),
          "raftproxy_te_net");
      server->SetThreadNum(options_.io_threads);
      server->SetConnectionCallback(
          [this](const te::net::TcpConnectionPtr& connection) {
            HandleConnection(connection);
          });
      server->SetMessageCallback(
          [this](const te::net::TcpConnectionPtr& connection,
                 te::net::Buffer* input,
                 te::net::Timestamp) {
            HandleMessage(connection, input);
          });

      int saved_errno = 0;
      if (!server->Start(&saved_errno)) {
        result = raftkv::Status::IOError(
            "TeNetProxyServer 监听失败: " +
            std::string(std::strerror(saved_errno)));
        return;
      }
      bound_port_.store(
          server->LocalAddress().Port(), std::memory_order_release);
      tcp_server_ = std::move(server);
      started_.store(true, std::memory_order_release);
      if (options_.idle_timeout_ms > 0) {
        // 扫描周期随超时缩短，限制在 10ms 到 1s 之间。
        const double interval_seconds = std::max(
            0.01, std::min(1.0,
                           static_cast<double>(options_.idle_timeout_ms) /
                               4000.0));
        idle_timer_id_ = frontend_loop_->RunEvery(
            interval_seconds, [this] { CheckIdleFrontendSessions(); });
      }
    });
  } catch (const std::exception& error) {
    return raftkv::Status::IOError(
        std::string("TeNetProxyServer 启动失败: ") + error.what());
  }
  return result;
}

void TeNetProxyServer::Impl::Stop() {
  // Stop 需要同步等待两个 Loop 上的任务，禁止在任一 Loop 线程调用，避免自锁。
  if (frontend_loop_ != nullptr &&
      frontend_loop_->IsInLoopThread()) {
    throw std::logic_error(
        "TeNetProxyServer::Stop 不能在 frontend EventLoop 线程调用");
  }
  if (backend_loop_ != nullptr && backend_loop_->IsInLoopThread()) {
    throw std::logic_error(
        "TeNetProxyServer::Stop 不能在 backend EventLoop 线程调用");
  }

  std::lock_guard<std::mutex> lifecycle_lock(stop_lifecycle_mutex_);
  if (stopped_.load(std::memory_order_acquire)) {
    return;
  }

  // 第 0 步：在提交门上先置 stopping，保证此后不再有新的跨 Loop 提交，
  // 已提交的任务均排在后续停机排空任务之前。
  {
    std::lock_guard<std::mutex> lock(submit_mutex_);
    stopping_.store(true, std::memory_order_release);
  }
  if (!started_.load(std::memory_order_acquire)) {
    stopped_.store(true, std::memory_order_release);
    return;
  }

  // 第 1 步：停收新流 —— 在 frontend_loop 线程标记全部前端会话关闭并关闭连接。
  RunSyncOnLoop(frontend_loop_, [this] {
    std::vector<std::shared_ptr<FrontendSession>> sessions;
    {
      std::lock_guard<std::mutex> lock(frontend_sessions_mutex_);
      sessions.reserve(frontend_sessions_.size());
      for (const auto& entry : frontend_sessions_) {
        sessions.push_back(entry.second);
      }
    }
    for (const auto& session : sessions) {
      session->closing.store(true, std::memory_order_release);
      if (auto connection = session->connection.lock()) {
        connection->StopRead();
        connection->ForceClose();
      }
    }
  });

  // 第 2 步：排空后端 —— 先在 backend_loop 线程标记全部后端会话关闭，
  // 再等待所有在途协程归零。此阶段两个 Loop 都必须存活。
  RunSyncOnLoop(backend_loop_, [this] {
    for (auto& entry : backend_sessions_) {
      entry.second->MarkClosing();
    }
#if RAFTPROXY_USE_TE_CORO
    try {
      shutdown_scope_.Spawn(JoinDrainScope());
    } catch (...) {
      // 极端失败时至少标记完成，避免 Stop 永久阻塞。
      std::lock_guard<std::mutex> lock(drain_mutex_);
      scope_joined_ = true;
      drain_cv_.notify_all();
    }
#endif
  });
  {
    std::unique_lock<std::mutex> lock(drain_mutex_);
#if RAFTPROXY_USE_TE_CORO
    // AsyncScope::Join() 完成意味着所有 Drain 协程帧均已销毁且无悬垂协程。
    drain_cv_.wait(lock, [this] {
      return scope_joined_ && in_flight_tasks_ == 0;
    });
#else
    drain_cv_.wait(lock, [this] { return in_flight_tasks_ == 0; });
#endif
  }

  // 第 3 步：清理后端会话 —— 在 backend_loop 线程销毁全部 SessionHandler。
  RunSyncOnLoop(backend_loop_, [this] {
    backend_sessions_.clear();
  });

  // 第 4 步：停前端 —— 在 frontend_loop 线程关闭回写门、清空会话表并销毁
  // TcpServer（其析构契约要求必须在所属 Loop 线程执行）。
  RunSyncOnLoop(frontend_loop_, [this] {
    // 取消空闲扫描定时器，避免停服后沿悬垂 this 回调。
    if (idle_timer_id_.Valid()) {
      frontend_loop_->Cancel(idle_timer_id_);
      idle_timer_id_ = te::net::TimerId();
    }
    frontend_alive_->Disable();
    {
      std::lock_guard<std::mutex> lock(frontend_sessions_mutex_);
      frontend_sessions_.clear();
    }
    tcp_server_.reset();
  });

  started_.store(false, std::memory_order_release);
  stopped_.store(true, std::memory_order_release);
}

std::uint16_t TeNetProxyServer::Impl::Port() const {
  return bound_port_.load(std::memory_order_acquire);
}

std::size_t TeNetProxyServer::Impl::InFlightTaskCount() const {
  std::lock_guard<std::mutex> lock(drain_mutex_);
  return in_flight_tasks_;
}

std::size_t TeNetProxyServer::Impl::ActiveSessionCount() const {
  std::lock_guard<std::mutex> lock(frontend_sessions_mutex_);
  return frontend_sessions_.size();
}

std::vector<SlowLogEntry> TeNetProxyServer::Impl::GetSlowLogEntries(
    std::size_t limit) const {
  return slow_log_.Get(limit);
}

std::size_t TeNetProxyServer::Impl::RejectedConnectionCount() const {
  return rejected_connections_.load(std::memory_order_relaxed);
}

std::size_t TeNetProxyServer::Impl::HighWaterMarkEventCount() const {
  return backpressure_stats_->high_water_mark_events.load(
      std::memory_order_relaxed);
}

std::size_t TeNetProxyServer::Impl::BackpressureResumeCount() const {
  return backpressure_stats_->backpressure_resume_events.load(
      std::memory_order_relaxed);
}

void TeNetProxyServer::Impl::HandleConnection(
    const te::net::TcpConnectionPtr& connection) {
  if (!connection->Connected()) {
    std::uint64_t session_id = 0;
    bool had_session = false;
    {
      std::lock_guard<std::mutex> lock(frontend_sessions_mutex_);
      const auto iterator =
          frontend_sessions_.find(connection->Name());
      if (iterator != frontend_sessions_.end()) {
        iterator->second->closing.store(
            true, std::memory_order_release);
        session_id = iterator->second->session_id;
        frontend_sessions_.erase(iterator);
        had_session = true;
      }
    }
    connection->SetHighWaterMarkCallback(
        te::net::HighWaterMarkCallback{}, 0);
    connection->SetWriteCompleteCallback(
        te::net::WriteCompleteCallback{});
    connection->SetContext(std::any{});
    if (had_session) {
      // 前端断开只投递事件到后端 Loop，绝不在前端线程析构会话。
      std::lock_guard<std::mutex> lock(submit_mutex_);
      if (!stopping_.load(std::memory_order_acquire)) {
        backend_loop_->QueueInLoop(
            [this, session_id] {
              HandleBackendDisconnected(session_id);
            });
      }
    }
    return;
  }

  if (stopping_.load(std::memory_order_acquire)) {
    connection->ForceClose();
    return;
  }

  std::uint64_t session_id = 0;
  std::shared_ptr<FrontendSession> session;
  bool accepted = false;
  {
    std::lock_guard<std::mutex> lock(submit_mutex_);
    if (!stopping_.load(std::memory_order_acquire)) {
      bool admitted = true;
      {
        std::lock_guard<std::mutex> sessions_lock(
            frontend_sessions_mutex_);
        // 超过最大连接数时拒绝：在分配会话前判定，不入表、不投递后端。
        if (options_.max_connections > 0 &&
            frontend_sessions_.size() >= options_.max_connections) {
          rejected_connections_.fetch_add(1, std::memory_order_relaxed);
          admitted = false;
        } else {
          session_id =
              next_session_id_.fetch_add(1, std::memory_order_relaxed);
          session = std::make_shared<FrontendSession>(session_id);
          session->connection = connection;
          connection->SetContext(session);
          frontend_sessions_.emplace(connection->Name(), session);
        }
      }
      if (admitted) {
        backend_loop_->QueueInLoop(
            [this, session_id,
             weak_session = std::weak_ptr<FrontendSession>(session)] {
              HandleBackendConnected(session_id, weak_session);
            });
        accepted = true;
      }
    }
  }
  if (!accepted) {
    if (session) {
      session->closing.store(true, std::memory_order_release);
      connection->SetContext(std::any{});
    }
    connection->ForceClose();
    return;
  }

  // 仅在准入成功后注册单连接背压回调；弱引用保证停机/断连后无悬垂捕获。
  const std::weak_ptr<FrontendSession> weak_session(session);
  const std::weak_ptr<LoopAlive> weak_alive = frontend_alive_;
  const std::shared_ptr<BackpressureStats> stats = backpressure_stats_;
  const std::size_t high_water_mark = options_.high_water_mark;

  // 高水位回调：置位背压并停止读取；陈旧回调通过输出缓冲现状二次校验。
  connection->SetHighWaterMarkCallback(
      [weak_session, stats, high_water_mark](
          const te::net::TcpConnectionPtr& conn, std::size_t) {
        const std::shared_ptr<FrontendSession> frontend =
            weak_session.lock();
        if (!frontend ||
            frontend->closing.load(std::memory_order_acquire) ||
            !conn->Connected()) {
          return;
        }
        // 回调异步投递，若输出缓冲已回落低于水位则放弃置位，避免死锁。
        if (conn->OutputBuffer()->ReadableBytes() < high_water_mark) {
          return;
        }
        if (!frontend->backpressured.exchange(
                true, std::memory_order_acq_rel)) {
          stats->high_water_mark_events.fetch_add(
              1, std::memory_order_relaxed);
          conn->StopRead();
        }
      },
      high_water_mark);

  // 写完成回调：解除背压，恢复读取、后端排空与前端残留输入解析。
  connection->SetWriteCompleteCallback(
      [this, weak_session, weak_alive, stats](
          const te::net::TcpConnectionPtr& conn) {
        const std::shared_ptr<FrontendSession> frontend =
            weak_session.lock();
        if (!frontend ||
            frontend->closing.load(std::memory_order_acquire) ||
            !conn->Connected()) {
          return;
        }
        const std::shared_ptr<LoopAlive> alive = weak_alive.lock();
        if (!alive || !alive->IsAlive()) {
          return;
        }
        // 回调异步投递，若后续 SendInLoop 已再次填充输出缓冲则放弃提前恢复，
        // 等待下一轮写空回调再解除背压（此时 IsWriting 仍为 true）。
        if (conn->OutputBuffer()->ReadableBytes() > 0) {
          return;
        }
        if (!frontend->backpressured.exchange(
                false, std::memory_order_acq_rel)) {
          return;
        }
        stats->backpressure_resume_events.fetch_add(
            1, std::memory_order_relaxed);
        conn->StartRead();
        const std::uint64_t session_id = frontend->session_id;
        {
          std::lock_guard<std::mutex> lock(submit_mutex_);
          if (!stopping_.load(std::memory_order_acquire) &&
              !frontend->closing.load(std::memory_order_acquire)) {
            try {
              backend_loop_->QueueInLoop(
                  [this, session_id, weak_session] {
                    HandleBackendResume(session_id, weak_session);
                  });
            } catch (...) {
              // 入队失败时交由连接关闭路径回收会话。
            }
          }
        }
        if (conn->InputBuffer()->ReadableBytes() > 0) {
          const te::net::TcpConnectionPtr conn_copy = conn;
          const std::weak_ptr<FrontendSession> weak = weak_session;
          try {
            conn->GetLoop()->QueueInLoop(
                [this, weak, weak_alive, conn_copy] {
                  const std::shared_ptr<LoopAlive> alive_copy =
                      weak_alive.lock();
                  if (!alive_copy || !alive_copy->IsAlive()) {
                    return;
                  }
                  const std::shared_ptr<FrontendSession> session =
                      weak.lock();
                  if (!session ||
                      session->closing.load(
                          std::memory_order_acquire) ||
                      !conn_copy->Connected()) {
                    return;
                  }
                  if (session->backpressured.load(
                          std::memory_order_acquire)) {
                    return;
                  }
                  if (conn_copy->InputBuffer()->ReadableBytes() > 0) {
                    try {
                      HandleMessage(conn_copy,
                                    conn_copy->InputBuffer());
                    } catch (...) {
                      // 重驱动解析异常不向事件循环抛出。
                    }
                  }
                });
          } catch (...) {
            // 入队失败时等待后续可读事件驱动解析。
          }
        }
      });
}

void TeNetProxyServer::Impl::HandleMessage(
    const te::net::TcpConnectionPtr& connection,
    te::net::Buffer* input) {
  if (stopping_.load(std::memory_order_acquire)) {
    connection->ForceClose();
    return;
  }
  const auto& context = connection->GetContext();
  std::shared_ptr<FrontendSession> session;
  if (context.has_value()) {
    try {
      session =
          std::any_cast<std::shared_ptr<FrontendSession>>(context);
    } catch (const std::bad_any_cast&) {
      session.reset();
    }
  }
  if (!session) {
    connection->ForceClose();
    return;
  }
  if (session->closing.load(std::memory_order_acquire)) {
    return;
  }
  // 收到客户端数据即刷新活跃时间。
  session->last_active_steady_ms.store(
      SteadyNowMs(), std::memory_order_relaxed);

  while (input->ReadableBytes() > 0) {
    // 背压期间暂停解析流水线，未消费字节留在 input 等待恢复重驱动。
    if (session->backpressured.load(std::memory_order_acquire)) {
      break;
    }
    RespValue command;
    std::size_t consumed = 0;
    // 直接在 te::net::Buffer 上做零拷贝视图解析，仅在 kOk 后消费字节。
    const ParseResult result = TryParse(
        input->ToStringView(), &command, &consumed,
        options_.parser_options);
    if (result == ParseResult::kIncomplete) {
      break;
    }
    if (result == ParseResult::kProtocolError) {
      session->closing.store(true, std::memory_order_release);
      // ForceClose 优先快速断连以抵御恶意/超限客户端；写缓冲满时可能截断 -ERR。
      connection->Send("-ERR Protocol error\r\n");
      connection->ForceClose();
      return;
    }
    input->Retrieve(consumed);
    const std::uint64_t session_id = session->session_id;
    bool rejected = false;
    {
      std::lock_guard<std::mutex> lock(submit_mutex_);
      if (stopping_.load(std::memory_order_acquire) ||
          session->closing.load(std::memory_order_acquire)) {
        rejected = true;
      } else {
        backend_loop_->QueueInLoop(
            [this, session_id, command = std::move(command)]() mutable {
              DispatchCommand(session_id, std::move(command));
            });
      }
    }
    if (rejected) {
      // 在提交门临界区外关闭连接，保持最小临界区。
      connection->ForceClose();
      return;
    }
  }
}

// 周期扫描并踢出空闲超时的前端会话；快照释放锁后再关闭连接。
void TeNetProxyServer::Impl::CheckIdleFrontendSessions() {
  if (stopping_.load(std::memory_order_acquire) ||
      stopped_.load(std::memory_order_acquire) ||
      options_.idle_timeout_ms == 0) {
    return;
  }
  const std::int64_t now_ms = SteadyNowMs();
  std::vector<std::shared_ptr<FrontendSession>> expired;
  {
    std::lock_guard<std::mutex> lock(frontend_sessions_mutex_);
    for (const auto& entry : frontend_sessions_) {
      const std::shared_ptr<FrontendSession>& session = entry.second;
      if (session->closing.load(std::memory_order_relaxed)) {
        continue;
      }
      const std::int64_t last_active_ms =
          session->last_active_steady_ms.load(std::memory_order_relaxed);
      // 无符号差值比较，避免超大 idle_timeout_ms 转 int64_t 溢出为负。
      if (now_ms > last_active_ms &&
          static_cast<std::uint64_t>(now_ms - last_active_ms) >=
              options_.idle_timeout_ms) {
        expired.push_back(session);
      }
    }
  }
  for (const std::shared_ptr<FrontendSession>& session : expired) {
    session->closing.store(true, std::memory_order_release);
    if (auto connection = session->connection.lock()) {
      connection->ForceClose();
    }
  }
}

void TeNetProxyServer::Impl::HandleBackendConnected(
    std::uint64_t session_id,
    std::weak_ptr<FrontendSession> weak_session) {
  if (stopping_.load(std::memory_order_acquire)) {
    return;
  }
  const std::shared_ptr<FrontendSession> frontend =
      weak_session.lock();
  if (!frontend ||
      frontend->closing.load(std::memory_order_acquire)) {
    return;
  }

  std::unique_ptr<SessionHandler> handler;
  try {
    handler = session_factory_();
  } catch (...) {
    handler.reset();
  }
  if (!handler) {
    frontend->closing.store(true, std::memory_order_release);
    const std::shared_ptr<LoopAlive> alive = frontend_alive_;
    if (alive) {
      alive->Post([weak_session] {
        if (auto session = weak_session.lock()) {
          session->closing.store(true, std::memory_order_release);
          if (auto connection = session->connection.lock()) {
            connection->ForceClose();
          }
        }
      });
    }
    return;
  }

  auto session = std::make_shared<BackendSession>(
      session_id, weak_session, frontend_alive_, this,
      std::move(handler), rate_limiter_);
  backend_sessions_.emplace(session_id, std::move(session));
}

void TeNetProxyServer::Impl::HandleBackendDisconnected(
    std::uint64_t session_id) {
  const auto iterator = backend_sessions_.find(session_id);
  if (iterator == backend_sessions_.end()) {
    return;
  }
  const std::shared_ptr<BackendSession> session = iterator->second;
  session->MarkClosing();
  if (!session->IsDraining()) {
    // 会话无在途协程，立即在 backend_loop 线程移除并析构。
    backend_sessions_.erase(iterator);
  }
}

void TeNetProxyServer::Impl::DispatchCommand(
    std::uint64_t session_id, RespValue command) {
  const auto iterator = backend_sessions_.find(session_id);
  if (iterator == backend_sessions_.end()) {
    return;
  }
  const std::shared_ptr<BackendSession> session = iterator->second;
  try {
    session->EnqueueCommand(std::move(command));
  } catch (...) {
    // 派发协程失败时关闭会话并按无在途任务回收。
    session->MarkClosing();
    if (!session->IsDraining()) {
      backend_sessions_.erase(session_id);
    }
  }
}

void TeNetProxyServer::Impl::HandleBackendResume(
    std::uint64_t session_id,
    std::weak_ptr<FrontendSession> weak_session) {
  if (stopping_.load(std::memory_order_acquire)) {
    return;
  }
  const auto iterator = backend_sessions_.find(session_id);
  if (iterator == backend_sessions_.end()) {
    return;
  }
  const std::shared_ptr<BackendSession> session = iterator->second;
  try {
    session->ResumeDrain();
  } catch (...) {
    // 恢复排空异常时关闭会话并按无在途任务回收。
    session->MarkClosing();
    if (!session->IsDraining()) {
      backend_sessions_.erase(session_id);
    }
    const std::shared_ptr<LoopAlive> alive = frontend_alive_;
    if (alive) {
      alive->Post([weak_session] {
        if (auto frontend = weak_session.lock()) {
          frontend->closing.store(true, std::memory_order_release);
          if (auto connection = frontend->connection.lock()) {
            connection->ForceClose();
          }
        }
      });
    }
  }
}

void TeNetProxyServer::Impl::RemoveBackendSession(
    std::uint64_t session_id) {
  backend_sessions_.erase(session_id);
}

void TeNetProxyServer::Impl::AddInFlightTask() {
  std::lock_guard<std::mutex> lock(drain_mutex_);
  ++in_flight_tasks_;
}

void TeNetProxyServer::Impl::RemoveInFlightTask() {
  std::lock_guard<std::mutex> lock(drain_mutex_);
  if (in_flight_tasks_ > 0) {
    --in_flight_tasks_;
  }
  // 持锁通知，避免等待方提前返回并销毁栈上条件变量。
  drain_cv_.notify_all();
}

#if RAFTPROXY_USE_TE_CORO
void TeNetProxyServer::Impl::SpawnDrain(
    std::shared_ptr<BackendSession> session) {
  drain_scope_.Spawn(BackendSession::Drain(std::move(session)));
}

Task<void> TeNetProxyServer::Impl::JoinDrainScope() {
  try {
    co_await drain_scope_.Join();
  } catch (...) {
    // Drain 内部已捕获业务异常；吞掉 scope 的意外异常保证停机收尾。
  }
  // 确保在 backend_loop 线程完成收尾，使 shutdown_scope_ 在 ~Impl 前归零。
  if (backend_executor_ && !backend_executor_->IsInExecutorThread()) {
    try {
      co_await te::coro::SwitchTo(*backend_executor_);
    } catch (...) {
      // SwitchTo 异常时仍需继续置位并通知，避免 Stop() 永久等待。
    }
  }
  {
    std::lock_guard<std::mutex> lock(drain_mutex_);
    scope_joined_ = true;
    // 持锁通知，避免等待方提前返回并销毁栈上条件变量。
    drain_cv_.notify_all();
  }
  co_return;
}
#endif

TeNetProxyServer::Impl::BackendSession::BackendSession(
    std::uint64_t session_id,
    std::weak_ptr<FrontendSession> frontend_session,
    std::weak_ptr<LoopAlive> frontend_alive,
    Impl* owner,
    std::unique_ptr<SessionHandler> handler,
    TokenBucketRateLimiter* rate_limiter)
    : session_id_(session_id),
      frontend_session_(std::move(frontend_session)),
      frontend_alive_(std::move(frontend_alive)),
      owner_(owner),
      handler_(std::move(handler)),
      rate_limiter_(rate_limiter) {}

void TeNetProxyServer::Impl::BackendSession::EnqueueCommand(
    RespValue command) {
  if (closing_) {
    return;
  }
  commands_.push_back(std::move(command));
  StartDrain();
}

void TeNetProxyServer::Impl::BackendSession::MarkClosing() {
  closing_ = true;
  commands_.clear();
}

bool TeNetProxyServer::Impl::BackendSession::IsDraining() const {
#if RAFTPROXY_USE_TE_CORO
  return draining_;
#else
  return drain_task_.has_value() && !drain_task_->Done();
#endif
}

bool TeNetProxyServer::Impl::BackendSession::IsBackpressured(
    const std::weak_ptr<FrontendSession>& frontend_session) {
  if (const std::shared_ptr<FrontendSession> frontend =
          frontend_session.lock()) {
    return frontend->backpressured.load(std::memory_order_acquire);
  }
  return false;
}

void TeNetProxyServer::Impl::BackendSession::ResumeDrain() {
  if (closing_ || commands_.empty() ||
      IsBackpressured(frontend_session_)) {
    return;
  }
  StartDrain();
}

void TeNetProxyServer::Impl::BackendSession::SendResponse(
    const RespValue& response) {
  raftkv::Buffer buffer;
  Encode(response, &buffer);
  std::string payload(buffer.Peek(), buffer.ReadableBytes());
  const std::shared_ptr<LoopAlive> alive = frontend_alive_.lock();
  if (!alive) {
    return;
  }
  const std::weak_ptr<FrontendSession> weak_session =
      frontend_session_;
  // 后端只持 weak_ptr 与负载，投递到 frontend_loop 后再次校验存活性。
  alive->Post([weak_session, payload = std::move(payload)] {
    const std::shared_ptr<FrontendSession> session = weak_session.lock();
    if (!session ||
        session->closing.load(std::memory_order_acquire)) {
      return;
    }
    const std::shared_ptr<te::net::TcpConnection> connection =
        session->connection.lock();
    if (connection && connection->Connected()) {
      connection->Send(payload);
    }
  });
}

#if RAFTPROXY_USE_TE_CORO
void TeNetProxyServer::Impl::BackendSession::StartDrain() {
  if (draining_ || closing_ || commands_.empty()) {
    return;
  }
  draining_ = true;
  owner_->AddInFlightTask();
  try {
    owner_->SpawnDrain(shared_from_this());
  } catch (...) {
    // Spawn 异常时回滚状态与在途计数，避免泄漏与停机死等。
    draining_ = false;
    owner_->RemoveInFlightTask();
    throw;
  }
}

Task<void> TeNetProxyServer::Impl::BackendSession::Drain(
    std::shared_ptr<BackendSession> self) {
  struct Guard {
    BackendSession* session;
    bool finished = false;
    ~Guard() {
      if (finished) {
        return;
      }
      // 异常路径：关闭会话、移除 map 并释放在途计数。
      // 若析构发生在外来线程，避免跨线程修改会话状态/析构 handler。
      if (session->owner_->backend_executor_.has_value() &&
          !session->owner_->backend_executor_->IsInExecutorThread()) {
        session->owner_->RemoveInFlightTask();
        return;
      }
      session->closing_ = true;
      session->draining_ = false;
      session->owner_->RemoveBackendSession(session->session_id_);
      session->owner_->RemoveInFlightTask();
    }
  } guard{self.get()};

  while (!self->closing_ && !self->commands_.empty()) {
    // 背压期间保留 commands_ 中的待执行命令并退出本轮排空。
    if (IsBackpressured(self->frontend_session_)) {
      break;
    }
    RespValue command = std::move(self->commands_.front());
    self->commands_.pop_front();
    RespValue response;
    if (self->rate_limiter_ != nullptr &&
        !self->rate_limiter_->Allow()) {
      response = MakeError("ERR rate limit exceeded");
    } else {
      std::optional<RespValue> slowlog_response;
      // 未认证或处于 MULTI 事务态时必须交给 handler，保证鉴权与事务语义。
      if (self->handler_->is_authenticated() &&
          !self->handler_->is_transaction_active()) {
        try {
          slowlog_response =
              self->owner_->slow_log_.TryHandleSlowLogCommand(command);
        } catch (...) {
          slowlog_response = MakeError("ERR slowlog execution failed");
        }
      }
      if (slowlog_response.has_value()) {
        // SLOWLOG 诊断命令直接回包，不计入慢查询。
        response = std::move(*slowlog_response);
      } else {
        const auto start = std::chrono::steady_clock::now();
        try {
          response = co_await self->handler_->Execute(command);
        } catch (const std::exception& error) {
          response = MakeError(
              std::string("ERR session execution failed: ") +
              error.what());
        } catch (...) {
          response = MakeError("ERR session execution failed");
        }
        const std::uint64_t duration_us =
            static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - start)
                    .count());
        try {
          self->owner_->slow_log_.MaybeRecord(duration_us, command);
        } catch (...) {
          // 慢日志记录失败不影响正常响应。
        }
      }
    }
    // handler 可能在其他线程恢复协程，先切回 backend_loop 再访问会话状态。
    if (!self->owner_->backend_executor_->IsInExecutorThread()) {
      co_await te::coro::SwitchTo(*self->owner_->backend_executor_);
    }
    self->SendResponse(response);
  }

  self->draining_ = false;
  if (self->closing_) {
    self->owner_->RemoveBackendSession(self->session_id_);
  } else if (!self->commands_.empty() &&
             !IsBackpressured(self->frontend_session_)) {
    // 仅在非背压时续跑，避免背压期间自旋重派生 Drain。
    self->StartDrain();
  }
  self->owner_->RemoveInFlightTask();
  guard.finished = true;
  co_return;
}
#else
TeNetProxyServer::Impl::BackendSession::FinishDrainAwaiter::
    FinishDrainAwaiter(raftkv::EventLoop* loop,
                       std::shared_ptr<BackendSession> self)
    : loop_(loop), self_(std::move(self)) {}

void TeNetProxyServer::Impl::BackendSession::FinishDrainAwaiter::
    await_suspend(std::coroutine_handle<>) {
  std::shared_ptr<BackendSession> self = std::move(self_);
  BackendSession* state = self.get();
  loop_->QueueInLoop([state, self = std::move(self)]() {
    state->FinishDrain();
  });
}

void TeNetProxyServer::Impl::BackendSession::StartDrain() {
  if (drain_task_.has_value() && !drain_task_->Done()) {
    return;
  }
  if (drain_task_.has_value()) {
    drain_task_.reset();
  }
  if (closing_ || commands_.empty()) {
    return;
  }
  drain_task_.emplace(Drain());
  owner_->AddInFlightTask();
  try {
    drain_task_->Resume();
    if (drain_task_->Done()) {
      // 正常 Drain 必然挂起在 FinishDrainAwaiter；提前结束说明异常终止，
      // 通过 Result() 重抛后走统一清理路径。
      std::move(*drain_task_).Result();
      throw std::logic_error("Drain 未挂起即结束");
    }
  } catch (...) {
    // Resume/await_suspend 抛出时回收协程与状态，避免在途计数泄漏。
    drain_task_.reset();
    closing_ = true;
    owner_->RemoveBackendSession(session_id_);
    owner_->RemoveInFlightTask();
    throw;
  }
}

Task<void> TeNetProxyServer::Impl::BackendSession::Drain() {
  while (!closing_ && !commands_.empty()) {
    // 背压期间保留 commands_ 中的待执行命令并退出本轮排空。
    if (IsBackpressured(frontend_session_)) {
      break;
    }
    RespValue command = std::move(commands_.front());
    commands_.pop_front();
    RespValue response;
    bool executed = false;
    try {
      if (rate_limiter_ != nullptr && !rate_limiter_->Allow()) {
        response = MakeError("ERR rate limit exceeded");
      } else {
        std::optional<RespValue> slowlog_response;
        // 未认证或处于 MULTI 事务态时必须交给 handler，保证鉴权与事务语义。
        if (handler_->is_authenticated() &&
            !handler_->is_transaction_active()) {
          try {
            slowlog_response =
                owner_->slow_log_.TryHandleSlowLogCommand(command);
          } catch (...) {
            slowlog_response = MakeError("ERR slowlog execution failed");
          }
        }
        if (slowlog_response.has_value()) {
          // SLOWLOG 诊断命令直接回包，不计入慢查询。
          response = std::move(*slowlog_response);
        } else {
          executed = true;
        }
      }
    } catch (...) {
      response = MakeError("ERR rate limit check failed");
    }
    if (executed) {
      const auto start = std::chrono::steady_clock::now();
      try {
        response = co_await handler_->Execute(command);
      } catch (const std::exception& error) {
        response = MakeError(
            std::string("ERR session execution failed: ") +
            error.what());
      } catch (...) {
        response = MakeError("ERR session execution failed");
      }
      const std::uint64_t duration_us =
          static_cast<std::uint64_t>(
              std::chrono::duration_cast<std::chrono::microseconds>(
                  std::chrono::steady_clock::now() - start)
                  .count());
      try {
        owner_->slow_log_.MaybeRecord(duration_us, command);
      } catch (...) {
        // 慢日志记录失败不影响正常响应。
      }
    }
    try {
      SendResponse(response);
    } catch (...) {
      closing_ = true;
      break;
    }
  }
  // 无论循环中发生何种异常，都必须挂起并投递 FinishDrain，避免协程帧与计数泄漏。
  co_await FinishDrainAwaiter(
      owner_->backend_loop_, shared_from_this());
}

void TeNetProxyServer::Impl::BackendSession::FinishDrain() {
  // 该函数运行在 backend_loop 线程；此时 Drain 已挂起在 FinishDrainAwaiter。
  // RAII 守卫保证 StartDrain 抛异常时本轮在途计数也必定归还。
  struct InFlightGuard {
    Impl* owner;
    ~InFlightGuard() { owner->RemoveInFlightTask(); }
  } guard{owner_};
  drain_task_.reset();
  if (closing_) {
    owner_->RemoveBackendSession(session_id_);
    return;
  }
  if (!commands_.empty() &&
      !IsBackpressured(frontend_session_)) {
    // 仅在非背压时续跑；背压解除后由 HandleBackendResume 驱动。
    try {
      StartDrain();
    } catch (...) {
      closing_ = true;
      owner_->RemoveBackendSession(session_id_);
    }
  }
}
#endif

TeNetProxyServer::TeNetProxyServer(
    te::net::EventLoop* frontend_loop,
    raftkv::EventLoop* backend_loop,
    TeNetProxyServerOptions options,
    SessionFactory session_factory,
    TokenBucketRateLimiter* rate_limiter)
    : impl_(std::make_unique<Impl>(
          frontend_loop, backend_loop, std::move(options),
          std::move(session_factory), rate_limiter)) {}

TeNetProxyServer::~TeNetProxyServer() = default;

raftkv::Status TeNetProxyServer::Start() {
  return impl_->Start();
}

void TeNetProxyServer::Stop() {
  impl_->Stop();
}

std::uint16_t TeNetProxyServer::Port() const {
  return impl_->Port();
}

std::size_t TeNetProxyServer::InFlightTaskCount() const {
  return impl_->InFlightTaskCount();
}

std::size_t TeNetProxyServer::ActiveSessionCount() const {
  return impl_->ActiveSessionCount();
}

std::vector<SlowLogEntry> TeNetProxyServer::GetSlowLogEntries(
    std::size_t limit) const {
  return impl_->GetSlowLogEntries(limit);
}

std::size_t TeNetProxyServer::RejectedConnectionCount() const {
  return impl_->RejectedConnectionCount();
}

std::size_t TeNetProxyServer::HighWaterMarkEventCount() const {
  return impl_->HighWaterMarkEventCount();
}

std::size_t TeNetProxyServer::BackpressureResumeCount() const {
  return impl_->BackpressureResumeCount();
}

}  // namespace raftproxy

#endif  // RAFTPROXY_USE_TE_NET
