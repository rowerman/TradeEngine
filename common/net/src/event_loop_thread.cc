#include "te/net/event_loop_thread.h"

#include "te/net/base/logging.h"
#include "te/net/event_loop.h"

namespace te::net {

namespace {

struct LoopResetGuard {
  std::mutex* mutex;
  EventLoop** loop_ptr;

  ~LoopResetGuard() {
    std::lock_guard<std::mutex> lock(*mutex);
    *loop_ptr = nullptr;
  }
};

}  // namespace

EventLoopThread::EventLoopThread(const ThreadInitCallback& cb,
                                 const std::string& name)
    : loop_(nullptr),
      exiting_(false),
      init_done_(false),
      thread_([this]() { ThreadFunc(); }, name),
      mutex_(),
      cond_(),
      callback_(cb) {}

EventLoopThread::~EventLoopThread() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    exiting_ = true;
    // Holding mutex_ while calling Quit() prevents ThreadFunc() from leaving
    // scope and destroying `loop` (and its wakeup_fd_) concurrently.
    if (loop_ != nullptr) {
      loop_->Quit();
    }
  }
  thread_.Join();
}

EventLoop* EventLoopThread::StartLoop() {
  if (thread_.Started()) {
    LOG_FATAL << "EventLoopThread::StartLoop() called more than once";
  }

  thread_.Start();

  EventLoop* loop = nullptr;
  {
    std::unique_lock<std::mutex> lock(mutex_);
    // Wait on a monotonic flag so StartLoop() cannot hang if the worker loop
    // already exited and cleared loop_ before StartLoop() acquired mutex_.
    cond_.wait(lock, [this]() { return init_done_; });
    loop = loop_;
  }
  return loop;
}

bool EventLoopThread::QueueIfRunning(std::function<void()> cb) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (loop_ == nullptr || exiting_) {
    return false;
  }
  loop_->QueueInLoop(std::move(cb));
  return true;
}

void EventLoopThread::ThreadFunc() {
  EventLoop loop;

  bool init_ok = false;
  try {
    if (callback_) {
      callback_(&loop);
    }
    init_ok = true;
  } catch (const std::exception& ex) {
    LOG_ERROR << "EventLoopThread init callback threw exception: " << ex.what();
  } catch (...) {
    LOG_ERROR << "EventLoopThread init callback threw unknown exception";
  }

  if (!init_ok) {
    std::lock_guard<std::mutex> lock(mutex_);
    init_done_ = true;
    cond_.notify_one();
    return;
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (exiting_) {
      init_done_ = true;
      cond_.notify_one();
      return;
    }
    loop_ = &loop;
    init_done_ = true;
    cond_.notify_one();
  }

  LoopResetGuard reset_guard{&mutex_, &loop_};
  loop.Loop();
}

}  // namespace te::net
