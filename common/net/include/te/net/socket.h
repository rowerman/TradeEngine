#pragma once

#include "te/net/base/noncopyable.h"
#include "te/net/inet_address.h"

#include <sys/socket.h>

namespace te::net {

class Socket : public NonCopyable {
 public:
  explicit Socket(int sockfd) noexcept : sockfd_(sockfd) {}
  Socket(Socket&& other) noexcept;
  Socket& operator=(Socket&& other) noexcept;
  ~Socket();

  int Fd() const noexcept { return sockfd_; }
  bool Valid() const noexcept { return sockfd_ >= 0; }

  bool BindAddress(const InetAddress& local_addr, int* saved_errno = nullptr);
  bool Listen(int backlog = SOMAXCONN, int* saved_errno = nullptr);
  int Accept(InetAddress* peer_addr, int* saved_errno = nullptr);

  void ShutdownWrite();

  bool SetTcpNoDelay(bool on);
  bool SetReuseAddr(bool on);
  bool SetReusePort(bool on);
  bool SetKeepAlive(bool on);
  bool SetRcvBuf(int bytes);
  bool SetSndBuf(int bytes);

  InetAddress LocalAddress() const;
  InetAddress PeerAddress() const;

 private:
  int sockfd_;
};

}  // namespace te::net
