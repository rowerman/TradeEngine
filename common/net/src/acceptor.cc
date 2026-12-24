#include "te/net/acceptor.h"

#include "te/net/base/logging.h"
#include "te/net/event_loop.h"
#include "te/net/sockets_ops.h"

#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

namespace te::net {

namespace {

int CreateAcceptSocket(const InetAddress& listen_addr,
                       int* saved_errno) noexcept {
  if (!listen_addr.Valid()) {
    if (saved_errno != nullptr) {
      *saved_errno = EINVAL;
    }
    return -1;
  }
  return sockets::CreateNonblocking(listen_addr.Family(), saved_errno);
}

}  // namespace

Acceptor::Acceptor(EventLoop* loop, const InetAddress& listen_addr,
                   bool reuse_port)
    : loop_(loop),
      listen_addr_(listen_addr),
      init_errno_(0),
      accept_socket_(CreateAcceptSocket(listen_addr_, &init_errno_)),
      accept_channel_(loop_, accept_socket_.Fd()),
      bound_(false),
      listening_(false),
      channel_added_(false),
      idle_fd_(::open("/dev/null", O_RDONLY | O_CLOEXEC)) {
  if (accept_socket_.Valid()) {
    accept_socket_.SetReuseAddr(true);
    if (reuse_port) {
      accept_socket_.SetReusePort(true);
    }
  }
  accept_channel_.SetReadCallback([this](Timestamp) { HandleRead(); });
}

Acceptor::~Acceptor() {
  if (accept_channel_.IsReading() || !accept_channel_.IsNoneEvent()) {
    accept_channel_.DisableAll();
  }
  if (channel_added_ || listening_ || accept_channel_.Index() >= 0) {
    accept_channel_.Remove();
  }
  if (idle_fd_ >= 0) {
    ::close(idle_fd_);
  }
}

bool Acceptor::Listen(int* saved_errno) {
  loop_->AssertInLoopThread();

  if (listening_) {
    if (saved_errno != nullptr) {
      *saved_errno = 0;
    }
    return true;
  }

  if (!accept_socket_.Valid()) {
    const int err = init_errno_ != 0 ? init_errno_ : EBADF;
    if (saved_errno != nullptr) {
      *saved_errno = err;
    }
    errno = err;
    return false;
  }

  if (!bound_) {
    int bind_errno = 0;
    if (!accept_socket_.BindAddress(listen_addr_, &bind_errno)) {
      if (saved_errno != nullptr) {
        *saved_errno = bind_errno;
      }
      errno = bind_errno;
      return false;
    }
    bound_ = true;
  }

  int listen_errno = 0;
  if (!accept_socket_.Listen(SOMAXCONN, &listen_errno)) {
    if (saved_errno != nullptr) {
      *saved_errno = listen_errno;
    }
    errno = listen_errno;
    return false;
  }

  listening_ = true;
  channel_added_ = true;
  accept_channel_.EnableReading();
  if (saved_errno != nullptr) {
    *saved_errno = 0;
  }
  return true;
}

InetAddress Acceptor::LocalAddress() const noexcept {
  if (!accept_socket_.Valid()) {
    struct sockaddr_storage empty{};
    return InetAddress(empty);
  }
  return InetAddress(sockets::GetLocalAddr(accept_socket_.Fd()));
}

void Acceptor::HandleRead() {
  loop_->AssertInLoopThread();

  InetAddress peer_addr;
  int saved_errno = 0;
  const int connfd = accept_socket_.Accept(&peer_addr, &saved_errno);
  if (connfd >= 0) {
    if (new_connection_callback_) {
      new_connection_callback_(connfd, peer_addr);
    } else {
      sockets::Close(connfd);
    }
    return;
  }

  if (saved_errno == EAGAIN || saved_errno == EWOULDBLOCK ||
      saved_errno == EINTR) {
    return;
  }

  errno = saved_errno;
  LOG_SYSERR << "in Acceptor::HandleRead";
  if (saved_errno == EMFILE && idle_fd_ >= 0) {
    ::close(idle_fd_);
    const int drained_fd =
        sockets::Accept(accept_socket_.Fd(), nullptr, nullptr);
    if (drained_fd >= 0) {
      sockets::Close(drained_fd);
    }
    idle_fd_ = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
  }
}

}  // namespace te::net
