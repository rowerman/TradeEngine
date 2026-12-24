#pragma once

#include "te/net/base/noncopyable.h"
#include "te/net/inet_address.h"
#include "te/net/timer_id.h"

#include <atomic>
#include <functional>
#include <memory>

namespace te::net {

class Channel;
class EventLoop;

// Asynchronous non-blocking TCP connector with exponential backoff retry.
// Must be managed by std::shared_ptr.
class Connector : public NonCopyable,
                  public std::enable_shared_from_this<Connector> {
 public:
  using NewConnectionCallback = std::function<void(int sockfd)>;

  static constexpr int kMaxRetryDelayMs = 30 * 1000;
  static constexpr int kInitRetryDelayMs = 500;

  Connector(EventLoop* loop, const InetAddress& server_addr);
  ~Connector();

  void SetNewConnectionCallback(const NewConnectionCallback& cb) {
    new_connection_callback_ = cb;
  }

  // Thread-safe. Starts connecting on loop_'s thread.
  void Start();
  // Must be called in loop_'s thread. Resets backoff and reconnects.
  void Restart();
  // Thread-safe. Stops connecting and cancels any pending retry timer.
  void Stop();

  const InetAddress& ServerAddress() const noexcept { return server_addr_; }

 private:
  enum States {
    kDisconnected,
    kConnecting,
    kConnected,
  };

  void StartInLoop();
  void StopInLoop();
  void Connect();
  void Connecting(int sockfd);
  void HandleWrite();
  void HandleError();
  void Retry(int sockfd);
  int RemoveAndResetChannel();
  void CancelRetryTimer();

  EventLoop* loop_;
  InetAddress server_addr_;
  std::atomic<bool> connect_{false};
  std::atomic<States> state_{kDisconnected};
  std::unique_ptr<Channel> channel_;
  NewConnectionCallback new_connection_callback_;
  int retry_delay_ms_{kInitRetryDelayMs};  // Loop-thread only.
  TimerId retry_timer_id_;                 // Loop-thread only.
};

}  // namespace te::net
