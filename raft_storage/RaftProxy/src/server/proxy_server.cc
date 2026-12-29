#include "raftproxy/server/proxy_server.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstddef>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "raftkv/net/buffer.h"
#include "raftkv/common/slice.h"
#include "raftkv/net/event_loop.h"
#include "raftkv/net/tcp_connection.h"
#include "raftkv/net/tcp_server.h"
#include "raftproxy/protocol/resp_parser.h"
#include "raftproxy/protocol/resp_value.h"
#include "raftproxy/server/rate_limiter.h"
#include "raftproxy/server/session_handler.h"
#include "raftproxy/storage_client/kv_backend_client.h"
#include "raftproxy/txn/txn_coordinator.h"

#if RAFTPROXY_USE_TE_CORO
#include "te/coro/async_scope.h"
#endif

#if RAFTPROXY_ENABLE_TELEMETRY
#include "telemetry/metrics_registry.h"
#endif

namespace raftproxy {

namespace {

// 返回单调时钟毫秒时间戳，用于空闲超时判断。
std::int64_t SteadyNowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

}  // namespace

class ProxyServer::Impl {
 public:
  Impl(raftkv::EventLoop* loop,
       ProxyServerOptions options,
       SessionFactory session_factory,
       TokenBucketRateLimiter* rate_limiter)
      : loop_(loop),
        options_(std::move(options)),
        session_factory_(std::move(session_factory)),
        rate_limiter_(rate_limiter),
        tcp_server_(
            loop, "raftproxy", options_.port, 0, options_.listen_ip),
        slow_log_(options_.slowlog_options) {
    if (loop_ == nullptr) {
      throw std::invalid_argument("ProxyServer 的 EventLoop 不能为空");
    }
    if (options_.listen_ip.empty()) {
      throw std::invalid_argument("ProxyServer 监听地址不能为空");
    }
    if (!session_factory_) {
      throw std::invalid_argument("ProxyServer 缺少会话工厂");
    }
    if (options_.high_water_mark == 0) {
      throw std::invalid_argument("ProxyServer 高水位不能为 0");
    }
  }

  ~Impl() { ShutdownWorker(); }

  raftkv::Status Start() {
    if (started_.load()) {
      return raftkv::Status::OK();
    }
    if (stopped_.load()) {
      return raftkv::Status::InvalidArgument(
          "ProxyServer 停止后不能重新启动");
    }

    tcp_server_.SetHighWaterMark(options_.high_water_mark);
    tcp_server_.SetConnectionCallback(
        [this](const raftkv::TcpConnectionPtr& connection) {
          HandleConnection(connection);
        });
    tcp_server_.SetMessageCallback(
        [this](const raftkv::TcpConnectionPtr& connection,
               raftkv::Buffer* input) {
          HandleMessage(connection, input);
        });

    const raftkv::Status status = tcp_server_.Start();
    if (!status.ok()) {
      return status;
    }
    started_.store(true);
    if (options_.idle_timeout_ms > 0) {
      // 扫描周期随超时缩短，但限制在 10ms 到 1000ms 之间。
      const std::uint64_t interval_ms = std::max<std::uint64_t>(
          10, std::min<std::uint64_t>(1000, options_.idle_timeout_ms / 4));
      idle_timer_id_ = loop_->RunEvery(
          interval_ms, [this] { CheckIdleSessions(); });
    }
    shutdown_thread_ = std::jthread(
        [this](std::stop_token token) {
          {
            std::unique_lock<std::mutex> lock(stop_mutex_);
            stop_cv_.wait(
                lock, token, [] { return false; });
          }
          loop_->RunInLoop([this] { StopInLoop(); });
          {
            std::lock_guard<std::mutex> stop_lock(stop_mutex_);
            stop_scheduled_ = true;
          }
          stop_cv_.notify_all();
        });
    return raftkv::Status::OK();
  }

  void RequestStop() {
    if (shutdown_thread_.joinable()) {
      shutdown_thread_.request_stop();
    }
  }

  uint16_t Port() const { return tcp_server_.Port(); }

