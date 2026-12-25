#pragma once

#include "te/net/base/noncopyable.h"
#include "te/net/base/timestamp.h"
#include "te/net/buffer.h"
#include "te/net/callbacks.h"
#include "te/net/inet_address.h"

#include <any>
#include <atomic>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace te::net {

class Channel;
class EventLoop;
class Socket;

// Represents an established TCP connection managed on a single EventLoop.
// Thread-safe for state queries and cross-thread Send/Shutdown/ForceClose/
// StartRead/StopRead calls. Must be managed by std::shared_ptr.
class TcpConnection : public NonCopyable,
                      public std::enable_shared_from_this<TcpConnection> {
 public:
  enum StateE {
    kDisconnected,
    kConnecting,
    kConnected,
    kDisconnecting,
  };

  TcpConnection(EventLoop* loop, const std::string& name, int sockfd,
                const InetAddress& local_addr, const InetAddress& peer_addr);
  ~TcpConnection();

  EventLoop* GetLoop() const noexcept { return loop_; }
  const std::string& Name() const noexcept { return name_; }
  const InetAddress& LocalAddress() const noexcept { return local_addr_; }
  const InetAddress& PeerAddress() const noexcept { return peer_addr_; }

  bool Connected() const noexcept {
    return state_.load(std::memory_order_acquire) == kConnected;
  }
  bool Disconnected() const noexcept {
    return state_.load(std::memory_order_acquire) == kDisconnected;
  }
  bool IsReading() const noexcept {
    return reading_.load(std::memory_order_acquire);
  }

  void SetTcpNoDelay(bool on);

  void SetContext(std::any context) { context_ = std::move(context); }
  const std::any& GetContext() const noexcept { return context_; }
  std::any* GetMutableContext() noexcept { return &context_; }

  void SetConnectionCallback(const ConnectionCallback& cb) {
    connection_callback_ = cb;
  }
  void SetMessageCallback(const MessageCallback& cb) {
    message_callback_ = cb;
  }
  void SetWriteCompleteCallback(const WriteCompleteCallback& cb) {
    write_complete_callback_ = cb;
  }
  void SetHighWaterMarkCallback(const HighWaterMarkCallback& cb,
                                size_t high_water_mark) {
    high_water_mark_callback_ = cb;
    high_water_mark_ = high_water_mark;
  }
  void SetCloseCallback(const CloseCallback& cb) { close_callback_ = cb; }

  Buffer* InputBuffer() noexcept { return &input_buffer_; }
  Buffer* OutputBuffer() noexcept { return &output_buffer_; }

  // Thread-safe send methods. Cross-thread calls capture shared_from_this().
  void Send(const void* data, size_t len);
  void Send(std::string_view message);
  // On the loop thread, writes directly and empties `buf`.
  // From another thread, transfers ownership via Buffer::Swap (O(1)).
  void Send(Buffer* buf);

  // Thread-safe half-close (SHUT_WR) after pending output is flushed.
  void Shutdown();

  // Thread-safe immediate close (deferred to loop queue).
  void ForceClose();

  // Thread-safe delayed close using WeakCallback.
  // Note: transitions state to kDisconnecting immediately, so subsequent
  // Send() and Shutdown() calls during the delay window become no-ops.
  void ForceCloseWithDelay(double seconds);

  // Thread-safe read flow control.
  void StartRead();
  void StopRead();

  // Called once on the loop thread when the connection enters kConnected.
  void ConnectEstablished();
  // Called once on the loop thread before the connection is destroyed.
  void ConnectDestroyed();

 private:
  void HandleRead(Timestamp receive_time);
  void HandleWrite();
  void HandleClose();
  void HandleError();

  void SendInLoop(const void* data, size_t len);
  void ShutdownInLoop();
  void ForceCloseInLoop();
  void StartReadInLoop();
  void StopReadInLoop();

  const char* StateToString() const noexcept;

  EventLoop* loop_;
  const std::string name_;
  std::atomic<StateE> state_{kConnecting};
  std::atomic<bool> reading_{true};
  bool shutdown_pending_{false};  // Loop-thread only; preserves Send-before-Shutdown FIFO.

  std::unique_ptr<Socket> socket_;
  std::unique_ptr<Channel> channel_;
  const InetAddress local_addr_;
  const InetAddress peer_addr_;

  ConnectionCallback connection_callback_;
  MessageCallback message_callback_;
  WriteCompleteCallback write_complete_callback_;
  HighWaterMarkCallback high_water_mark_callback_;
  CloseCallback close_callback_;
  size_t high_water_mark_;

  Buffer input_buffer_;
  Buffer output_buffer_;
  std::any context_;
};

}  // namespace te::net
