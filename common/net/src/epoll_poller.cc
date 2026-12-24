#include "te/net/epoll_poller.h"

#include "te/net/base/logging.h"
#include "te/net/channel.h"

#include <cerrno>
#include <cstdint>
#include <poll.h>
#include <sys/epoll.h>
#include <unistd.h>

namespace te::net {

static_assert(EPOLLIN == POLLIN, "epoll and poll flag mismatch: IN");
static_assert(EPOLLPRI == POLLPRI, "epoll and poll flag mismatch: PRI");
static_assert(EPOLLOUT == POLLOUT, "epoll and poll flag mismatch: OUT");
#ifdef POLLRDHUP
static_assert(EPOLLRDHUP == POLLRDHUP, "epoll and poll flag mismatch: RDHUP");
#endif
static_assert(EPOLLERR == POLLERR, "epoll and poll flag mismatch: ERR");
static_assert(EPOLLHUP == POLLHUP, "epoll and poll flag mismatch: HUP");

namespace {

constexpr int kNew = -1;
constexpr int kAdded = 1;
constexpr int kDeleted = 2;

}  // namespace

EPollPoller::EPollPoller(EventLoop* loop)
    : Poller(loop),
      epollfd_(::epoll_create1(EPOLL_CLOEXEC)),
      events_(kInitEventListSize) {
  if (epollfd_ < 0) {
    LOG_SYSERR << "EPollPoller::EPollPoller() epoll_create1 failed";
  }
}

EPollPoller::~EPollPoller() {
  if (epollfd_ >= 0) {
    ::close(epollfd_);
  }
}

Timestamp EPollPoller::Poll(int timeout_ms, ChannelList* active_channels) {
  if (epollfd_ < 0) {
    LOG_ERROR << "EPollPoller::Poll() invalid epollfd";
    return Timestamp::Now();
  }
  LOG_TRACE << "fd total count " << channels_.size();
  const int num_events = ::epoll_wait(
      epollfd_, events_.data(), static_cast<int>(events_.size()), timeout_ms);
  const int saved_errno = errno;
  const Timestamp now(Timestamp::Now());
  if (num_events > 0) {
    LOG_TRACE << num_events << " events happened";
    FillActiveChannels(num_events, active_channels);
    if (static_cast<size_t>(num_events) == events_.size()) {
      events_.resize(events_.size() * 2);
    }
  } else if (num_events == 0) {
    LOG_TRACE << "nothing happened";
  } else if (saved_errno != EINTR) {
    errno = saved_errno;
    LOG_SYSERR << "EPollPoller::Poll()";
  }
  return now;
}

void EPollPoller::FillActiveChannels(int num_events,
                                     ChannelList* active_channels) const {
  if (active_channels == nullptr) {
    return;
  }
  for (int i = 0; i < num_events; ++i) {
    const auto& ev = events_[static_cast<size_t>(i)];
    auto* channel = static_cast<Channel*>(ev.data.ptr);
    channel->SetRevents(static_cast<int>(ev.events));
    active_channels->push_back(channel);
  }
}

void EPollPoller::UpdateChannel(Channel* channel) {
  AssertInLoopThread();
  if (channel == nullptr) {
    return;
  }
  const int fd = channel->Fd();
  const int index = channel->Index();
  LOG_TRACE << "fd = " << fd << " events = " << channel->Events()
            << " index = " << index;
  if (epollfd_ < 0 || fd < 0) {
    LOG_ERROR << "EPollPoller::UpdateChannel() invalid epollfd=" << epollfd_
              << " or fd=" << fd;
    return;
  }
  if (index == kNew || index == kDeleted) {
    if (index == kNew) {
      if (channels_.find(fd) != channels_.end()) {
        LOG_ERROR << "EPollPoller::UpdateChannel() fd=" << fd
                  << " already in channel map";
        return;
      }
      channels_[fd] = channel;
    } else {
      const auto it = channels_.find(fd);
      if (it == channels_.end() || it->second != channel) {
        LOG_ERROR << "EPollPoller::UpdateChannel() deleted fd=" << fd
                  << " not found or mismatched";
        return;
      }
    }

    if (channel->IsNoneEvent()) {
      channel->SetIndex(kDeleted);
      return;
    }

    if (Update(EPOLL_CTL_ADD, channel)) {
      channel->SetIndex(kAdded);
    } else if (index == kNew) {
      channels_.erase(fd);
    }
  } else if (index == kAdded) {
    const auto it = channels_.find(fd);
    if (it == channels_.end() || it->second != channel) {
      LOG_ERROR << "EPollPoller::UpdateChannel() added fd=" << fd
                << " not found or mismatched";
      return;
    }
    if (channel->IsNoneEvent()) {
      if (Update(EPOLL_CTL_DEL, channel)) {
        channel->SetIndex(kDeleted);
      }
    } else {
      Update(EPOLL_CTL_MOD, channel);
    }
  } else {
    LOG_ERROR << "EPollPoller::UpdateChannel() invalid index=" << index
              << " for fd=" << fd;
  }
}

void EPollPoller::RemoveChannel(Channel* channel) {
  AssertInLoopThread();
  if (channel == nullptr) {
    return;
  }
  const int fd = channel->Fd();
  LOG_TRACE << "fd = " << fd;
  const auto it = channels_.find(fd);
  if (it == channels_.end() || it->second != channel) {
    LOG_ERROR << "EPollPoller::RemoveChannel() fd=" << fd
              << " not found or mismatched";
    return;
  }
  const int index = channel->Index();
  channels_.erase(it);
  if (index == kAdded) {
    Update(EPOLL_CTL_DEL, channel);
  }
  channel->SetIndex(kNew);
}

bool EPollPoller::Update(int operation, Channel* channel) {
  const int fd = channel->Fd();
  if (epollfd_ < 0 || fd < 0) {
    LOG_ERROR << "EPollPoller::Update() invalid epollfd=" << epollfd_
              << " or fd=" << fd;
    return false;
  }
  struct epoll_event event {};
  event.events = static_cast<uint32_t>(channel->Events());
  event.data.ptr = channel;
  LOG_TRACE << "epoll_ctl op = " << OperationToString(operation)
            << " fd = " << fd << " event = { " << channel->EventsToString()
            << " }";
  if (::epoll_ctl(epollfd_, operation, fd, &event) < 0) {
    LOG_SYSERR << "epoll_ctl op =" << OperationToString(operation)
               << " fd =" << fd;
    return false;
  }
  return true;
}

const char* EPollPoller::OperationToString(int op) {
  switch (op) {
    case EPOLL_CTL_ADD:
      return "ADD";
    case EPOLL_CTL_DEL:
      return "DEL";
    case EPOLL_CTL_MOD:
      return "MOD";
    default:
      return "Unknown Operation";
  }
}

}  // namespace te::net
