#include "te/net/poller.h"

#include "te/net/channel.h"
#include "te/net/epoll_poller.h"
#include "te/net/event_loop.h"
#include "te/net/poll_poller.h"

#include <cstdlib>

namespace te::net {

Poller::Poller(EventLoop* loop) : owner_loop_(loop) {}

bool Poller::HasChannel(Channel* channel) const {
  AssertInLoopThread();
  if (channel == nullptr) {
    return false;
  }
  const auto it = channels_.find(channel->Fd());
  return it != channels_.end() && it->second == channel;
}

void Poller::AssertInLoopThread() const {
  if (owner_loop_ != nullptr) {
    owner_loop_->AssertInLoopThread();
  }
}

Poller* Poller::NewDefaultPoller(EventLoop* loop) {
  if (::getenv("TE_NET_USE_POLL") != nullptr) {
    return new PollPoller(loop);
  }
  return new EPollPoller(loop);
}

}  // namespace te::net
