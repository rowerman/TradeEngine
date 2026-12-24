#include "te/net/sockets_ops.h"

#include "te/net/base/logging.h"
#include "te/net/endian.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <unistd.h>

namespace te::net::sockets {

namespace {

bool SetIntSockOpt(int sockfd, int level, int optname, int optval) noexcept {
  return ::setsockopt(sockfd, level, optname, &optval,
                      static_cast<socklen_t>(sizeof(optval))) == 0;
}

}  // namespace

socklen_t SockAddrLen(const struct sockaddr* addr) noexcept {
  if (addr == nullptr) {
    return 0;
  }
  return addr->sa_family == AF_INET6
             ? static_cast<socklen_t>(sizeof(struct sockaddr_in6))
             : static_cast<socklen_t>(sizeof(struct sockaddr_in));
}

int CreateNonblocking(sa_family_t family, int* saved_errno) noexcept {
  const int sockfd =
      ::socket(family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_TCP);
  if (sockfd < 0) {
    const int err = errno;
    if (saved_errno != nullptr) {
      *saved_errno = err;
    }
    errno = err;
    return -1;
  }
  if (saved_errno != nullptr) {
    *saved_errno = 0;
  }
  return sockfd;
}

int CreateNonblockingOrDie(sa_family_t family) {
  int saved_errno = 0;
  const int sockfd = CreateNonblocking(family, &saved_errno);
  if (sockfd < 0) {
    errno = saved_errno;
    LOG_SYSFATAL << "sockets::CreateNonblockingOrDie";
  }
  return sockfd;
}

int Connect(int sockfd, const struct sockaddr* addr) noexcept {
  if (addr == nullptr) {
    errno = EINVAL;
    return -1;
  }
  return ::connect(sockfd, addr, SockAddrLen(addr));
}

bool Bind(int sockfd, const struct sockaddr* addr, int* saved_errno) noexcept {
  if (addr == nullptr) {
    if (saved_errno != nullptr) {
      *saved_errno = EINVAL;
    }
    errno = EINVAL;
    return false;
  }
  if (::bind(sockfd, addr, SockAddrLen(addr)) < 0) {
    const int err = errno;
    if (saved_errno != nullptr) {
      *saved_errno = err;
    }
    errno = err;
    return false;
  }
  if (saved_errno != nullptr) {
    *saved_errno = 0;
  }
  return true;
}

bool Listen(int sockfd, int backlog, int* saved_errno) noexcept {
  if (::listen(sockfd, backlog) < 0) {
    const int err = errno;
    if (saved_errno != nullptr) {
      *saved_errno = err;
    }
    errno = err;
    return false;
  }
  if (saved_errno != nullptr) {
    *saved_errno = 0;
  }
  return true;
}

int Accept(int sockfd, struct sockaddr_storage* addr,
           int* saved_errno) noexcept {
  socklen_t addrlen = 0;
  struct sockaddr* raw_addr = nullptr;
  socklen_t* raw_addrlen = nullptr;
  if (addr != nullptr) {
    *addr = {};
    addrlen = static_cast<socklen_t>(sizeof(*addr));
    raw_addr = reinterpret_cast<struct sockaddr*>(addr);
    raw_addrlen = &addrlen;
  }
  const int connfd =
      ::accept4(sockfd, raw_addr, raw_addrlen, SOCK_NONBLOCK | SOCK_CLOEXEC);
  if (connfd < 0) {
    const int err = errno;
    if (saved_errno != nullptr) {
      *saved_errno = err;
    }
    errno = err;
    return -1;
  }
  if (saved_errno != nullptr) {
    *saved_errno = 0;
  }
  return connfd;
}

ssize_t Read(int sockfd, void* buf, size_t count) noexcept {
  return ::read(sockfd, buf, count);
}

ssize_t Readv(int sockfd, const struct iovec* iov, int iovcnt) noexcept {
  return ::readv(sockfd, iov, iovcnt);
}

ssize_t Write(int sockfd, const void* buf, size_t count) noexcept {
  return ::write(sockfd, buf, count);
}

void Close(int sockfd) noexcept {
  if (sockfd >= 0) {
    ::close(sockfd);
  }
}

void ShutdownWrite(int sockfd) noexcept {
  if (sockfd >= 0) {
    ::shutdown(sockfd, SHUT_WR);
  }
}

struct sockaddr_storage GetLocalAddr(int sockfd) noexcept {
  struct sockaddr_storage local_addr{};
  socklen_t addrlen = static_cast<socklen_t>(sizeof(local_addr));
  if (::getsockname(sockfd, reinterpret_cast<struct sockaddr*>(&local_addr),
                    &addrlen) < 0) {
    local_addr = {};
  }
  return local_addr;
}

struct sockaddr_storage GetPeerAddr(int sockfd) noexcept {
  struct sockaddr_storage peer_addr{};
  socklen_t addrlen = static_cast<socklen_t>(sizeof(peer_addr));
  if (::getpeername(sockfd, reinterpret_cast<struct sockaddr*>(&peer_addr),
                    &addrlen) < 0) {
    peer_addr = {};
  }
  return peer_addr;
}

int GetSocketError(int sockfd) noexcept {
  int optval = 0;
  socklen_t optlen = static_cast<socklen_t>(sizeof(optval));
  if (::getsockopt(sockfd, SOL_SOCKET, SO_ERROR, &optval, &optlen) < 0) {
    return errno;
  }
  return optval;
}

bool IsSelfConnect(int sockfd) noexcept {
  const struct sockaddr_storage local = GetLocalAddr(sockfd);
  const struct sockaddr_storage peer = GetPeerAddr(sockfd);
  if (local.ss_family != peer.ss_family) {
    return false;
  }
  if (local.ss_family == AF_INET) {
    struct sockaddr_in l4{};
    struct sockaddr_in p4{};
    std::memcpy(&l4, &local, sizeof(l4));
    std::memcpy(&p4, &peer, sizeof(p4));
    return l4.sin_port == p4.sin_port &&
           l4.sin_addr.s_addr == p4.sin_addr.s_addr;
  }
  if (local.ss_family == AF_INET6) {
    struct sockaddr_in6 l6{};
    struct sockaddr_in6 p6{};
    std::memcpy(&l6, &local, sizeof(l6));
    std::memcpy(&p6, &peer, sizeof(p6));
    return l6.sin6_port == p6.sin6_port &&
           l6.sin6_scope_id == p6.sin6_scope_id &&
           std::memcmp(&l6.sin6_addr, &p6.sin6_addr, sizeof(l6.sin6_addr)) == 0;
  }
  return false;
}

bool SetReuseAddr(int sockfd, bool on) noexcept {
  return SetIntSockOpt(sockfd, SOL_SOCKET, SO_REUSEADDR, on ? 1 : 0);
}

bool SetReusePort(int sockfd, bool on) noexcept {
#ifdef SO_REUSEPORT
  return SetIntSockOpt(sockfd, SOL_SOCKET, SO_REUSEPORT, on ? 1 : 0);
#else
  (void)sockfd;
  (void)on;
  errno = ENOTSUP;
  return false;
#endif
}

bool SetTcpNoDelay(int sockfd, bool on) noexcept {
  return SetIntSockOpt(sockfd, IPPROTO_TCP, TCP_NODELAY, on ? 1 : 0);
}

bool SetKeepAlive(int sockfd, bool on) noexcept {
  return SetIntSockOpt(sockfd, SOL_SOCKET, SO_KEEPALIVE, on ? 1 : 0);
}

bool SetRcvBuf(int sockfd, int bytes) noexcept {
  if (bytes < 0) {
    errno = EINVAL;
    return false;
  }
  return SetIntSockOpt(sockfd, SOL_SOCKET, SO_RCVBUF, bytes);
}

bool SetSndBuf(int sockfd, int bytes) noexcept {
  if (bytes < 0) {
    errno = EINVAL;
    return false;
  }
  return SetIntSockOpt(sockfd, SOL_SOCKET, SO_SNDBUF, bytes);
}

void ToIp(char* buf, size_t size, const struct sockaddr* addr) noexcept {
  if (buf == nullptr || size == 0) {
    return;
  }
  buf[0] = '\0';
  if (addr == nullptr) {
    return;
  }

  char ip[INET6_ADDRSTRLEN] = {};
  if (addr->sa_family == AF_INET) {
    struct sockaddr_in addr4{};
    std::memcpy(&addr4, addr, sizeof(addr4));
    if (::inet_ntop(AF_INET, &addr4.sin_addr, ip,
                    static_cast<socklen_t>(sizeof(ip))) == nullptr) {
      return;
    }
  } else if (addr->sa_family == AF_INET6) {
    struct sockaddr_in6 addr6{};
    std::memcpy(&addr6, addr, sizeof(addr6));
    if (::inet_ntop(AF_INET6, &addr6.sin6_addr, ip,
                    static_cast<socklen_t>(sizeof(ip))) == nullptr) {
      return;
    }
  } else {
    return;
  }

  std::snprintf(buf, size, "%s", ip);
}

void ToIpPort(char* buf, size_t size, const struct sockaddr* addr) noexcept {
  if (buf == nullptr || size == 0) {
    return;
  }
  buf[0] = '\0';
  if (addr == nullptr) {
    return;
  }

  char ip[INET6_ADDRSTRLEN] = {};
  if (addr->sa_family == AF_INET) {
    struct sockaddr_in addr4{};
    std::memcpy(&addr4, addr, sizeof(addr4));
    if (::inet_ntop(AF_INET, &addr4.sin_addr, ip,
                    static_cast<socklen_t>(sizeof(ip))) == nullptr) {
      return;
    }
    std::snprintf(buf, size, "%s:%u", ip,
                  static_cast<unsigned>(NetworkToHost16(addr4.sin_port)));
  } else if (addr->sa_family == AF_INET6) {
    struct sockaddr_in6 addr6{};
    std::memcpy(&addr6, addr, sizeof(addr6));
    if (::inet_ntop(AF_INET6, &addr6.sin6_addr, ip,
                    static_cast<socklen_t>(sizeof(ip))) == nullptr) {
      return;
    }
    std::snprintf(buf, size, "[%s]:%u", ip,
                  static_cast<unsigned>(NetworkToHost16(addr6.sin6_port)));
  }
}

}  // namespace te::net::sockets
