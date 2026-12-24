#pragma once

#include "te/net/base/noncopyable.h"
#include "te/net/base/timestamp.h"
#include "te/net/callbacks.h"

#include <functional>
#include <memory>
#include <string>
#include <utility>

namespace te::net {

class EventLoop;

// A selectable I/O channel associated with a single file descriptor.
// Does not own the file descriptor.
class Channel : public NonCopyable {
 public:
  using UpdateHandler = std::function<void(Channel*)>;
  using RemoveHandler = std::function<void(Channel*)>;

  explicit Channel(EventLoop* loop, int fd);
  ~Channel();

  void HandleEvent(Timestamp receive_time);

  void SetReadCallback(ReadEventCallback cb) { read_callback_ = std::move(cb); }
  void SetWriteCallback(EventCallback cb) { write_callback_ = std::move(cb); }
  void SetCloseCallback(EventCallback cb) { close_callback_ = std::move(cb); }
  void SetErrorCallback(EventCallback cb) { error_callback_ = std::move(cb); }

  // Optional seams used only when loop_ is nullptr (e.g., standalone Poller tests).
  void SetUpdateHandler(UpdateHandler cb) { update_handler_ = std::move(cb); }
  void SetRemoveHandler(RemoveHandler cb) { remove_handler_ = std::move(cb); }

  // Tie this channel to an owner object managed by shared_ptr to prevent the
  // owner from being destroyed inside HandleEvent().
  void Tie(const std::shared_ptr<void>& obj);

  int Fd() const noexcept { return fd_; }
  int Events() const noexcept { return events_; }
  void SetRevents(int revt) noexcept { revents_ = revt; }
  bool IsNoneEvent() const noexcept { return events_ == kNoneEvent; }

  void EnableReading() {
    events_ |= kReadEvent;
    Update();
  }
  void DisableReading() {
    events_ &= ~kReadEvent;
    Update();
  }
  void EnableWriting() {
    events_ |= kWriteEvent;
    Update();
  }
  void DisableWriting() {
    events_ &= ~kWriteEvent;
    Update();
  }
  void DisableAll() {
    events_ = kNoneEvent;
    Update();
  }
  bool IsWriting() const noexcept { return (events_ & kWriteEvent) != 0; }
  bool IsReading() const noexcept { return (events_ & kReadEvent) != 0; }

  // For Poller use.
  int Index() const noexcept { return index_; }
  void SetIndex(int idx) noexcept { index_ = idx; }

  // For debugging.
  std::string EventsToString() const;
  std::string ReventsToString() const;

  void DoNotLogHup() noexcept { log_hup_ = false; }

  EventLoop* OwnerLoop() const noexcept { return loop_; }
  void Remove();

 private:
  void Update();
  void HandleEventWithGuard(Timestamp receive_time);

  static const int kNoneEvent;
  static const int kReadEvent;
  static const int kWriteEvent;

  EventLoop* loop_;
  const int fd_;
  int events_;
  int revents_;
  int index_;
  bool log_hup_;

  std::weak_ptr<void> tie_;
  bool tied_;
  bool event_handling_;
  bool added_to_loop_;

  ReadEventCallback read_callback_;
  EventCallback write_callback_;
  EventCallback close_callback_;
  EventCallback error_callback_;

  UpdateHandler update_handler_;
  RemoveHandler remove_handler_;
};

}  // namespace te::net
