#include "raftproxy/coro/event_loop_executor.h"

#include <stdexcept>
#include <utility>

#include "raftkv/net/event_loop.h"

namespace raftproxy {

EventLoopExecutor::EventLoopExecutor(raftkv::EventLoop* loop) : loop_(loop) {
  if (loop_ == nullptr) {
    throw std::invalid_argument("EventLoop must not be null");
  }
}

void EventLoopExecutor::Post(std::function<void()> task) {
  if (!task) {
    return;
  }
  loop_->QueueInLoop(std::move(task));
}

void EventLoopExecutor::Resume(std::coroutine_handle<> h) {
  if (!h || h == std::noop_coroutine() || h.done()) {
    return;
  }
  Post([h]() mutable {
    if (h && !h.done()) {
      h.resume();
    }
  });
}

bool EventLoopExecutor::IsInExecutorThread() const noexcept {
  return loop_->IsInLoopThread();
}

}  // namespace raftproxy
