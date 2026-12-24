#include "te/net/udp_socket.h"

#include "te/net/endian.h"
#include "te/net/sockets_ops.h"

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <netinet/in.h>

namespace te::net {

namespace {

void SaveErrno(int err, int* saved_errno) noexcept {
  if (saved_errno != nullptr) {
    *saved_errno = err;
  }
  errno = err;
}

bool SetIpIntOpt(int sockfd, int optname, int optval) noexcept {
  if (sockfd < 0) {
    errno = EBADF;
    return false;
  }
  return ::setsockopt(sockfd, IPPROTO_IP, optname, &optval,
                      static_cast<socklen_t>(sizeof(optval))) == 0;
}

bool BuildIpMreq(const InetAddress& group_addr, const InetAddress& iface_addr,
                 struct ip_mreq* mreq) noexcept {
  if (mreq == nullptr || group_addr.Family() != AF_INET ||
      iface_addr.Family() != AF_INET) {
    errno = EINVAL;
    return false;
  }
  struct sockaddr_in group4{};
  struct sockaddr_in iface4{};
  std::memcpy(&group4, group_addr.GetSockAddr(), sizeof(group4));
  std::memcpy(&iface4, iface_addr.GetSockAddr(), sizeof(iface4));
  const uint32_t group_host = sockets::NetworkToHost32(group4.sin_addr.s_addr);
  if (!IN_MULTICAST(group_host)) {
    errno = EINVAL;
    return false;
  }
  *mreq = {};
  mreq->imr_multiaddr = group4.sin_addr;
  mreq->imr_interface = iface4.sin_addr;
  return true;
}

}  // namespace

UdpSocket UdpSocket::Create(sa_family_t family, int* saved_errno) noexcept {
  const int sockfd =
      ::socket(family, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_UDP);
  if (sockfd < 0) {
    SaveErrno(errno, saved_errno);
    return UdpSocket(-1);
  }
  if (saved_errno != nullptr) {
    *saved_errno = 0;
  }
  return UdpSocket(sockfd);
}

UdpSocket::UdpSocket(UdpSocket&& other) noexcept : sockfd_(other.sockfd_) {
  other.sockfd_ = -1;
}

UdpSocket& UdpSocket::operator=(UdpSocket&& other) noexcept {
  if (this != &other) {
    Close();
    sockfd_ = other.sockfd_;
    other.sockfd_ = -1;
  }
  return *this;
}

UdpSocket::~UdpSocket() {
  Close();
}

void UdpSocket::Close() noexcept {
  if (sockfd_ >= 0) {
    const int saved = errno;
    sockets::Close(sockfd_);
    sockfd_ = -1;
    errno = saved;
  }
}

bool UdpSocket::Bind(const InetAddress& local_addr, int* saved_errno) noexcept {
  if (!local_addr.Valid()) {
    SaveErrno(EINVAL, saved_errno);
    return false;
  }
  if (sockfd_ < 0) {
    SaveErrno(EBADF, saved_errno);
    return false;
  }
  if (::bind(sockfd_, local_addr.GetSockAddr(),
             local_addr.GetSockAddrLen()) < 0) {
    SaveErrno(errno, saved_errno);
    return false;
  }
  if (saved_errno != nullptr) {
    *saved_errno = 0;
  }
  return true;
}

InetAddress UdpSocket::LocalAddress() const noexcept {
  if (sockfd_ < 0) {
    struct sockaddr_storage empty{};
    return InetAddress(empty);
  }
  return InetAddress(sockets::GetLocalAddr(sockfd_));
}

ssize_t UdpSocket::SendTo(const void* data, size_t len,
                          const InetAddress& peer_addr, int* saved_errno,
                          int flags) noexcept {
  if (!peer_addr.Valid() || (len > 0 && data == nullptr)) {
    SaveErrno(EINVAL, saved_errno);
    return -1;
  }
  if (sockfd_ < 0) {
    SaveErrno(EBADF, saved_errno);
    return -1;
  }
  const void* send_buf = (len == 0 && data == nullptr) ? "" : data;
  const ssize_t n =
      ::sendto(sockfd_, send_buf, len, flags, peer_addr.GetSockAddr(),
               peer_addr.GetSockAddrLen());
  if (n < 0) {
    SaveErrno(errno, saved_errno);
    return -1;
  }
  if (saved_errno != nullptr) {
    *saved_errno = 0;
  }
  return n;
}

ssize_t UdpSocket::RecvFrom(void* buf, size_t len, InetAddress* peer_addr,
                            int* saved_errno, int flags) noexcept {
  if (len > 0 && buf == nullptr) {
    SaveErrno(EINVAL, saved_errno);
    return -1;
  }
  if (sockfd_ < 0) {
    SaveErrno(EBADF, saved_errno);
    return -1;
  }
  char dummy = 0;
  void* recv_buf = (len == 0 && buf == nullptr) ? &dummy : buf;

  ssize_t n = -1;
  if (peer_addr != nullptr) {
    struct sockaddr_storage addr{};
    socklen_t addrlen = static_cast<socklen_t>(sizeof(addr));
    n = ::recvfrom(sockfd_, recv_buf, len, flags,
                   reinterpret_cast<struct sockaddr*>(&addr), &addrlen);
    if (n >= 0) {
      peer_addr->SetSockAddr(addr);
    }
  } else {
    n = ::recvfrom(sockfd_, recv_buf, len, flags, nullptr, nullptr);
  }

  if (n < 0) {
    SaveErrno(errno, saved_errno);
    return -1;
  }
  if (saved_errno != nullptr) {
    *saved_errno = 0;
  }
  return n;
}

bool UdpSocket::SetReuseAddr(bool on) noexcept {
  return sockets::SetReuseAddr(sockfd_, on);
}

bool UdpSocket::SetReusePort(bool on) noexcept {
  return sockets::SetReusePort(sockfd_, on);
}

bool UdpSocket::SetRcvBuf(int bytes) noexcept {
  return sockets::SetRcvBuf(sockfd_, bytes);
}

bool UdpSocket::SetSndBuf(int bytes) noexcept {
  return sockets::SetSndBuf(sockfd_, bytes);
}

bool UdpSocket::SetMulticastLoop(bool on) noexcept {
  return SetIpIntOpt(sockfd_, IP_MULTICAST_LOOP, on ? 1 : 0);
}

bool UdpSocket::SetMulticastTtl(int ttl) noexcept {
  if (ttl < 0 || ttl > 255) {
    errno = EINVAL;
    return false;
  }
  return SetIpIntOpt(sockfd_, IP_MULTICAST_TTL, ttl);
}

bool UdpSocket::SetMulticastInterface(const InetAddress& iface_addr) noexcept {
  if (iface_addr.Family() != AF_INET) {
    errno = EINVAL;
    return false;
  }
  if (sockfd_ < 0) {
    errno = EBADF;
    return false;
  }
  struct sockaddr_in addr4{};
  std::memcpy(&addr4, iface_addr.GetSockAddr(), sizeof(addr4));
  return ::setsockopt(sockfd_, IPPROTO_IP, IP_MULTICAST_IF, &addr4.sin_addr,
                      static_cast<socklen_t>(sizeof(addr4.sin_addr))) == 0;
}

bool UdpSocket::JoinMulticastGroup(const InetAddress& group_addr,
                                   const InetAddress& iface_addr) noexcept {
  struct ip_mreq mreq{};
  if (!BuildIpMreq(group_addr, iface_addr, &mreq)) {
    return false;
  }
  if (sockfd_ < 0) {
    errno = EBADF;
    return false;
  }
  return ::setsockopt(sockfd_, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq,
                      static_cast<socklen_t>(sizeof(mreq))) == 0;
}

bool UdpSocket::LeaveMulticastGroup(const InetAddress& group_addr,
                                    const InetAddress& iface_addr) noexcept {
  struct ip_mreq mreq{};
  if (!BuildIpMreq(group_addr, iface_addr, &mreq)) {
    return false;
  }
  if (sockfd_ < 0) {
    errno = EBADF;
    return false;
  }
  return ::setsockopt(sockfd_, IPPROTO_IP, IP_DROP_MEMBERSHIP, &mreq,
                      static_cast<socklen_t>(sizeof(mreq))) == 0;
}

}  // namespace te::net
