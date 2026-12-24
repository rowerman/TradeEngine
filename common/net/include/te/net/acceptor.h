#pragma once

#include "te/net/base/noncopyable.h"
#include "te/net/channel.h"
#include "te/net/inet_address.h"
#include "te/net/socket.h"

#include <functional>

namespace te::net {

class EventLoop;

// Accepts incoming TCP connections on a non-blocking listening socket.
class Acceptor : public NonCopyable {
 public:
  using NewConnectionCallback =
      std::function<void(int sockfd, const InetAddress&)>;

  Acceptor(EventLoop* loop, const InetAddress& listen_addr,
           bool reuse_port = false);
  ~Acceptor();

  void SetNewConnectionCallback(const NewConnectionCallback& cb) {
    new_connection_callback_ = cb;
  }

  // Binds (if not yet bound) and starts listening. Non-fatal on error.
  bool Listen(int* saved_errno = nullptr);

  bool Listening() const noexcept { return listening_; }

  // Returns the actual bound address via getsockname (supports port 0).
  InetAddress LocalAddress() const noexcept;

 private:
  void HandleRead();

  EventLoop* loop_;
  InetAddress listen_addr_;
  int init_errno_;
  Socket accept_socket_;
  Channel accept_channel_;
  NewConnectionCallback new_connection_callback_;
  bool bound_;
  bool listening_;
  bool channel_added_;
  int idle_fd_;
};

}  // namespace te::net
