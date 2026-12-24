#pragma once

#include "te/net/base/noncopyable.h"
#include "te/net/base/timestamp.h"

#include <unordered_map>
#include <vector>

namespace te::net {

class Channel;
class EventLoop;

// Base class for I/O multiplexing backends (epoll, poll).
class Poller : public NonCopyable {
 public:
  using ChannelList = std::vector<Channel*>;

  explicit Poller(EventLoop* loop);
  virtual ~Poller() = default;

  // Polls for I/O events. Must be called in the loop thread.
  virtual Timestamp Poll(int timeout_ms, ChannelList* active_channels) = 0;

  // Changes the interested I/O events. Must be called in the loop thread.
  virtual void UpdateChannel(Channel* channel) = 0;

  // Removes the channel when it is destructed. Must be called in the loop
  // thread.
  virtual void RemoveChannel(Channel* channel) = 0;

  virtual bool HasChannel(Channel* channel) const;

  static Poller* NewDefaultPoller(EventLoop* loop);

  void AssertInLoopThread() const;

 protected:
  using ChannelMap = std::unordered_map<int, Channel*>;
  ChannelMap channels_;

 private:
  EventLoop* owner_loop_;
};

}  // namespace te::net
