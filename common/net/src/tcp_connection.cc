#include "te/net/tcp_connection.h"

#include "te/net/base/logging.h"
#include "te/net/base/weak_callback.h"
#include "te/net/channel.h"
#include "te/net/event_loop.h"
#include "te/net/socket.h"
#include "te/net/sockets_ops.h"

#include <cerrno>
#include <utility>

namespace te::net {

namespace {

constexpr size_t kDefaultHighWaterMark = 64 * 1024 * 1024;

}  // namespace

TcpConnection::TcpConnection(EventLoop* loop, const std::string& name,
                             int sockfd, const InetAddress& local_addr,
                             const InetAddress& peer_addr)
    : loop_(loop),
      name_(name),
      state_(kConnecting),
      reading_(true),
      socket_(std::make_unique<Socket>(sockfd)),
      channel_(std::make_unique<Channel>(loop, sockfd)),
      local_addr_(local_addr),
      peer_addr_(peer_addr),
      high_water_mark_(kDefaultHighWaterMark) {
  channel_->SetReadCallback(
      [this](Timestamp receive_time) { HandleRead(receive_time); });
  channel_->SetWriteCallback([this]() { HandleWrite(); });
  channel_->SetCloseCallback([this]() { HandleClose(); });
  channel_->SetErrorCallback([this]() { HandleError(); });

  LOG_DEBUG << "TcpConnection::ctor[" << name_ << "] at " << this
            << " fd=" << sockfd;
  if (socket_->Valid()) {
    socket_->SetKeepAlive(true);
  }
}

TcpConnection::~TcpConnection() {
  LOG_DEBUG << "TcpConnection::dtor[" << name_ << "] at " << this
            << " fd=" << channel_->Fd() << " state=" << StateToString();
  if (state_.load(std::memory_order_acquire) != kDisconnected) {
    LOG_WARN << "TcpConnection::dtor[" << name_
             << "] destroyed in non-disconnected state=" << StateToString();
  }
}

void TcpConnection::SetTcpNoDelay(bool on) {
  if (socket_->Valid()) {
    socket_->SetTcpNoDelay(on);
  }
}

void TcpConnection::Send(const void* data, size_t len) {
  if (state_.load(std::memory_order_acquire) != kConnected) {
    return;
  }
  if (data == nullptr && len > 0) {
    LOG_ERROR << "TcpConnection::Send[" << name_
              << "] null data with len=" << len;
    return;
  }
  if (loop_->IsInLoopThread()) {
    SendInLoop(data, len);
  } else {
    auto payload = std::make_shared<std::string>();
    if (len > 0) {
      payload->assign(static_cast<const char*>(data), len);
    }
    auto self = shared_from_this();
    loop_->RunInLoop(
        [self, payload]() { self->SendInLoop(payload->data(), payload->size()); });
  }
}

void TcpConnection::Send(std::string_view message) {
  if (state_.load(std::memory_order_acquire) != kConnected) {
    return;
  }
  if (loop_->IsInLoopThread()) {
    SendInLoop(message.data(), message.size());
  } else {
    auto payload = std::make_shared<std::string>(message);
    auto self = shared_from_this();
    loop_->RunInLoop(
        [self, payload]() { self->SendInLoop(payload->data(), payload->size()); });
  }
}

void TcpConnection::Send(Buffer* buf) {
  if (buf == nullptr || buf->ReadableBytes() == 0) {
    return;
  }
  if (state_.load(std::memory_order_acquire) != kConnected) {
    return;
  }
  if (loop_->IsInLoopThread()) {
    SendInLoop(buf->Peek(), buf->ReadableBytes());
    buf->RetrieveAll();
  } else {
    auto payload = std::make_shared<Buffer>(0);
    payload->Swap(*buf);
    auto self = shared_from_this();
    loop_->RunInLoop([self, payload]() {
      self->SendInLoop(payload->Peek(), payload->ReadableBytes());
    });
  }
}

void TcpConnection::SendInLoop(const void* data, size_t len) {
  loop_->AssertInLoopThread();

  if (state_.load(std::memory_order_acquire) == kDisconnected) {
    LOG_WARN << "TcpConnection::SendInLoop[" << name_
             << "] disconnected, give up writing";
    return;
  }
  if (shutdown_pending_ && !channel_->IsWriting()) {
    LOG_WARN << "TcpConnection::SendInLoop[" << name_
             << "] shutdown already completed, give up writing";
    return;
  }
  if (len == 0) {
    return;
  }

  ssize_t nwrote = 0;
  size_t remaining = len;
  bool fault_error = false;

  if (!channel_->IsWriting() && output_buffer_.ReadableBytes() == 0) {
    if (len > 0) {
      nwrote = sockets::Write(channel_->Fd(), data, len);
    }
    if (nwrote >= 0) {
      remaining = len - static_cast<size_t>(nwrote);
      if (remaining == 0 && write_complete_callback_) {
        auto self = shared_from_this();
        auto cb = write_complete_callback_;
        loop_->QueueInLoop([self, cb]() { cb(self); });
      }
    } else {
      const int err = errno;
      nwrote = 0;
      if (err != EWOULDBLOCK && err != EAGAIN && err != EINTR) {
        errno = err;
        LOG_SYSERR << "TcpConnection::SendInLoop[" << name_ << "]";
        if (err == EPIPE || err == ECONNRESET) {
          fault_error = true;
        }
      }
    }
  }

  if (!fault_error && remaining > 0) {
    const size_t old_len = output_buffer_.ReadableBytes();
    const size_t new_len = old_len + remaining;
    if (new_len >= high_water_mark_ && old_len < high_water_mark_ &&
        high_water_mark_callback_) {
      auto self = shared_from_this();
      auto cb = high_water_mark_callback_;
      loop_->QueueInLoop([self, cb, new_len]() { cb(self, new_len); });
    }
    output_buffer_.Append(static_cast<const char*>(data) + nwrote, remaining);
    if (!channel_->IsWriting()) {
      channel_->EnableWriting();
    }
  }
}

void TcpConnection::Shutdown() {
  StateE expected = kConnected;
  if (state_.compare_exchange_strong(expected, kDisconnecting,
                                     std::memory_order_acq_rel,
                                     std::memory_order_acquire)) {
    auto self = shared_from_this();
    loop_->QueueInLoop([self]() { self->ShutdownInLoop(); });
  }
}

void TcpConnection::ShutdownInLoop() {
  loop_->AssertInLoopThread();
  if (state_.load(std::memory_order_acquire) == kDisconnected) {
    return;
  }
  shutdown_pending_ = true;
  if (!channel_->IsWriting()) {
    socket_->ShutdownWrite();
  }
}

void TcpConnection::ForceClose() {
  StateE expected = state_.load(std::memory_order_acquire);
  while (expected == kConnected || expected == kDisconnecting) {
    if (state_.compare_exchange_weak(expected, kDisconnecting,
                                     std::memory_order_acq_rel,
                                     std::memory_order_acquire)) {
      auto self = shared_from_this();
      loop_->QueueInLoop([self]() { self->ForceCloseInLoop(); });
      break;
    }
  }
}

void TcpConnection::ForceCloseWithDelay(double seconds) {
  StateE expected = state_.load(std::memory_order_acquire);
  while (expected == kConnected || expected == kDisconnecting) {
    if (state_.compare_exchange_weak(expected, kDisconnecting,
                                     std::memory_order_acq_rel,
                                     std::memory_order_acquire)) {
      loop_->RunAfter(
          seconds,
          MakeWeakCallback(shared_from_this(), &TcpConnection::ForceClose));
      break;
    }
  }
}

void TcpConnection::ForceCloseInLoop() {
  loop_->AssertInLoopThread();
  const StateE s = state_.load(std::memory_order_acquire);
  if (s == kConnected || s == kDisconnecting) {
    HandleClose();
  }
}

void TcpConnection::StartRead() {
  auto self = shared_from_this();
  loop_->RunInLoop([self]() { self->StartReadInLoop(); });
}

void TcpConnection::StartReadInLoop() {
  loop_->AssertInLoopThread();
  const StateE s = state_.load(std::memory_order_acquire);
  if (s != kConnected && s != kDisconnecting) {
    return;
  }
  if (!reading_.load(std::memory_order_acquire) || !channel_->IsReading()) {
    channel_->EnableReading();
    reading_.store(true, std::memory_order_release);
  }
}

void TcpConnection::StopRead() {
  auto self = shared_from_this();
  loop_->RunInLoop([self]() { self->StopReadInLoop(); });
}

void TcpConnection::StopReadInLoop() {
  loop_->AssertInLoopThread();
  const StateE s = state_.load(std::memory_order_acquire);
  if (s != kConnected && s != kDisconnecting) {
    return;
  }
  if (reading_.load(std::memory_order_acquire) || channel_->IsReading()) {
    channel_->DisableReading();
    reading_.store(false, std::memory_order_release);
  }
}

void TcpConnection::ConnectEstablished() {
  loop_->AssertInLoopThread();
  if (state_.load(std::memory_order_acquire) != kConnecting) {
    LOG_WARN << "TcpConnection::ConnectEstablished[" << name_
             << "] unexpected state=" << StateToString();
    return;
  }
  state_.store(kConnected, std::memory_order_release);
  reading_.store(true, std::memory_order_release);
  channel_->Tie(shared_from_this());
  channel_->EnableReading();
  if (connection_callback_) {
    connection_callback_(shared_from_this());
  }
}

void TcpConnection::ConnectDestroyed() {
  loop_->AssertInLoopThread();
  const StateE s = state_.load(std::memory_order_acquire);
  if (s == kConnected) {
    state_.store(kDisconnected, std::memory_order_release);
    reading_.store(false, std::memory_order_release);
    shutdown_pending_ = false;
    channel_->DisableAll();
    if (connection_callback_) {
      connection_callback_(shared_from_this());
    }
  } else if (s == kConnecting || s == kDisconnecting) {
    state_.store(kDisconnected, std::memory_order_release);
    reading_.store(false, std::memory_order_release);
    shutdown_pending_ = false;
    channel_->DisableAll();
  }
  if (channel_->Index() >= 0) {
    channel_->Remove();
  }
}

void TcpConnection::HandleRead(Timestamp receive_time) {
  loop_->AssertInLoopThread();
  int saved_errno = 0;
  const ssize_t n = input_buffer_.ReadFd(channel_->Fd(), &saved_errno);
  if (n > 0) {
    if (message_callback_) {
      message_callback_(shared_from_this(), &input_buffer_, receive_time);
    }
  } else if (n == 0) {
    HandleClose();
  } else {
    if (saved_errno == EAGAIN || saved_errno == EWOULDBLOCK ||
        saved_errno == EINTR) {
      return;
    }
    errno = saved_errno;
    LOG_SYSERR << "TcpConnection::HandleRead[" << name_ << "]";
    HandleError();
  }
}

void TcpConnection::HandleWrite() {
  loop_->AssertInLoopThread();
  if (channel_->IsWriting()) {
    const ssize_t n = sockets::Write(channel_->Fd(), output_buffer_.Peek(),
                                     output_buffer_.ReadableBytes());
    if (n > 0) {
      output_buffer_.Retrieve(static_cast<size_t>(n));
      if (output_buffer_.ReadableBytes() == 0) {
        channel_->DisableWriting();
        if (write_complete_callback_) {
          auto self = shared_from_this();
          auto cb = write_complete_callback_;
          loop_->QueueInLoop([self, cb]() { cb(self); });
        }
        if (shutdown_pending_) {
          ShutdownInLoop();
        }
      }
    } else if (n < 0) {
      const int err = errno;
      if (err != EAGAIN && err != EWOULDBLOCK && err != EINTR) {
        errno = err;
        LOG_SYSERR << "TcpConnection::HandleWrite[" << name_ << "]";
        channel_->DisableWriting();
        shutdown_pending_ = false;
        HandleError();
      }
    }
  } else {
    LOG_TRACE << "Connection fd = " << channel_->Fd()
              << " is down, no more writing";
  }
}

void TcpConnection::HandleClose() {
  loop_->AssertInLoopThread();
  LOG_TRACE << "fd = " << channel_->Fd() << " state = " << StateToString();
  const StateE prev = state_.exchange(kDisconnected, std::memory_order_acq_rel);
  if (prev == kDisconnected) {
    return;
  }
  reading_.store(false, std::memory_order_release);
  shutdown_pending_ = false;
  channel_->DisableAll();

  TcpConnectionPtr guard_this(shared_from_this());
  if (connection_callback_) {
    connection_callback_(guard_this);
  }
  if (close_callback_) {
    close_callback_(guard_this);
  }
}

void TcpConnection::HandleError() {
  const int err = sockets::GetSocketError(channel_->Fd());
  LOG_ERROR << "TcpConnection::HandleError[" << name_
            << "] - SO_ERROR = " << err << " " << strerror_tl(err);
}

const char* TcpConnection::StateToString() const noexcept {
  switch (state_.load(std::memory_order_acquire)) {
    case kDisconnected:
      return "kDisconnected";
    case kConnecting:
      return "kConnecting";
    case kConnected:
      return "kConnected";
    case kDisconnecting:
      return "kDisconnecting";
    default:
      return "unknown state";
  }
}

}  // namespace te::net
