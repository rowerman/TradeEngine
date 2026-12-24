#include "te/net/poll_poller.h"

#include "te/net/base/logging.h"
#include "te/net/channel.h"

#include <algorithm>
#include <cerrno>
#include <poll.h>

namespace te::net {

PollPoller::PollPoller(EventLoop* loop) : Poller(loop) {}

Timestamp PollPoller::Poll(int timeout_ms, ChannelList* active_channels) {
  struct pollfd* fds = pollfds_.empty() ? nullptr : pollfds_.data();
  const int num_events =
      ::poll(fds, static_cast<nfds_t>(pollfds_.size()), timeout_ms);
  const int saved_errno = errno;
  const Timestamp now(Timestamp::Now());
  if (num_events > 0) {
    LOG_TRACE << num_events << " events happened";
    FillActiveChannels(num_events, active_channels);
  } else if (num_events == 0) {
    LOG_TRACE << "nothing happened";
  } else if (saved_errno != EINTR) {
    errno = saved_errno;
    LOG_SYSERR << "PollPoller::Poll()";
  }
  return now;
}

void PollPoller::FillActiveChannels(int num_events,
                                    ChannelList* active_channels) const {
  if (active_channels == nullptr) {
    return;
  }
  for (auto pfd = pollfds_.begin(); pfd != pollfds_.end() && num_events > 0;
       ++pfd) {
    if (pfd->revents > 0) {
      --num_events;
      const auto ch = channels_.find(pfd->fd);
      if (ch == channels_.end()) {
        LOG_ERROR << "PollPoller::FillActiveChannels() fd=" << pfd->fd
                  << " not found in channel map";
        continue;
      }
      Channel* channel = ch->second;
      channel->SetRevents(pfd->revents);
      active_channels->push_back(channel);
    }
  }
}

void PollPoller::UpdateChannel(Channel* channel) {
  AssertInLoopThread();
  if (channel == nullptr) {
    return;
  }
  const int fd = channel->Fd();
  LOG_TRACE << "fd = " << fd << " events = " << channel->Events();
  if (fd < 0) {
    LOG_ERROR << "PollPoller::UpdateChannel() invalid fd=" << fd;
    return;
  }
  if (channel->Index() < 0) {
    // A new channel: append to pollfds_.
    if (channels_.find(fd) != channels_.end()) {
      LOG_ERROR << "PollPoller::UpdateChannel() fd=" << fd
                << " already in channel map";
      return;
    }
    struct pollfd pfd {};
    pfd.fd = channel->IsNoneEvent() ? (-fd - 1) : fd;
    pfd.events = static_cast<short>(channel->Events());
    pfd.revents = 0;
    pollfds_.push_back(pfd);
    const int idx = static_cast<int>(pollfds_.size()) - 1;
    channel->SetIndex(idx);
    channels_[fd] = channel;
  } else {
    // Update an existing channel.
    const auto it = channels_.find(fd);
    if (it == channels_.end() || it->second != channel) {
      LOG_ERROR << "PollPoller::UpdateChannel() fd=" << fd
                << " not found or mismatched";
      return;
    }
    const int idx = channel->Index();
    if (idx < 0 || static_cast<size_t>(idx) >= pollfds_.size()) {
      LOG_ERROR << "PollPoller::UpdateChannel() invalid index=" << idx
                << " for fd=" << fd;
      return;
    }
    struct pollfd& pfd = pollfds_[static_cast<size_t>(idx)];
    pfd.fd = channel->IsNoneEvent() ? (-fd - 1) : fd;
    pfd.events = static_cast<short>(channel->Events());
    pfd.revents = 0;
  }
}

void PollPoller::RemoveChannel(Channel* channel) {
  AssertInLoopThread();
  if (channel == nullptr) {
    return;
  }
  const int fd = channel->Fd();
  LOG_TRACE << "fd = " << fd;
  const auto it = channels_.find(fd);
  if (it == channels_.end() || it->second != channel) {
    LOG_ERROR << "PollPoller::RemoveChannel() fd=" << fd
              << " not found or mismatched";
    return;
  }
  const int idx = channel->Index();
  if (idx < 0 || static_cast<size_t>(idx) >= pollfds_.size()) {
    LOG_ERROR << "PollPoller::RemoveChannel() invalid index=" << idx
              << " for fd=" << fd;
    return;
  }
  channels_.erase(it);
  if (static_cast<size_t>(idx) == pollfds_.size() - 1) {
    pollfds_.pop_back();
  } else {
    int channel_at_end = pollfds_.back().fd;
    std::iter_swap(pollfds_.begin() + idx, pollfds_.end() - 1);
    if (channel_at_end < 0) {
      channel_at_end = -(channel_at_end + 1);
    }
    const auto end_it = channels_.find(channel_at_end);
    if (end_it != channels_.end()) {
      end_it->second->SetIndex(idx);
    } else {
      LOG_ERROR << "PollPoller::RemoveChannel() swapped fd=" << channel_at_end
                << " not found in channel map";
    }
    pollfds_.pop_back();
  }
  channel->SetIndex(-1);
}

}  // namespace te::net
