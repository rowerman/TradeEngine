#include "gateway/order/order_gateway.h"

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "te/net/buffer.h"
#include "te/net/event_loop.h"
#include "te/net/inet_address.h"
#include "te/net/tcp_connection.h"
#include "te/net/tcp_server.h"

namespace gateway::order {
namespace {

constexpr double kHeartbeatCheckIntervalSeconds = 0.05;

std::uint64_t SteadyNowNs() noexcept {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

std::string FormatErrnoError(const char* operation, int err) {
  return std::string(operation) + ": " +
         std::system_category().message(err);
}

void ClearLogonCredentials(wire::DecodedOrderFrame& frame) noexcept {
  auto* const logon =
      std::get_if<wire::LogonMessage>(&frame.message);
  if (logon == nullptr) {
    return;
  }
  ::explicit_bzero(logon->username.data(), logon->username.size());
  ::explicit_bzero(logon->password.data(), logon->password.size());
}

void ClearReadableBytes(te::net::Buffer* buffer) noexcept {
  if (buffer == nullptr || buffer->ReadableBytes() == 0) {
    return;
  }
  ::explicit_bzero(const_cast<char*>(buffer->Peek()),
                   buffer->ReadableBytes());
  buffer->RetrieveAll();
}

}  // namespace

class OrderEntryGateway::Impl final {
 public:
  Impl(OrderEntryGatewayConfig config, SessionAuthenticator authenticator,
       OrderCommandSubmitter submitter)
      : config_(std::move(config)),
        authenticator_(std::move(authenticator)),
        submitter_(std::move(submitter)) {
    if (config_.max_connections == 0 || config_.max_sessions == 0 ||
        config_.max_input_buffer_bytes == 0 ||
        config_.max_output_buffer_bytes == 0 ||
        config_.max_pending_reports == 0) {
      throw std::invalid_argument("报盘网关配置项必须大于 0");
    }
  }

  ~Impl() {
    Stop();
    JoinIoThread();
  }

  bool Start(std::string* error) {
    std::lock_guard lifecycle_lock(lifecycle_mutex_);
    if (started_.load(std::memory_order_acquire)) {
      if (error != nullptr) {
        *error = "报盘网关已经启动";
      }
      return false;
    }

    in_addr address{};
    if (::inet_pton(AF_INET, config_.bind_address.c_str(), &address) != 1) {
      if (error != nullptr) {
        *error = "报盘网关监听地址必须是 IPv4 地址";
      }
      return false;
    }

    {
      std::lock_guard start_lock(start_mutex_);
      start_finished_ = false;
      start_ok_ = false;
      start_error_.clear();
    }
    {
      std::lock_guard done_lock(done_mutex_);
      done_ = false;
    }
    stopping_.store(false, std::memory_order_release);

    try {
      io_thread_ = std::thread([this]() { RunIoThread(); });
    } catch (const std::exception& ex) {
      if (error != nullptr) {
        *error = std::string("io_thread: ") + ex.what();
      }
      return false;
    }

    std::unique_lock start_lock(start_mutex_);
    start_cv_.wait(start_lock, [this]() { return start_finished_; });
    const bool ok = start_ok_;
    std::string start_error = std::move(start_error_);
    start_lock.unlock();

    if (!ok) {
      JoinIoThread();
      if (error != nullptr) {
        *error = std::move(start_error);
      }
      return false;
    }

    started_.store(true, std::memory_order_release);
    return true;
  }

  void Stop() noexcept {
    stopping_.store(true, std::memory_order_release);
    std::lock_guard lock(state_mutex_);
    accepting_reports_ = false;
    if (loop_ != nullptr) {
      loop_->Quit();
    }
  }

  void Run() noexcept {
    if (!started_.load(std::memory_order_acquire)) {
      return;
    }
    {
      std::unique_lock lock(done_mutex_);
      done_cv_.wait(lock, [this]() { return done_; });
    }
    JoinIoThread();
  }

