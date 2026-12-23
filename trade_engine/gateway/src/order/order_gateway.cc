#include "gateway/order/order_gateway.h"

#include <array>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <netinet/tcp.h>
#include <optional>
#include <stdexcept>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace gateway::order {
namespace {

constexpr int kMaxEpollEvents = 64;
constexpr int kHeartbeatWaitMs = 50;
constexpr std::size_t kReadChunkBytes = 16 * 1024;

std::uint64_t SteadyNowNs() noexcept {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

void SetError(std::string* error, const char* operation) {
  if (error != nullptr) {
    *error = std::string(operation) + ": " + std::strerror(errno);
  }
}

bool IsCloseFatalWriteError(int error) noexcept {
  return error != EAGAIN && error != EWOULDBLOCK &&
         error != EINTR;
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

  ~Impl() { CloseResources(); }

  bool Start(std::string* error) {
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

    epoll_fd_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd_ < 0) {
      SetError(error, "epoll_create1");
      return false;
    }

    wake_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wake_fd_ < 0) {
      SetError(error, "eventfd");
      CloseResources();
      return false;
    }
    if (!RegisterFd(wake_fd_, EPOLLIN, error)) {
      CloseResources();
      return false;
    }

    listen_fd_ =
        ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listen_fd_ < 0) {
      SetError(error, "socket");
      CloseResources();
      return false;
    }