  std::vector<ClientSessionSummary> GetClientSummaries() const {
    std::vector<ClientSessionSummary> summaries;
    {
      // 持锁期间只做轻量值拷贝，避免暴露会话对象。
      std::lock_guard<std::mutex> lock(sessions_mutex_);
      summaries.reserve(sessions_.size());
      for (const auto& entry : sessions_) {
        summaries.push_back(entry.second->SnapshotSummary());
      }
    }
    std::sort(
        summaries.begin(), summaries.end(),
        [](const ClientSessionSummary& left,
           const ClientSessionSummary& right) {
          return left.id < right.id;
        });
    return summaries;
  }

  std::string FormatClientList() const {
    const std::vector<ClientSessionSummary> summaries =
        GetClientSummaries();
    std::string output;
    for (const ClientSessionSummary& summary : summaries) {
      // 替换名称中的空白与换行，保证每行一个连接。
      std::string safe_name = summary.name;
      for (char& character : safe_name) {
        if (std::isspace(static_cast<unsigned char>(character)) != 0) {
          character = '_';
        }
      }
      output += "id=" + std::to_string(summary.id) +
                " name=" + safe_name +
                " cmds=" +
                std::to_string(summary.commands_processed) + "\n";
    }
    return output;
  }

  std::string FormatInfo() const {
    std::size_t connected_clients = 0;
    {
      std::lock_guard<std::mutex> lock(sessions_mutex_);
      connected_clients = sessions_.size();
    }
    return "# Server\r\nraftproxy_version:0.1.0\r\n"
           "# Clients\r\nconnected_clients:" +
           std::to_string(connected_clients) +
           "\r\n# Stats\r\ntotal_commands_processed:" +
           std::to_string(
               total_commands_processed_.load(std::memory_order_relaxed)) +
           "\r\n";
  }

  std::vector<SlowLogEntry> GetSlowLogEntries(std::size_t limit) const {
    return slow_log_.Get(limit);
  }

  std::size_t RejectedConnectionCount() const {
    return rejected_connections_.load(std::memory_order_relaxed);
  }

#if RAFTPROXY_ENABLE_TELEMETRY
  void SetMetricsRegistry(
      telemetry::MetricsRegistry* metrics,
      TxnCoordinator* coordinator,
      KvBackendClient* backend) {
    metrics_ = metrics;
    if (coordinator != nullptr) {
      coordinator->SetMetricsRegistry(metrics);
    }
    if (backend != nullptr) {
      backend->SetMetricsRegistry(metrics);
    }
  }
#endif