  bool PublishReport(SessionId session_id, wire::OrderMessage message) {
    if (!std::holds_alternative<wire::ExecReportMessage>(message) &&
        !std::holds_alternative<wire::RejectMessage>(message)) {
      return false;
    }
    {
      std::lock_guard lock(state_mutex_);
      if (pending_reports_.size() >= config_.max_pending_reports) {
        return false;
      }
      pending_reports_.push_back(
          PendingReport{.session_id = session_id,
                        .message = std::move(message)});
      if (accepting_reports_ && loop_ != nullptr &&
          !report_drain_scheduled_) {
        loop_->QueueInLoop([this]() { ProcessPendingReports(); });
        report_drain_scheduled_ = true;
      }
    }
    return true;
  }

  [[nodiscard]] std::uint16_t local_port() const noexcept {
    return local_port_.load(std::memory_order_acquire);
  }

 private:
  struct PendingReport {
    SessionId session_id;
    wire::OrderMessage message;
  };

  struct Connection {
    te::net::TcpConnectionPtr conn;
    SessionFSM* session{nullptr};
  };

  void SignalStartFailure(std::string message) noexcept {
    {
      std::lock_guard lock(start_mutex_);
      start_ok_ = false;
      start_error_ = std::move(message);
      start_finished_ = true;
    }
    start_cv_.notify_all();
    {
      std::lock_guard lock(done_mutex_);
      done_ = true;
    }
    done_cv_.notify_all();
  }

  void RunIoThread() noexcept {
    std::unique_ptr<te::net::EventLoop> loop;
    std::unique_ptr<te::net::TcpServer> server;
    te::net::TimerId heartbeat_timer{};
    bool timer_started = false;

    try {
      loop = std::make_unique<te::net::EventLoop>();
      const te::net::InetAddress listen_addr(
          config_.bind_address, config_.port, false);
      server = std::make_unique<te::net::TcpServer>(
          loop.get(), listen_addr, "order_entry_gateway");
      server->SetThreadNum(0);
      server->SetConnectionCallback(
          [this](const te::net::TcpConnectionPtr& conn) {
            OnConnection(conn);
          });
      server->SetMessageCallback(
          [this](const te::net::TcpConnectionPtr& conn,
                 te::net::Buffer* buffer, te::net::Timestamp) {
            OnMessage(conn, buffer);
          });

      int saved_errno = 0;
      if (!server->Start(&saved_errno)) {
        server.reset();
        loop.reset();
        SignalStartFailure(FormatErrnoError("bind/listen", saved_errno));
        return;
      }

      local_port_.store(server->LocalAddress().Port(),
                        std::memory_order_release);
      heartbeat_timer = loop->RunEvery(
          kHeartbeatCheckIntervalSeconds,
          [this]() { CheckHeartbeatTimeouts(); });
      timer_started = true;

      {
        std::lock_guard lock(state_mutex_);
        loop_ = loop.get();
        accepting_reports_ = !stopping_.load(std::memory_order_acquire);
        if (accepting_reports_ && !pending_reports_.empty() &&
            !report_drain_scheduled_) {
          loop_->QueueInLoop([this]() { ProcessPendingReports(); });
          report_drain_scheduled_ = true;
        }
        if (stopping_.load(std::memory_order_acquire)) {
          loop_->Quit();
        }
      }

      {
        std::lock_guard lock(start_mutex_);
        start_ok_ = true;
        start_finished_ = true;
      }
      start_cv_.notify_all();

      loop->Loop();
    } catch (const std::exception& ex) {
      {
        std::lock_guard lock(state_mutex_);
        accepting_reports_ = false;
        report_drain_scheduled_ = false;
        loop_ = nullptr;
      }
      if (timer_started && loop) {
        loop->Cancel(heartbeat_timer);
      }
      // TcpServer 必须在所属 EventLoop 线程销毁。
      server.reset();
      connections_.clear();
      session_conns_.clear();
      sessions_.clear();
      loop.reset();

      bool notify_start = false;
      {
        std::lock_guard lock(start_mutex_);
        notify_start = !start_finished_;
      }
      if (notify_start) {
        SignalStartFailure(std::string("te_net_init: ") + ex.what());
        return;
      }
      {
        std::lock_guard lock(done_mutex_);
        done_ = true;
      }
      done_cv_.notify_all();
      return;
    }

    // 在销毁 loop 和 server 之前摘除跨线程可见指针，避免 PublishReport/Stop UAF。
    {
      std::lock_guard lock(state_mutex_);
      accepting_reports_ = false;
      report_drain_scheduled_ = false;
      loop_ = nullptr;
    }

    if (timer_started) {
      loop->Cancel(heartbeat_timer);
    }

    // 满足 te::net::TcpServer::~TcpServer() 的所属 loop 线程断言。
    server.reset();
    connections_.clear();
    session_conns_.clear();
    sessions_.clear();
    loop.reset();

    {
      std::lock_guard lock(done_mutex_);
      done_ = true;
    }
    done_cv_.notify_all();
  }

