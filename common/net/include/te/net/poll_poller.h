#pragma once

#include "te/net/poller.h"

#include <poll.h>
#include <vector>

namespace te::net {

// I/O multiplexing backend implemented with POSIX poll(2).
class PollPoller : public Poller {
 public:
  explicit PollPoller(EventLoop* loop);
  ~PollPoller() override = default;

  Timestamp Poll(int timeout_ms, ChannelList* active_channels) override;
  void UpdateChannel(Channel* channel) override;
  void RemoveChannel(Channel* channel) override;

 private:
  void FillActiveChannels(int num_events, ChannelList* active_channels) const;

  using PollFdList = std::vector<struct pollfd>;
  PollFdList pollfds_;
};

}  // namespace te::net
