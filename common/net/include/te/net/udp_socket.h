#pragma once

#include "te/net/base/noncopyable.h"
#include "te/net/inet_address.h"

#include <cstddef>
#include <sys/socket.h>
#include <sys/types.h>

namespace te::net {

class UdpSocket : public NonCopyable {
 public:
  explicit UdpSocket(int sockfd = -1) noexcept : sockfd_(sockfd) {}
  static UdpSocket Create(sa_family_t family = AF_INET,
                          int* saved_errno = nullptr) noexcept;

  UdpSocket(UdpSocket&& other) noexcept;
  UdpSocket& operator=(UdpSocket&& other) noexcept;
  ~UdpSocket();

  int Fd() const noexcept { return sockfd_; }
  bool Valid() const noexcept { return sockfd_ >= 0; }
  void Close() noexcept;

  bool Bind(const InetAddress& local_addr, int* saved_errno = nullptr) noexcept;
  InetAddress LocalAddress() const noexcept;

  ssize_t SendTo(const void* data, size_t len, const InetAddress& peer_addr,
                 int* saved_errno = nullptr,
                 int flags = MSG_DONTWAIT | MSG_NOSIGNAL) noexcept;
  ssize_t RecvFrom(void* buf, size_t len, InetAddress* peer_addr = nullptr,
                   int* saved_errno = nullptr,
                   int flags = MSG_DONTWAIT | MSG_NOSIGNAL) noexcept;

  // All option setters return true on success; on failure they return false
  // with errno set (EINVAL for invalid arguments, EBADF if socket is invalid).
  bool SetReuseAddr(bool on) noexcept;
  bool SetReusePort(bool on) noexcept;
  bool SetRcvBuf(int bytes) noexcept;
  bool SetSndBuf(int bytes) noexcept;

  // IPv4 multicast options.
  bool SetMulticastLoop(bool on) noexcept;
  bool SetMulticastTtl(int ttl) noexcept;
  bool SetMulticastInterface(const InetAddress& iface_addr) noexcept;
  bool JoinMulticastGroup(
      const InetAddress& group_addr,
      const InetAddress& iface_addr = InetAddress(0, false, false)) noexcept;
  bool LeaveMulticastGroup(
      const InetAddress& group_addr,
      const InetAddress& iface_addr = InetAddress(0, false, false)) noexcept;

 private:
  int sockfd_;
};

}  // namespace te::net