  void JoinIoThread() noexcept {
    std::lock_guard lock(join_mutex_);
    if (!io_thread_.joinable()) {
      return;
    }
    if (io_thread_.get_id() == std::this_thread::get_id()) {
      return;
    }
    io_thread_.join();
  }

  void OnConnection(const te::net::TcpConnectionPtr& conn) noexcept {
    if (conn->Connected()) {
      if (connections_.size() >= config_.max_connections) {
        conn->ForceClose();
        return;
      }
      conn->SetTcpNoDelay(true);
      connections_.emplace(
          conn.get(), Connection{.conn = conn, .session = nullptr});
      return;
    }
    DetachConnection(conn.get());
  }

  void OnMessage(const te::net::TcpConnectionPtr& conn,
                 te::net::Buffer* buffer) noexcept {
    te::net::TcpConnection* const raw_conn = conn.get();
    if (connections_.find(raw_conn) == connections_.end()) {
      return;
    }

    while (buffer->ReadableBytes() > 0) {
      if (connections_.find(raw_conn) == connections_.end()) {
        return;
      }

      const std::span<const std::byte> readable(
          reinterpret_cast<const std::byte*>(buffer->Peek()),
          buffer->ReadableBytes());
      wire::OrderFrameDecodeResult decoded =
          wire::DecodeNextOrderFrame(readable);
      if (decoded.status == wire::CodecStatus::kNeedMoreData) {
        if (buffer->ReadableBytes() > config_.max_input_buffer_bytes) {
          ClearReadableBytes(buffer);
          CloseConnection(raw_conn);
        }
        return;
      }
      if (!decoded.ok()) {
        ClearReadableBytes(buffer);
        CloseConnection(raw_conn);
        return;
      }

      // 已消费帧先清零，避免输入缓冲区剩余容量保留登录凭证。
      ::explicit_bzero(const_cast<char*>(buffer->Peek()),
                       decoded.consumed);
      buffer->Retrieve(decoded.consumed);
      const bool dispatched = DispatchFrame(raw_conn, decoded.frame);
      ClearLogonCredentials(decoded.frame);
      if (!dispatched) {
        return;
      }
    }
  }

