#pragma once

#include "te/net/base/noncopyable.h"
#include "te/net/callbacks.h"
#include "te/net/inet_address.h"
#include "te/net/tcp_connection.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

namespace te::net {

class Connector;
class EventLoop;

// Asynchronous TCP client managing a single TcpConnection and optional
// exponential-backoff auto-reconnect via Connector.
class TcpClient : public NonCopyable {
 public:
  TcpClient(EventLoop* loop, const InetAddress& server_addr,
            const std::string& name_arg);
  ~TcpClient();

  void Connect();
  void Disconnect();
  void Stop();

  TcpConnectionPtr Connection() const;

  EventLoop* GetLoop() const noexcept { return loop_; }
  bool Retry() const noexcept { return retry_.load(std::memory_order_acquire); }
  void EnableRetry() noexcept { retry_.store(true, std::memory_order_release); }

  const std::string& Name() const noexcept { return name_; }

  void SetConnectionCallback(ConnectionCallback cb) {
    std::lock_guard<std::mutex> lock(mutex_);
    connection_callback_ = std::move(cb);
  }
  void SetMessageCallback(MessageCallback cb) {
    std::lock_guard<std::mutex> lock(mutex_);
    message_callback_ = std::move(cb);
  }
  void SetWriteCompleteCallback(WriteCompleteCallback cb) {
    std::lock_guard<std::mutex> lock(mutex_);
    write_complete_callback_ = std::move(cb);
  }

 private:
  struct LifetimeGate {
    std::mutex mutex;
    bool alive{true};
  };

  void NewConnection(int sockfd, std::unique_lock<std::mutex> gate_lock);
  void RemoveConnection(const TcpConnectionPtr& conn,
                        std::unique_lock<std::mutex> gate_lock);

  EventLoop* loop_;
  std::shared_ptr<Connector> connector_;
  const std::string name_;

  ConnectionCallback connection_callback_;
  MessageCallback message_callback_;
  WriteCompleteCallback write_complete_callback_;

  std::atomic<bool> retry_{false};
  std::atomic<bool> connect_{true};
  uint64_t next_conn_id_{1};  // Guarded by gate_->mutex.

  mutable std::mutex mutex_;
  TcpConnectionPtr connection_;
  std::shared_ptr<LifetimeGate> gate_;
};

}  // namespace te::net
