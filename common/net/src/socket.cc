#include "te/net/socket.h"

#include "te/net/sockets_ops.h"

#include <cerrno>

namespace te::net {

Socket::Socket(Socket&& other) noexcept : sockfd_(other.sockfd_) {
  other.sockfd_ = -1;
}

Socket& Socket::operator=(Socket&& other) noexcept {
  if (this != &other) {
    if (sockfd_ >= 0) {
      sockets::Close(sockfd_);
    }
    sockfd_ = other.sockfd_;
    other.sockfd_ = -1;
  }
  return *this;
}

Socket::~Socket() {
  if (sockfd_ >= 0) {
    sockets::Close(sockfd_);
  }
}

bool Socket::BindAddress(const InetAddress& local_addr, int* saved_errno) {
  if (!local_addr.Valid()) {
    if (saved_errno != nullptr) {
      *saved_errno = EINVAL;
    }
    errno = EINVAL;
    return false;
  }
  return sockets::Bind(sockfd_, local_addr.GetSockAddr(), saved_errno);
}

bool Socket::Listen(int backlog, int* saved_errno) {
  return sockets::Listen(sockfd_, backlog, saved_errno);
}

int Socket::Accept(InetAddress* peer_addr, int* saved_errno) {
  struct sockaddr_storage addr{};
  const int connfd = sockets::Accept(sockfd_, &addr, saved_errno);
  if (connfd >= 0 && peer_addr != nullptr) {
    peer_addr->SetSockAddr(addr);
  }
  return connfd;
}

void Socket::ShutdownWrite() {
  sockets::ShutdownWrite(sockfd_);
}

bool Socket::SetTcpNoDelay(bool on) {
  return sockets::SetTcpNoDelay(sockfd_, on);
}

bool Socket::SetReuseAddr(bool on) {
  return sockets::SetReuseAddr(sockfd_, on);
}

bool Socket::SetReusePort(bool on) {
  return sockets::SetReusePort(sockfd_, on);
}

bool Socket::SetKeepAlive(bool on) {
  return sockets::SetKeepAlive(sockfd_, on);
}

bool Socket::SetRcvBuf(int bytes) {
  return sockets::SetRcvBuf(sockfd_, bytes);
}

bool Socket::SetSndBuf(int bytes) {
  return sockets::SetSndBuf(sockfd_, bytes);
}

InetAddress Socket::LocalAddress() const {
  return InetAddress(sockets::GetLocalAddr(sockfd_));
}

InetAddress Socket::PeerAddress() const {
  return InetAddress(sockets::GetPeerAddr(sockfd_));
}

}  // namespace te::net