    const int reuse = 1;
    if (::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &reuse,
                     sizeof(reuse)) < 0) {
      SetError(error, "setsockopt");
      CloseResources();
      return false;
    }

    sockaddr_in endpoint{};
    endpoint.sin_family = AF_INET;
    endpoint.sin_port = htons(config_.port);
    endpoint.sin_addr = address;
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&endpoint),
               sizeof(endpoint)) < 0) {
      SetError(error, "bind");
      CloseResources();
      return false;
    }
    if (::listen(listen_fd_, SOMAXCONN) < 0) {
      SetError(error, "listen");
      CloseResources();
      return false;
    }
    if (!RegisterFd(listen_fd_, EPOLLIN, error)) {
      CloseResources();
      return false;
    }

    socklen_t endpoint_size = sizeof(endpoint);
    if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&endpoint),
                      &endpoint_size) < 0) {
      SetError(error, "getsockname");
      CloseResources();
      return false;
    }
    local_port_ = ntohs(endpoint.sin_port);
    started_.store(true, std::memory_order_release);
    stopping_.store(false, std::memory_order_release);
    return true;
  }

  void Stop() noexcept {
    stopping_.store(true, std::memory_order_release);
    Wake();
  }

  void Run() noexcept {
    if (!started_.load(std::memory_order_acquire)) {
      return;
    }

    std::array<epoll_event, kMaxEpollEvents> events{};
    while (!stopping_.load(std::memory_order_acquire)) {
      const int ready = ::epoll_wait(
          epoll_fd_, events.data(), kMaxEpollEvents,
          kHeartbeatWaitMs);
      if (ready < 0) {
        if (errno == EINTR) {
          continue;
        }
        break;
      }

      for (int index = 0; index < ready; ++index) {
        const int fd = events[static_cast<std::size_t>(index)].data.fd;
        const std::uint32_t flags =
            events[static_cast<std::size_t>(index)].events;
        if (fd == wake_fd_) {
          DrainWake();
          ProcessPendingReports();
          continue;
        }
        if (fd == listen_fd_) {
          AcceptConnections();
          continue;
        }
        HandleConnectionEvent(fd, flags);
      }

      ProcessPendingReports();
      CheckHeartbeatTimeouts();
    }
  }

  bool PublishReport(SessionId session_id, wire::OrderMessage message) {
    if (!std::holds_alternative<wire::ExecReportMessage>(message) &&
        !std::holds_alternative<wire::RejectMessage>(message)) {
      return false;
    }
    {
      std::lock_guard lock(report_mutex_);
      if (pending_reports_.size() >= config_.max_pending_reports) {
        return false;
      }
      pending_reports_.push_back(
          PendingReport{.session_id = session_id, .message = std::move(message)});
    }
    Wake();
    return true;
  }

  [[nodiscard]] std::uint16_t local_port() const noexcept {
    return local_port_;
  }

 private:
  struct PendingReport {
    SessionId session_id;
    wire::OrderMessage message;
  };

  struct Connection {
    int fd{-1};
    SessionFSM* session{nullptr};
    std::vector<std::byte> input;
    std::vector<std::byte> output;
    std::size_t output_offset{0};
  };

  bool RegisterFd(int fd, std::uint32_t events, std::string* error) {
    epoll_event event{};
    event.events = events;
    event.data.fd = fd;
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &event) < 0) {
      SetError(error, "epoll_ctl");
      return false;
    }
    return true;
  }

  void Wake() noexcept {
    if (wake_fd_ < 0) {
      return;
    }
    const std::uint64_t one = 1;
    const ssize_t ignored =
        ::write(wake_fd_, &one, sizeof(one));
    static_cast<void>(ignored);
  }

  void DrainWake() noexcept {
    std::uint64_t value = 0;
    while (::read(wake_fd_, &value, sizeof(value)) > 0) {
    }
  }

  void AcceptConnections() noexcept {
    while (true) {
      const int fd = ::accept4(listen_fd_, nullptr, nullptr,
                               SOCK_NONBLOCK | SOCK_CLOEXEC);
      if (fd < 0) {
        if (errno == EINTR) {
          continue;
        }
        return;
      }
      if (connections_.size() >= config_.max_connections) {
        ::close(fd);
        continue;
      }

      const int enabled = 1;
      static_cast<void>(::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY,
                                     &enabled, sizeof(enabled)));
      epoll_event event{};
      event.events = EPOLLIN;
      event.data.fd = fd;
      if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &event) < 0) {
        ::close(fd);
        continue;
      }
      Connection connection;
      connection.fd = fd;
      connections_.emplace(fd, std::move(connection));
    }
  }

  void HandleConnectionEvent(int fd, std::uint32_t events) noexcept {
    if (events & (EPOLLERR | EPOLLHUP)) {
      CloseConnection(fd);
      return;
    }
    if ((events & EPOLLIN) != 0 && !HandleRead(fd)) {
      return;
    }
    if ((events & EPOLLOUT) != 0) {
      FlushOutput(fd);
    }
  }

  bool HandleRead(int fd) noexcept {
    auto iterator = connections_.find(fd);
    if (iterator == connections_.end()) {
      return false;
    }

    std::array<std::byte, kReadChunkBytes> chunk{};
    while (true) {
      const ssize_t received =
          ::recv(fd, chunk.data(), chunk.size(), 0);
      if (received > 0) {
        Connection& connection = iterator->second;
        const std::size_t received_size =
            static_cast<std::size_t>(received);
        if (received_size >
            config_.max_input_buffer_bytes - connection.input.size()) {
          CloseConnection(fd);
          return false;
        }
        // 解码器不持有半包；完整帧在此处消费，剩余字节继续等待后续 recv。
        connection.input.insert(
            connection.input.end(), chunk.begin(),
            chunk.begin() + static_cast<std::ptrdiff_t>(received_size));
        if (!ProcessFrames(fd)) {
          return false;
        }
        continue;
      }
      if (received == 0) {
        CloseConnection(fd);
        return false;
      }
      if (errno == EINTR) {
        continue;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        return true;
      }
      CloseConnection(fd);
      return false;
    }
  }

  bool ProcessFrames(int fd) noexcept {
    while (true) {
      auto iterator = connections_.find(fd);
      if (iterator == connections_.end()) {
        return false;
      }
      Connection& connection = iterator->second;
      if (connection.input.empty()) {
        return true;
      }

      wire::OrderFrameDecodeResult decoded =
          wire::DecodeNextOrderFrame(connection.input);
      if (decoded.status == wire::CodecStatus::kNeedMoreData) {
        return true;
      }
      if (!decoded.ok()) {
        CloseConnection(fd);
        return false;
      }

      // 已消费帧先清零，避免输入缓冲区的剩余容量保留登录凭证。
      ::explicit_bzero(connection.input.data(), decoded.consumed);
      connection.input.erase(
          connection.input.begin(),
          connection.input.begin() +
              static_cast<std::ptrdiff_t>(decoded.consumed));
      const bool dispatched = DispatchFrame(fd, decoded.frame);
      ClearLogonCredentials(decoded.frame);
      if (!dispatched) {
        return false;
      }
    }
  }

  bool DispatchFrame(int fd, const wire::DecodedOrderFrame& frame) noexcept {
    auto connection_iterator = connections_.find(fd);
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
          CloseConnection(fd);
          return false;
        }
      } else {
        if (sessions_.size() >= config_.max_sessions) {
          CloseConnection(fd);
          return false;
        }
        try {
          new_session = std::make_unique<SessionFSM>(
              logon->session_id, authenticator_, config_.session);
        } catch (const std::exception&) {
          CloseConnection(fd);
          return false;
        }
        session = new_session.get();
        creating_session = true;
      }
    } else if (session == nullptr) {
      CloseConnection(fd);
      return false;
    }

    SessionResult result = session->OnClientFrame(frame, now_ns);
    const bool bind_session =
        std::holds_alternative<wire::LogonMessage>(frame.message) &&
        result.ok() && session->authenticated();
    if (creating_session && !bind_session) {
      CloseConnection(fd);
      return false;
    }

    // 重连登录会接管旧连接，但复用同一逻辑会话的序号和回报缓存。
    if (bind_session) {
      const SessionId session_id = session->session_id();
      const auto bound = session_fds_.find(session_id);
      if (bound != session_fds_.end() && bound->second != fd) {
        CloseConnection(bound->second);
      }
      session_fds_[session_id] = fd;
      connection.session = session;
      if (creating_session) {
        sessions_.emplace(session_id, std::move(new_session));
      }
    }

    if (!AppendOutputs(fd, result.outputs)) {
      return false;
    }
    if (ShouldClose(result.status)) {
      CloseConnection(fd);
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
        if (!AppendOutputs(fd, rejected.outputs) ||
            rejected.status ==
                SessionStatus::kOutputSequenceExhausted) {
          CloseConnection(fd);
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

  bool AppendOutputs(int fd,
                     const std::vector<SessionOutput>& outputs) noexcept {
    for (const SessionOutput& output : outputs) {
      const wire::EncodeResult encoded =
          wire::EncodeOrderMessage(output.message, output.sequence);
      if (!encoded.ok()) {
        CloseConnection(fd);
        return false;
      }
      auto iterator = connections_.find(fd);
      if (iterator == connections_.end()) {
        return false;
      }
      Connection& connection = iterator->second;
      if (encoded.frame.size >
          config_.max_output_buffer_bytes - PendingOutputBytes(connection)) {
        CloseConnection(fd);
        return false;
      }
      connection.output.insert(
          connection.output.end(),
          encoded.frame.bytes.begin(),
          encoded.frame.bytes.begin() +
              static_cast<std::ptrdiff_t>(encoded.frame.size));
    }
    auto iterator = connections_.find(fd);
    if (iterator != connections_.end()) {
      FlushOutput(fd);
    }
    return true;
  }

  [[nodiscard]] static std::size_t PendingOutputBytes(
      const Connection& connection) noexcept {
    return connection.output.size() - connection.output_offset;
  }

  void FlushOutput(int fd) noexcept {
    auto iterator = connections_.find(fd);
    if (iterator == connections_.end()) {
      return;
    }
    Connection& connection = iterator->second;

    // 非阻塞发送只推进已写字节；遇到 EAGAIN 时保留数据并等待 EPOLLOUT。
    while (connection.output_offset < connection.output.size()) {
      const ssize_t sent = ::send(
          fd, connection.output.data() + connection.output_offset,
          connection.output.size() - connection.output_offset,
          MSG_NOSIGNAL);
      if (sent > 0) {
        connection.output_offset += static_cast<std::size_t>(sent);
        continue;
      }
      if (sent < 0 && errno == EINTR) {
        continue;
      }
      if (sent < 0 &&
          (errno == EAGAIN || errno == EWOULDBLOCK)) {
        break;
      }
      if (sent < 0 && IsCloseFatalWriteError(errno)) {
        CloseConnection(fd);
        return;
      }
      break;
    }

    if (connection.output_offset == connection.output.size()) {
      connection.output.clear();
      connection.output_offset = 0;
    } else if (connection.output_offset >=
               connection.output.size() / 2) {
      connection.output.erase(
          connection.output.begin(),
          connection.output.begin() +
              static_cast<std::ptrdiff_t>(connection.output_offset));
      connection.output_offset = 0;
    }

    epoll_event event{};
    event.events =
        EPOLLIN |
        (PendingOutputBytes(connection) == 0 ? 0U : EPOLLOUT);
    event.data.fd = fd;
    static_cast<void>(
        ::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &event));
  }

  void CloseConnection(int fd) noexcept {
    auto iterator = connections_.find(fd);
    if (iterator == connections_.end()) {
      return;
    }
    if (iterator->second.session != nullptr) {
      const SessionId session_id =
          iterator->second.session->session_id();
      const auto bound = session_fds_.find(session_id);
      if (bound != session_fds_.end() && bound->second == fd) {
        session_fds_.erase(bound);
      }
    }
    static_cast<void>(
        ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr));
    ::close(fd);
    connections_.erase(iterator);
  }

  void ProcessPendingReports() noexcept {
    std::deque<PendingReport> reports;
    {
      std::lock_guard lock(report_mutex_);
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
      const auto bound = session_fds_.find(pending.session_id);
      if (bound != session_fds_.end()) {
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
        const int fd = iterator->first;
        ++iterator;
        CloseConnection(fd);
      } else {
        ++iterator;
      }
    }
  }

  void CloseResources() noexcept {
    for (const auto& [fd, connection] : connections_) {
      static_cast<void>(connection);
      ::close(fd);
    }
    connections_.clear();
    session_fds_.clear();
    sessions_.clear();
    if (listen_fd_ >= 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
    }
    if (wake_fd_ >= 0) {
      ::close(wake_fd_);
      wake_fd_ = -1;
    }
    if (epoll_fd_ >= 0) {
      ::close(epoll_fd_);
      epoll_fd_ = -1;
    }
    started_.store(false, std::memory_order_release);
  }

  OrderEntryGatewayConfig config_;
  SessionAuthenticator authenticator_;
  OrderCommandSubmitter submitter_;
  int epoll_fd_{-1};
  int wake_fd_{-1};
  int listen_fd_{-1};
  std::uint16_t local_port_{0};
  std::unordered_map<int, Connection> connections_;
  std::unordered_map<SessionId, std::unique_ptr<SessionFSM>> sessions_;
  std::unordered_map<SessionId, int> session_fds_;
  std::mutex report_mutex_;
  std::deque<PendingReport> pending_reports_;
  std::atomic<bool> started_{false};
  std::atomic<bool> stopping_{false};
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
