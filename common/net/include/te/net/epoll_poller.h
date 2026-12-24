#pragma once

#include "te/net/poller.h"

#include <sys/epoll.h>
#include <vector>

namespace te::net {

// I/O multiplexing backend implemented with Linux epoll(7) in level-triggered
// mode.
class EPollPoller : public Poller {
 public:
  explicit EPollPoller(EventLoop* loop);
  ~EPollPoller() override;

  Timestamp Poll(int timeout_ms, ChannelList* active_channels) override;
  void UpdateChannel(Channel* channel) override;
  void RemoveChannel(Channel* channel) override;

 private:
  static constexpr int kInitEventListSize = 16;

  static const char* OperationToString(int op);

  void FillActiveChannels(int num_events, ChannelList* active_channels) const;
  bool Update(int operation, Channel* channel);

  using EventList = std::vector<struct epoll_event>;

  int epollfd_;
  EventList events_;
};

}  // namespace te::net
