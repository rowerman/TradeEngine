#include "te/net/connector.h"

#include "te/net/base/logging.h"
#include "te/net/channel.h"
#include "te/net/event_loop.h"
#include "te/net/sockets_ops.h"

#include <algorithm>
#include <cerrno>

namespace te::net {

Connector::Connector(EventLoop* loop, const InetAddress& server_addr)
    : loop_(loop), server_addr_(server_addr) {
  if (loop_ == nullptr) {
    LOG_FATAL << "Connector loop is null";
  }
  LOG_DEBUG << "ctor[" << this << "]";
}

Connector::~Connector() {
  LOG_DEBUG << "dtor[" << this << "]";
  if (retry_timer_id_.Valid()) {
    loop_->Cancel(retry_timer_id_);
    retry_timer_id_ = TimerId();
  }
  if (channel_) {
    const int fd = channel_->Fd();
    const bool close_fd =
        (state_.load(std::memory_order_acquire) == kConnecting) && (fd >= 0);
    if (loop_->IsInLoopThread()) {
      if (channel_->Index() >= 0) {
        channel_->DisableAll();
        channel_->Remove();
      }
      channel_.reset();
      if (close_fd) {
        sockets::Close(fd);
      }
    } else {
      std::shared_ptr<Channel> ch(std::move(channel_));
      loop_->QueueInLoop([ch, fd, close_fd]() {
        if (ch->Index() >= 0) {
          ch->DisableAll();
          ch->Remove();
        }
        if (close_fd) {
          sockets::Close(fd);
        }
      });
    }
  }
}

void Connector::Start() {
  connect_.store(true, std::memory_order_release);
  auto self = shared_from_this();
  loop_->RunInLoop([self]() { self->StartInLoop(); });
}

void Connector::StartInLoop() {
  loop_->AssertInLoopThread();
  CancelRetryTimer();
  if (connect_.load(std::memory_order_acquire)) {
    if (state_.load(std::memory_order_acquire) == kDisconnected) {
      Connect();
    } else {
      LOG_DEBUG << "Connector::StartInLoop - do not connect, state="
                << static_cast<int>(state_.load(std::memory_order_acquire));
    }
  } else {
    LOG_DEBUG << "Connector::StartInLoop - do not connect";
  }
}

void Connector::Restart() {
  loop_->AssertInLoopThread();
  CancelRetryTimer();
  if (state_.load(std::memory_order_acquire) == kConnecting && channel_) {
    const int sockfd = RemoveAndResetChannel();
    sockets::Close(sockfd);
  }
  state_.store(kDisconnected, std::memory_order_release);
  retry_delay_ms_ = kInitRetryDelayMs;
  connect_.store(true, std::memory_order_release);
  StartInLoop();
}

void Connector::Stop() {
  connect_.store(false, std::memory_order_release);
  auto self = shared_from_this();
  loop_->QueueInLoop([self]() { self->StopInLoop(); });
}

void Connector::StopInLoop() {
  loop_->AssertInLoopThread();
  if (connect_.load(std::memory_order_acquire)) {
    return;
  }
  CancelRetryTimer();
  if (state_.load(std::memory_order_acquire) == kConnecting) {
    state_.store(kDisconnected, std::memory_order_release);
    const int sockfd = RemoveAndResetChannel();
    sockets::Close(sockfd);
  }
}

void Connector::Connect() {
  loop_->AssertInLoopThread();
  int saved_errno = 0;
  const int sockfd =
      sockets::CreateNonblocking(server_addr_.Family(), &saved_errno);
  if (sockfd < 0) {
    errno = saved_errno;
    LOG_SYSERR << "Connector::Connect CreateNonblocking failed";
    if (saved_errno == EMFILE || saved_errno == ENFILE ||
        saved_errno == ENOBUFS || saved_errno == ENOMEM) {
      Retry(-1);
    }
    return;
  }

  const int ret = sockets::Connect(sockfd, server_addr_.GetSockAddr());
  const int connect_errno = (ret == 0) ? 0 : errno;
  switch (connect_errno) {
    case 0:
    case EINPROGRESS:
    case EINTR:
    case EISCONN:
      Connecting(sockfd);
      break;

    case EAGAIN:
    case EADDRINUSE:
    case EADDRNOTAVAIL:
    case ECONNREFUSED:
    case ENETUNREACH:
      Retry(sockfd);
      break;

    case EACCES:
    case EPERM:
    case EAFNOSUPPORT:
    case EALREADY:
    case EBADF:
    case EFAULT:
    case ENOTSOCK:
      LOG_SYSERR << "connect error in Connector::Connect " << connect_errno;
      sockets::Close(sockfd);
      break;

    default:
      LOG_SYSERR << "Unexpected error in Connector::Connect " << connect_errno;
      sockets::Close(sockfd);
      break;
  }
}

void Connector::Connecting(int sockfd) {
  loop_->AssertInLoopThread();
  state_.store(kConnecting, std::memory_order_release);
  channel_ = std::make_unique<Channel>(loop_, sockfd);
  std::weak_ptr<Connector> weak = weak_from_this();
  channel_->SetWriteCallback([weak]() {
    if (auto self = weak.lock()) {
      self->HandleWrite();
    }
  });
  channel_->SetErrorCallback([weak]() {
    if (auto self = weak.lock()) {
      self->HandleError();
    }
  });
  channel_->Tie(shared_from_this());
  channel_->EnableWriting();
}

int Connector::RemoveAndResetChannel() {
  loop_->AssertInLoopThread();
  channel_->DisableAll();
  channel_->Remove();
  const int sockfd = channel_->Fd();
  // Keep the old Channel alive until after Channel::HandleEvent finishes,
  // while freeing channel_ immediately so Restart()/Connecting() cannot have
  // a newly created Channel overwritten by a deferred reset.
  std::shared_ptr<Channel> stale_channel(std::move(channel_));
  loop_->QueueInLoop([stale_channel]() {});
  return sockfd;
}

void Connector::HandleWrite() {
  loop_->AssertInLoopThread();
  LOG_TRACE << "Connector::HandleWrite "
            << static_cast<int>(state_.load(std::memory_order_acquire));

  if (state_.load(std::memory_order_acquire) == kConnecting) {
    const int sockfd = RemoveAndResetChannel();
    const int err = sockets::GetSocketError(sockfd);
    if (err != 0) {
      LOG_WARN << "Connector::HandleWrite - SO_ERROR = " << err << " "
               << strerror_tl(err);
      Retry(sockfd);
    } else if (sockets::IsSelfConnect(sockfd)) {
      LOG_WARN << "Connector::HandleWrite - Self connect";
      Retry(sockfd);
    } else {
      retry_delay_ms_ = kInitRetryDelayMs;
      if (connect_.load(std::memory_order_acquire) &&
          new_connection_callback_) {
        state_.store(kConnected, std::memory_order_release);
        new_connection_callback_(sockfd);
      } else {
        state_.store(kDisconnected, std::memory_order_release);
        sockets::Close(sockfd);
      }
    }
  } else {
    LOG_DEBUG << "Connector::HandleWrite - unexpected state="
              << static_cast<int>(state_.load(std::memory_order_acquire));
  }
}

void Connector::HandleError() {
  loop_->AssertInLoopThread();
  LOG_ERROR << "Connector::HandleError state="
            << static_cast<int>(state_.load(std::memory_order_acquire));
  if (state_.load(std::memory_order_acquire) == kConnecting) {
    const int sockfd = RemoveAndResetChannel();
    const int err = sockets::GetSocketError(sockfd);
    LOG_TRACE << "SO_ERROR = " << err << " " << strerror_tl(err);
    Retry(sockfd);
  }
}

void Connector::Retry(int sockfd) {
  loop_->AssertInLoopThread();
  sockets::Close(sockfd);
  state_.store(kDisconnected, std::memory_order_release);
  CancelRetryTimer();
  if (connect_.load(std::memory_order_acquire)) {
    LOG_INFO << "Connector::Retry - Retry connecting to "
             << server_addr_.ToIpPort() << " in " << retry_delay_ms_
             << " milliseconds.";
    const int delay_ms = retry_delay_ms_;
    retry_delay_ms_ = std::min(retry_delay_ms_ * 2, kMaxRetryDelayMs);
    std::weak_ptr<Connector> weak = weak_from_this();
    retry_timer_id_ = loop_->RunAfter(delay_ms / 1000.0, [weak]() {
      if (auto self = weak.lock()) {
        self->StartInLoop();
      }
    });
  } else {
    LOG_DEBUG << "Connector::Retry - do not connect";
  }
}

void Connector::CancelRetryTimer() {
  loop_->AssertInLoopThread();
  if (retry_timer_id_.Valid()) {
    loop_->Cancel(retry_timer_id_);
    retry_timer_id_ = TimerId();
  }
}

}  // namespace te::net
