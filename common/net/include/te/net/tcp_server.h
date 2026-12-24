#pragma once

#include "te/net/base/noncopyable.h"
#include "te/net/callbacks.h"
#include "te/net/inet_address.h"
#include "te/net/tcp_connection.h"

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <string>

namespace te::net {

class Acceptor;
class EventLoop;
class EventLoopThreadPool;

// Multi-threaded TCP server using the main-sub Reactor pattern.
// Accepts incoming connections on the base EventLoop and dispatches each
// connection to a worker EventLoop from EventLoopThreadPool.
class TcpServer : public NonCopyable {
 public:
  enum Option {
    kNoReusePort,
    kReusePort,
  };

  TcpServer(EventLoop* loop, const InetAddress& listen_addr,
            const std::string& name_arg, Option option = kNoReusePort);
  // Must be called on loop_'s thread when Start() has succeeded (or before
  // Start()). Drains ConnectDestroyed() across still-running sub-loops before
  // EventLoopThreadPool shuts down.
  ~TcpServer();

  const std::string& IpPort() const noexcept { return ip_port_; }
  const std::string& Name() const noexcept { return name_; }
  EventLoop* GetLoop() const noexcept { return loop_; }

  // Returns the actual bound address via getsockname (supports port 0
  // discovery after Start()).
  InetAddress LocalAddress() const noexcept;

  std::shared_ptr<EventLoopThreadPool> ThreadPool() const noexcept {
    return thread_pool_;
  }

  // Configures the number of worker IO threads. Must be called before Start().
  //   0: all IO runs on the base loop_ thread.
  //   N > 0: N worker IO threads handle accepted connections round-robin.
  void SetThreadNum(int num_threads);

  void SetThreadInitCallback(const ThreadInitCallback& cb) {
    thread_init_callback_ = cb;
  }
  void SetConnectionCallback(const ConnectionCallback& cb) {
    connection_callback_ = cb;
  }
  void SetMessageCallback(const MessageCallback& cb) {
    message_callback_ = cb;
  }
  void SetWriteCompleteCallback(const WriteCompleteCallback& cb) {
    write_complete_callback_ = cb;
  }

  // Starts listening and spawns worker IO threads. Non-fatal on error.
  // Idempotent if already started (returns true).
  // If called from a thread other than loop_, loop_ must already be running.
  bool Start(int* saved_errno = nullptr);

 private:
  void NewConnection(int sockfd, const InetAddress& peer_addr);
  void RemoveConnectionInLoop(const TcpConnectionPtr& conn);

  using ConnectionMap = std::map<std::string, TcpConnectionPtr>;

  EventLoop* loop_;
  const std::string ip_port_;
  const std::string name_;
  std::unique_ptr<Acceptor> acceptor_;
  std::shared_ptr<EventLoopThreadPool> thread_pool_;

  ConnectionCallback connection_callback_;
  MessageCallback message_callback_;
  WriteCompleteCallback write_complete_callback_;
  ThreadInitCallback thread_init_callback_;

  std::atomic<int> started_{0};
  uint64_t next_conn_id_{1};
  ConnectionMap connections_;
  std::shared_ptr<std::atomic<bool>> alive_;
};

}  // namespace te::net
