#include "te/net/event_loop_thread_pool.h"

#include "te/net/base/countdown_latch.h"
#include "te/net/base/logging.h"
#include "te/net/event_loop.h"
#include "te/net/event_loop_thread.h"

#include <utility>

namespace te::net {

namespace {

struct BarrierGuard {
  std::shared_ptr<CountDownLatch> latch;

  explicit BarrierGuard(std::shared_ptr<CountDownLatch> l)
      : latch(std::move(l)) {}
  ~BarrierGuard() {
    if (latch) {
      latch->CountDown();
    }
  }
};

}  // namespace

EventLoopThreadPool::EventLoopThreadPool(EventLoop* base_loop,
                                         const std::string& name_arg)
    : base_loop_(base_loop),
      name_(name_arg),
      started_(false),
      num_threads_(0),
      next_(0) {
  if (base_loop_ == nullptr) {
    LOG_FATAL << "EventLoopThreadPool base_loop is null";
  }
}

EventLoopThreadPool::~EventLoopThreadPool() = default;

void EventLoopThreadPool::Start(const ThreadInitCallback& cb) {
  base_loop_->AssertInLoopThread();
  if (started_) {
    LOG_FATAL << "EventLoopThreadPool::Start() called more than once";
  }
  started_ = true;

  threads_.reserve(static_cast<size_t>(num_threads_));
  loops_.reserve(static_cast<size_t>(num_threads_));

  for (int i = 0; i < num_threads_; ++i) {
    auto thread =
        std::make_unique<EventLoopThread>(cb, name_ + std::to_string(i));
    EventLoop* loop = thread->StartLoop();
    if (loop == nullptr) {
      LOG_FATAL << "EventLoopThreadPool::Start() failed to start worker loop "
                << i;
    }
    loops_.push_back(loop);
    threads_.push_back(std::move(thread));
  }

  if (num_threads_ == 0 && cb) {
    cb(base_loop_);
  }
}

EventLoop* EventLoopThreadPool::GetNextLoop() {
  base_loop_->AssertInLoopThread();
  EventLoop* loop = base_loop_;

  if (!loops_.empty()) {
    loop = loops_[next_];
    ++next_;
    if (next_ >= loops_.size()) {
      next_ = 0;
    }
  }
  return loop;
}

EventLoop* EventLoopThreadPool::GetLoopForHash(size_t hash_code) {
  base_loop_->AssertInLoopThread();
  if (loops_.empty()) {
    return base_loop_;
  }
  return loops_[hash_code % loops_.size()];
}

std::vector<EventLoop*> EventLoopThreadPool::GetAllLoops() {
  base_loop_->AssertInLoopThread();
  if (loops_.empty()) {
    return std::vector<EventLoop*>(1, base_loop_);
  }
  return loops_;
}

bool EventLoopThreadPool::QueueOnWorkerIfRunning(EventLoop* loop,
                                                 std::function<void()> cb) {
  if (!started_ || loop == nullptr || loop == base_loop_) {
    return false;
  }
  for (size_t i = 0; i < loops_.size(); ++i) {
    if (loops_[i] == loop) {
      return threads_[i]->QueueIfRunning(std::move(cb));
    }
  }
  return false;
}

void EventLoopThreadPool::DrainWorkers() {
  if (!started_ || threads_.empty()) {
    return;
  }
  auto latch =
      std::make_shared<CountDownLatch>(static_cast<int>(threads_.size()));
  for (auto& thread : threads_) {
    auto guard = std::make_shared<BarrierGuard>(latch);
    thread->QueueIfRunning([guard]() {});
  }
  latch->Wait();
}

}  // namespace te::net