  bool DispatchFrame(te::net::TcpConnection* raw_conn,
                     const wire::DecodedOrderFrame& frame) noexcept {
    auto connection_iterator = connections_.find(raw_conn);
    if (connection_iterator == connections_.end()) {
      return false;
    }
    Connection& connection = connection_iterator->second;
    const std::uint64_t now_ns = SteadyNowNs();

    SessionFSM* session = connection.session;
    bool creating_session = false;
    std::unique_ptr<SessionFSM> new_session;

    if (const auto* logon =
            std::get_if<wire::LogonMessage>(&frame.message)) {
      auto session_iterator = sessions_.find(logon->session_id);
      if (session_iterator != sessions_.end()) {
        session = session_iterator->second.get();
        if (connection.session != nullptr &&
            connection.session != session) {
          CloseConnection(raw_conn);
          return false;
        }
      } else {
        if (sessions_.size() >= config_.max_sessions) {
          CloseConnection(raw_conn);
          return false;
        }
        try {
          new_session = std::make_unique<SessionFSM>(
              logon->session_id, authenticator_, config_.session);
        } catch (const std::exception&) {
          CloseConnection(raw_conn);
          return false;
        }
        session = new_session.get();
        creating_session = true;
      }
    } else if (session == nullptr) {
      CloseConnection(raw_conn);
      return false;
    }

    SessionResult result = session->OnClientFrame(frame, now_ns);
    const bool bind_session =
        std::holds_alternative<wire::LogonMessage>(frame.message) &&
        result.ok() && session->authenticated();
    if (creating_session && !bind_session) {
      CloseConnection(raw_conn);
      return false;
    }

    // 重连登录会接管旧连接，但复用同一逻辑会话的序号和回报缓存。
    if (bind_session) {
      const SessionId session_id = session->session_id();
      const auto bound = session_conns_.find(session_id);
      if (bound != session_conns_.end() && bound->second != raw_conn) {
        CloseConnection(bound->second);
      }
      session_conns_[session_id] = raw_conn;
      connection.session = session;
      if (creating_session) {
        sessions_.emplace(session_id, std::move(new_session));
      }
    }

    if (!AppendOutputs(raw_conn, result.outputs)) {
      return false;
    }
    if (ShouldClose(result.status)) {
      CloseConnection(raw_conn);
      return false;
    }

    if (result.command.has_value() && session != nullptr) {
      const trading::OrderCommand& command = *result.command;
      const bool submitted =
          submitter_ ? submitter_(command) : false;
      if (!submitted) {
        // 总线不可用时立即生成可缓存、可补发的系统拒单。
        const wire::RejectMessage reject{
            .request_id = command.req_id,
            .order_id = command.order_id,
            .timestamp_ns = now_ns,
            .price = command.price,
            .qty = command.qty,
            .symbol_id = command.symbol_id,
            .side = command.side,
            .cmd_type = command.cmd_type,
            .reason = trading::RejectReason::kSystemUnavailable,
        };
        SessionResult rejected =
            session->EnqueueReport(reject);
        if (!AppendOutputs(raw_conn, rejected.outputs) ||
            rejected.status ==
                SessionStatus::kOutputSequenceExhausted) {
          CloseConnection(raw_conn);
          return false;
        }
      }
    }
    return true;
  }

  [[nodiscard]] static bool ShouldClose(SessionStatus status) noexcept {
    switch (status) {
      case SessionStatus::kAuthenticationFailed:
      case SessionStatus::kSessionMismatch:
      case SessionStatus::kNotAuthenticated:
      case SessionStatus::kSequenceGap:
      case SessionStatus::kUnsupportedMessage:
      case SessionStatus::kOutputSequenceExhausted:
        return true;
      case SessionStatus::kOk:
      case SessionStatus::kDuplicateRequest:
      case SessionStatus::kAccountMismatch:
      case SessionStatus::kInvalidRequest:
      case SessionStatus::kHeartbeatTimeout:
      case SessionStatus::kResendRangeInvalid:
      case SessionStatus::kResendUnavailable:
      case SessionStatus::kRateLimited:
        return false;
    }
    return true;
  }

  bool AppendOutputs(te::net::TcpConnection* raw_conn,
                     const std::vector<SessionOutput>& outputs) noexcept {
    for (const SessionOutput& output : outputs) {
      const wire::EncodeResult encoded =
          wire::EncodeOrderMessage(output.message, output.sequence);
      if (!encoded.ok()) {
        CloseConnection(raw_conn);
        return false;
      }
      auto iterator = connections_.find(raw_conn);
      if (iterator == connections_.end()) {
        return false;
      }
      const te::net::TcpConnectionPtr& conn = iterator->second.conn;
      const std::size_t pending = conn->OutputBuffer()->ReadableBytes();
      if (pending > config_.max_output_buffer_bytes ||
          encoded.frame.size > config_.max_output_buffer_bytes - pending) {
        CloseConnection(raw_conn);
        return false;
      }
      conn->Send(encoded.frame.bytes.data(), encoded.frame.size);
    }
    return true;
  }

  void DetachConnection(te::net::TcpConnection* raw_conn) noexcept {
    auto iterator = connections_.find(raw_conn);
    if (iterator == connections_.end()) {
      return;
    }
    if (iterator->second.session != nullptr) {
      const SessionId session_id =
          iterator->second.session->session_id();
      const auto bound = session_conns_.find(session_id);
      if (bound != session_conns_.end() && bound->second == raw_conn) {
        session_conns_.erase(bound);
      }
    }
    connections_.erase(iterator);
  }