 private:
  class ConnectionState
      : public std::enable_shared_from_this<ConnectionState> {
   public:
    ConnectionState(
        raftkv::EventLoop* loop,
        raftkv::TcpConnectionPtr connection,
        std::unique_ptr<SessionHandler> handler,
        TokenBucketRateLimiter* rate_limiter,
        Impl* owner,
        std::uint64_t session_id,
        std::string session_name,
        std::function<void()> remove_callback)
        : loop_(loop),
          connection_(std::move(connection)),
          handler_(std::move(handler)),
          rate_limiter_(rate_limiter),
          owner_(owner),
          id_(session_id),
          name_(std::move(session_name)),
          remove_callback_(std::move(remove_callback)),
          last_active_steady_ms_(SteadyNowMs()) {}

    // 返回最近活跃时间（单调时钟毫秒）。
    std::int64_t last_active_steady_ms() const {
      return last_active_steady_ms_.load(std::memory_order_relaxed);
    }

    // 空闲超时关闭：标记停止并强制断开连接。
    void ForceCloseForIdle() {
      MarkClosing();
      connection_->ForceClose();
    }

    // 生成会话只读摘要，供诊断命令跨线程读取。
    ClientSessionSummary SnapshotSummary() const {
      ClientSessionSummary summary;
      summary.id = id_;
      summary.name = name_;
      summary.commands_processed =
          commands_processed_.load(std::memory_order_relaxed);
      return summary;
    }

    void OnMessage(raftkv::Buffer* input) {
      last_active_steady_ms_.store(
          SteadyNowMs(), std::memory_order_relaxed);
      if (closing_) {
        return;
      }
      while (connection_->Connected()) {
        RespValue command;
        const ParseResult result = TryParse(input, &command);
        if (result == ParseResult::kIncomplete) {
          break;
        }
        if (result == ParseResult::kProtocolError) {
          Send(MakeError("ERR Protocol error"));
          connection_->ForceClose();
          return;
        }
        commands_.push_back(std::move(command));
      }
      StartDrain();
    }

    void MarkClosing() {
      closing_ = true;
      commands_.clear();
    }

    void OnConnectionClosed() {
      MarkClosing();
#if RAFTPROXY_USE_TE_CORO
      if (draining_) {
        return;
      }
#else
      if (drain_task_.has_value() && !drain_task_->Done()) {
        return;
      }
#endif
      RemoveSession();
    }

   private:
#if !RAFTPROXY_USE_TE_CORO
    class FinishDrainAwaiter {
     public:
      FinishDrainAwaiter(
          raftkv::EventLoop* loop,
          std::shared_ptr<ConnectionState> self)
          : loop_(loop), self_(std::move(self)) {}

      bool await_ready() const noexcept { return false; }

      void await_suspend(std::coroutine_handle<>) {
        std::shared_ptr<ConnectionState> self = std::move(self_);
        ConnectionState* state = self.get();
        loop_->QueueInLoop(
            [state, self = std::move(self)] {
              state->FinishDrain();
            });
      }

      void await_resume() const noexcept {}

     private:
      raftkv::EventLoop* loop_;
      std::shared_ptr<ConnectionState> self_;
    };
#endif

    void StartDrain() {
#if RAFTPROXY_USE_TE_CORO
      if (draining_) {
        return;
      }
      if (closing_ || commands_.empty() || !connection_->Connected()) {
        return;
      }
      draining_ = true;
      try {
        owner_->drain_scope_.Spawn(Drain(shared_from_this()));
      } catch (...) {
        draining_ = false;
        throw;
      }
#else
      if (drain_task_.has_value() && !drain_task_->Done()) {
        return;
      }
      if (drain_task_.has_value()) {
        drain_task_.reset();
      }
      if (commands_.empty() || !connection_->Connected()) {
        return;
      }

      drain_task_.emplace(Drain());
      drain_task_->Resume();
#endif
    }

#if RAFTPROXY_ENABLE_TELEMETRY
    class CommandScopeGuard {
     public:
      explicit CommandScopeGuard(Impl* owner)
          : owner_(owner), metrics_(owner->metrics_) {
        if (metrics_ == nullptr) {
          return;
        }
        const std::uint64_t depth =
            owner_->inflight_commands_.fetch_add(
                1, std::memory_order_relaxed) + 1;
        metrics_->SetQueueDepth(
            telemetry::MetricsModule::kRaftProxy, depth);
        active_.store(true, std::memory_order_relaxed);
      }

      ~CommandScopeGuard() {
        // 协程中途销毁时只回收计数，不伪造命令结果。
        if (active_.exchange(false, std::memory_order_relaxed)) {
          Release();
        }
      }

      CommandScopeGuard(const CommandScopeGuard&) = delete;
      CommandScopeGuard& operator=(const CommandScopeGuard&) = delete;
      CommandScopeGuard(CommandScopeGuard&&) = delete;
      CommandScopeGuard& operator=(CommandScopeGuard&&) = delete;

      void Finish(bool succeeded) {
        if (!active_.exchange(false, std::memory_order_relaxed)) {
          return;
        }
        if (succeeded) {
          metrics_->RecordEvent(telemetry::MetricsModule::kRaftProxy);
        } else {
          metrics_->RecordBackpressure(
              telemetry::MetricsModule::kRaftProxy);
        }
        Release();
      }

     private:
      void Release() {
        const std::uint64_t depth =
            owner_->inflight_commands_.fetch_sub(
                1, std::memory_order_relaxed) - 1;
        metrics_->SetQueueDepth(
            telemetry::MetricsModule::kRaftProxy, depth);
      }

      Impl* owner_;
      telemetry::MetricsRegistry* metrics_;
      std::atomic_bool active_{false};
    };
#endif

#if RAFTPROXY_USE_TE_CORO
    static Task<void> Drain(std::shared_ptr<ConnectionState> self) {
      struct DrainGuard {
        ConnectionState* state;
        bool active = true;
        ~DrainGuard() {
          if (!active) {
            return;
          }
          state->draining_ = false;
          if (state->closing_ || !state->connection_->Connected()) {
            state->RemoveSession();
          }
        }
      } guard{self.get()};

      while (!self->closing_ && self->connection_->Connected() &&
             !self->commands_.empty()) {
        RespValue command = std::move(self->commands_.front());
        self->commands_.pop_front();
        self->RecordCommandProcessed();

        RespValue response;
#if RAFTPROXY_ENABLE_TELEMETRY
        CommandScopeGuard command_scope(self->owner_);
#endif
        if (self->rate_limiter_ != nullptr && !self->rate_limiter_->Allow()) {
          response = MakeError("ERR rate limit exceeded");
#if RAFTPROXY_ENABLE_TELEMETRY
          command_scope.Finish(false);
#endif
        } else {
          std::optional<RespValue> slowlog_response;
          // 未认证或处于 MULTI 事务态时必须交给 handler，保证鉴权与事务语义。
          if (self->handler_->is_authenticated() &&
              !self->handler_->is_transaction_active()) {
            try {
              slowlog_response =
                  self->owner_->slow_log_.TryHandleSlowLogCommand(command);
            } catch (...) {
              slowlog_response = MakeError(
                  "ERR slowlog execution failed");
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
              response = MakeError(
                  "ERR session execution failed");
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
#if RAFTPROXY_ENABLE_TELEMETRY
          command_scope.Finish(
              response.type != RespType::kError);
#endif
        }
        self->Send(response);
      }

      guard.active = false;
      self->draining_ = false;
      if (self->closing_ || !self->connection_->Connected()) {
        self->RemoveSession();
      } else if (!self->commands_.empty()) {
        self->StartDrain();
      }
      co_return;
    }
#else
    Task<void> Drain() {
      while (!closing_ && connection_->Connected() &&
             !commands_.empty()) {
        RespValue command = std::move(commands_.front());
        commands_.pop_front();
        RecordCommandProcessed();

        RespValue response;
#if RAFTPROXY_ENABLE_TELEMETRY
        CommandScopeGuard command_scope(owner_);
#endif
        if (rate_limiter_ != nullptr && !rate_limiter_->Allow()) {
          response = MakeError("ERR rate limit exceeded");
#if RAFTPROXY_ENABLE_TELEMETRY
          command_scope.Finish(false);
#endif
        } else {
          std::optional<RespValue> slowlog_response;
          // 未认证或处于 MULTI 事务态时必须交给 handler，保证鉴权与事务语义。
          if (handler_->is_authenticated() &&
              !handler_->is_transaction_active()) {
            try {
              slowlog_response =
                  owner_->slow_log_.TryHandleSlowLogCommand(command);
            } catch (...) {
              slowlog_response = MakeError(
                  "ERR slowlog execution failed");
            }
          }
          if (slowlog_response.has_value()) {
            // SLOWLOG 诊断命令直接回包，不计入慢查询。
            response = std::move(*slowlog_response);
          } else {
            const auto start = std::chrono::steady_clock::now();
            try {
              response = co_await handler_->Execute(command);
            } catch (const std::exception& error) {
              response = MakeError(
                  std::string("ERR session execution failed: ") +
                  error.what());
            } catch (...) {
              response = MakeError(
                  "ERR session execution failed");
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
#if RAFTPROXY_ENABLE_TELEMETRY
          command_scope.Finish(
              response.type != RespType::kError);
#endif
        }
        Send(response);
      }
      co_await FinishDrainAwaiter(
          loop_, shared_from_this());
    }

    void FinishDrain() {
      drain_task_.reset();
      if (closing_ || !connection_->Connected()) {
        RemoveSession();
        return;
      }
      StartDrain();
    }
#endif

    void RecordCommandProcessed() {
      // 统计出队待处理命令数，包含被限流与执行失败的命令。
      commands_processed_.fetch_add(1, std::memory_order_relaxed);
      owner_->total_commands_processed_.fetch_add(
          1, std::memory_order_relaxed);
    }

    void RemoveSession() {
      if (remove_callback_) {
        auto callback = std::move(remove_callback_);
        callback();
      }
    }

    void Send(const RespValue& response) {
      raftkv::Buffer output;
      Encode(response, &output);
      connection_->Send(
          raftkv::Slice(output.Peek(), output.ReadableBytes()));
    }

    raftkv::EventLoop* loop_;
    raftkv::TcpConnectionPtr connection_;
    std::unique_ptr<SessionHandler> handler_;
    TokenBucketRateLimiter* rate_limiter_;
    Impl* owner_;
    std::uint64_t id_ = 0;
    std::string name_;
    std::atomic<std::uint64_t> commands_processed_{0};
    std::function<void()> remove_callback_;
    std::atomic<std::int64_t> last_active_steady_ms_{0};
    std::deque<RespValue> commands_;
#if RAFTPROXY_USE_TE_CORO
    bool draining_ = false;
#else
    std::optional<Task<void>> drain_task_;
#endif
    bool closing_ = false;
  };

  using SessionMap = std::unordered_map<
      std::string, std::shared_ptr<ConnectionState>>;

  std::shared_ptr<ConnectionState> FindSession(
      const raftkv::TcpConnectionPtr& connection) {
    std::lock_guard<std::mutex> lock(sessions_mutex_);
    const auto iterator = sessions_.find(connection->Name());
    return iterator == sessions_.end() ? nullptr : iterator->second;
  }

  void HandleConnection(
      const raftkv::TcpConnectionPtr& connection) {
    if (!connection->Connected()) {
      std::shared_ptr<ConnectionState> session =
          FindSession(connection);
      if (session != nullptr) {
        session->OnConnectionClosed();
      }
      return;
    }

    {
      // 超过最大连接数时拒绝新连接，不创建会话也不投递后端。
      bool rejected = false;
      {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        if (options_.max_connections > 0 &&
            sessions_.size() >= options_.max_connections) {
          rejected_connections_.fetch_add(1, std::memory_order_relaxed);
          rejected = true;
        }
      }
      if (rejected) {
        connection->ForceClose();
        return;
      }
    }

    std::unique_ptr<SessionHandler> handler;
    try {
      handler = session_factory_();
    } catch (...) {
      connection->ForceClose();
      return;
    }
    if (handler == nullptr) {
      connection->ForceClose();
      return;
    }

    const std::string connection_name = connection->Name();
    const std::uint64_t session_id =
        next_session_id_.fetch_add(1, std::memory_order_relaxed);
    auto session = std::make_shared<ConnectionState>(
        loop_, connection, std::move(handler), rate_limiter_, this,
        session_id, connection_name,
        [this, connection_name] {
          std::lock_guard<std::mutex> lock(sessions_mutex_);
          sessions_.erase(connection_name);
        });
    std::lock_guard<std::mutex> lock(sessions_mutex_);
    sessions_.insert_or_assign(connection->Name(), std::move(session));
  }

  void HandleMessage(
      const raftkv::TcpConnectionPtr& connection,
      raftkv::Buffer* input) {
    std::shared_ptr<ConnectionState> session = FindSession(connection);
    if (session == nullptr) {
      connection->ForceClose();
      return;
    }
    session->OnMessage(input);
  }

  // 扫描并踢出空闲超时的会话；快照与关闭分离，避免持锁调用 ForceClose。
  void CheckIdleSessions() {
    if (stopped_.load() || options_.idle_timeout_ms == 0) {
      return;
    }
    const std::int64_t now_ms = SteadyNowMs();
    std::vector<std::shared_ptr<ConnectionState>> expired;
    {
      std::lock_guard<std::mutex> lock(sessions_mutex_);
      for (const auto& entry : sessions_) {
        const std::shared_ptr<ConnectionState>& session = entry.second;
        const std::int64_t last_active_ms =
            session->last_active_steady_ms();
        // 无符号差值比较，避免超大 idle_timeout_ms 转 int64_t 溢出为负。
        if (now_ms > last_active_ms &&
            static_cast<std::uint64_t>(now_ms - last_active_ms) >=
                options_.idle_timeout_ms) {
          expired.push_back(session);
        }
      }
    }
    for (const std::shared_ptr<ConnectionState>& session : expired) {
      session->ForceCloseForIdle();
    }
  }

#if RAFTPROXY_USE_TE_CORO
  Task<void> JoinAndQuit() {
    try {
      co_await drain_scope_.Join();
    } catch (...) {
      // Drain catches execution exceptions; swallow unexpected scope errors
      // so graceful shutdown always terminates the EventLoop.
    }
    loop_->Quit();
  }
#endif

  void StopInLoop() {
    if (stopped_.exchange(true)) {
      return;
    }
    if (idle_timer_id_ != 0) {
      // 先取消空闲扫描定时器，防止停服后回调捕获已析构对象。
      loop_->CancelTimer(idle_timer_id_);
      idle_timer_id_ = 0;
    }
    tcp_server_.Stop();
#if RAFTPROXY_USE_TE_CORO
    SessionMap pending_sessions;
    {
      std::lock_guard<std::mutex> lock(sessions_mutex_);
      pending_sessions.swap(sessions_);
    }
    for (auto& [name, session] : pending_sessions) {
      static_cast<void>(name);
      session->MarkClosing();
    }
    pending_sessions.clear();
#else
    {
      std::lock_guard<std::mutex> lock(sessions_mutex_);
      sessions_.clear();
    }
#endif
    {
      std::unique_lock<std::mutex> lock(stop_mutex_);
      stop_cv_.wait(lock, [this] { return stop_scheduled_; });
    }
    started_.store(false);
#if RAFTPROXY_USE_TE_CORO
    if (drain_scope_.ActiveCount() > 0) {
      // Spawn JoinAndQuit in a separate scope so it does not wait on itself.
      shutdown_scope_.Spawn(JoinAndQuit());
      return;
    }
#endif
    loop_->Quit();
  }

  void ShutdownWorker() {
    if (shutdown_thread_.joinable()) {
      shutdown_thread_.request_stop();
      shutdown_thread_.join();
    }
  }

  raftkv::EventLoop* loop_;
  ProxyServerOptions options_;
  SessionFactory session_factory_;
  TokenBucketRateLimiter* rate_limiter_;
  raftkv::TcpServer tcp_server_;
  SlowLog slow_log_;
#if RAFTPROXY_ENABLE_TELEMETRY
  // 连接状态先析构，让仍在协程中的守卫可以释放计数。
  telemetry::MetricsRegistry* metrics_ = nullptr;
  std::atomic<std::uint64_t> inflight_commands_{0};
#endif
  mutable std::mutex sessions_mutex_;
  SessionMap sessions_;
  std::atomic<std::uint64_t> next_session_id_{1};
  std::atomic<std::uint64_t> total_commands_processed_{0};
  std::atomic<std::uint64_t> rejected_connections_{0};
  raftkv::TimerId idle_timer_id_ = 0;
#if RAFTPROXY_USE_TE_CORO
  te::coro::AsyncScope drain_scope_;
  te::coro::AsyncScope shutdown_scope_;
#endif
  std::atomic<bool> started_{false};
  std::atomic<bool> stopped_{false};
  std::mutex stop_mutex_;
  std::condition_variable_any stop_cv_;
  bool stop_scheduled_ = false;
  std::jthread shutdown_thread_;
};

ProxyServer::ProxyServer(
    raftkv::EventLoop* loop,
    ProxyServerOptions options,
    SessionFactory session_factory,
    TokenBucketRateLimiter* rate_limiter)
    : impl_(std::make_unique<Impl>(
          loop, std::move(options), std::move(session_factory),
          rate_limiter)) {}

ProxyServer::~ProxyServer() = default;

#if RAFTPROXY_ENABLE_TELEMETRY
void ProxyServer::SetMetricsRegistry(
    telemetry::MetricsRegistry* metrics,
    TxnCoordinator* coordinator,
    KvBackendClient* backend) {
  impl_->SetMetricsRegistry(metrics, coordinator, backend);
}
#endif

raftkv::Status ProxyServer::Start() {
  return impl_->Start();
}

void ProxyServer::RequestStop() {
  impl_->RequestStop();
}

uint16_t ProxyServer::Port() const {
  return impl_->Port();
}

std::vector<ClientSessionSummary> ProxyServer::GetClientSummaries()
    const {
  return impl_->GetClientSummaries();
}

std::string ProxyServer::FormatClientList() const {
  return impl_->FormatClientList();
}

std::string ProxyServer::FormatInfo() const {
  return impl_->FormatInfo();
}

std::vector<SlowLogEntry> ProxyServer::GetSlowLogEntries(
    std::size_t limit) const {
  return impl_->GetSlowLogEntries(limit);
}

std::size_t ProxyServer::RejectedConnectionCount() const {
  return impl_->RejectedConnectionCount();
}

}  // namespace raftproxy