  void CloseConnection(te::net::TcpConnection* raw_conn) noexcept {
    auto iterator = connections_.find(raw_conn);
    if (iterator == connections_.end()) {
      return;
    }
    te::net::TcpConnectionPtr conn = std::move(iterator->second.conn);
    if (iterator->second.session != nullptr) {
      const SessionId session_id =
          iterator->second.session->session_id();
      const auto bound = session_conns_.find(session_id);
      if (bound != session_conns_.end() && bound->second == raw_conn) {
        session_conns_.erase(bound);
      }
    }
    connections_.erase(iterator);
    if (conn) {
      conn->ForceClose();
    }
  }

  void ProcessPendingReports() noexcept {
    std::deque<PendingReport> reports;
    {
      std::lock_guard lock(state_mutex_);
      report_drain_scheduled_ = false;
      reports.swap(pending_reports_);
    }

    // 回报在网络线程内统一分配输出序号，断线时仅写入会话缓存。
    for (PendingReport& pending : reports) {
      auto session_iterator = sessions_.find(pending.session_id);
      if (session_iterator == sessions_.end()) {
        continue;
      }
      SessionResult result =
          session_iterator->second->EnqueueReport(
              std::move(pending.message));
      if (!result.ok()) {
        continue;
      }
      const auto bound = session_conns_.find(pending.session_id);
      if (bound != session_conns_.end()) {
        static_cast<void>(
            AppendOutputs(bound->second, result.outputs));
      }
    }
  }

  void CheckHeartbeatTimeouts() noexcept {
    const std::uint64_t now_ns = SteadyNowNs();
    for (auto iterator = connections_.begin();
         iterator != connections_.end();) {
      SessionFSM* const session = iterator->second.session;
      if (session != nullptr &&
          session->OnHeartbeatTimer(now_ns) ==
              SessionStatus::kHeartbeatTimeout) {
        te::net::TcpConnection* const raw_conn = iterator->first;
        ++iterator;
        CloseConnection(raw_conn);
      } else {
        ++iterator;
      }
    }
  }

  OrderEntryGatewayConfig config_;
  SessionAuthenticator authenticator_;
  OrderCommandSubmitter submitter_;

  std::atomic<std::uint16_t> local_port_{0};
  std::atomic<bool> started_{false};
  std::atomic<bool> stopping_{false};

  std::mutex lifecycle_mutex_;
  std::mutex join_mutex_;
  std::thread io_thread_;

  std::mutex start_mutex_;
  std::condition_variable start_cv_;
  bool start_finished_{false};
  bool start_ok_{false};
  std::string start_error_;

  std::mutex done_mutex_;
  std::condition_variable done_cv_;
  bool done_{false};

  // 统一保护 loop_ 生命周期与待处理回报队列，避免停止竞态与丢失唤醒。
  std::mutex state_mutex_;
  te::net::EventLoop* loop_{nullptr};
  bool accepting_reports_{false};
  bool report_drain_scheduled_{false};
  std::deque<PendingReport> pending_reports_;

  // 以下容器仅在 IO 线程访问。
  std::unordered_map<te::net::TcpConnection*, Connection> connections_;
  std::unordered_map<SessionId, std::unique_ptr<SessionFSM>> sessions_;
  std::unordered_map<SessionId, te::net::TcpConnection*> session_conns_;
};

OrderEntryGateway::OrderEntryGateway(
    OrderEntryGatewayConfig config,
    SessionAuthenticator authenticator,
    OrderCommandSubmitter submitter)
    : impl_(std::make_unique<Impl>(
          std::move(config), std::move(authenticator),
          std::move(submitter))) {}

OrderEntryGateway::~OrderEntryGateway() = default;

bool OrderEntryGateway::Start(std::string* error) {
  return impl_->Start(error);
}

void OrderEntryGateway::Stop() noexcept {
  impl_->Stop();
}

void OrderEntryGateway::Run() noexcept {
  impl_->Run();
}

bool OrderEntryGateway::PublishReport(SessionId session_id,
                                      wire::OrderMessage message) {
  return impl_->PublishReport(session_id, std::move(message));
}

std::uint16_t OrderEntryGateway::local_port() const noexcept {
  return impl_->local_port();
}

}  // namespace gateway::order
