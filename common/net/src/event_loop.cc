#include "te/net/event_loop.h"

#include "te/net/base/logging.h"
#include "te/net/channel.h"
#include "te/net/poller.h"
#include "te/net/timer.h"
#include "te/net/timer_queue.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <sys/eventfd.h>
#include <unistd.h>
#include <utility>

namespace te::net {

namespace {

thread_local EventLoop* t_loop_in_this_thread = nullptr;

constexpr int kPollTimeMs = 10000;

int CreateEventfd() {
  const int evtfd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (evtfd < 0) {
    LOG_SYSFATAL << "Failed in eventfd";
  }
  return evtfd;
}

class IgnoreSigPipe {
 public:
  IgnoreSigPipe() { ::signal(SIGPIPE, SIG_IGN); }
};

IgnoreSigPipe g_ignore_sigpipe;

class AtomicBoolGuard {
 public:
  explicit AtomicBoolGuard(std::atomic<bool>* flag) noexcept : flag_(flag) {
    flag_->store(true, std::memory_order_release);
  }
  ~AtomicBoolGuard() { flag_->store(false, std::memory_order_release); }

  AtomicBoolGuard(const AtomicBoolGuard&) = delete;
  AtomicBoolGuard& operator=(const AtomicBoolGuard&) = delete;

 private:
  std::atomic<bool>* flag_;
};

class ActiveDispatchGuard {
 public:
  ActiveDispatchGuard(bool* event_handling,
                      Channel** current_active_channel) noexcept
      : event_handling_(event_handling),
        current_active_channel_(current_active_channel) {
    *event_handling_ = true;
  }
  ~ActiveDispatchGuard() {
    *current_active_channel_ = nullptr;
    *event_handling_ = false;
  }

  ActiveDispatchGuard(const ActiveDispatchGuard&) = delete;
  ActiveDispatchGuard& operator=(const ActiveDispatchGuard&) = delete;

 private:
  bool* event_handling_;
  Channel** current_active_channel_;
};

}  // namespace

EventLoop* EventLoop::GetEventLoopOfCurrentThread() noexcept {
  return t_loop_in_this_thread;
}

EventLoop::EventLoop() : EventLoop(PollerFactory{}) {}

EventLoop::EventLoop(PollerFactory poller_factory)
    : looping_(false),
      quit_(false),
      event_handling_(false),
      calling_pending_functors_(false),
      iteration_(0),
      thread_id_(current_thread::Tid()),
      poller_(poller_factory
                  ? poller_factory(this)
                  : std::unique_ptr<Poller>(Poller::NewDefaultPoller(this))),
      wakeup_fd_(CreateEventfd()),
      wakeup_channel_(new Channel(this, wakeup_fd_)),
      current_active_channel_(nullptr) {
  LOG_DEBUG << "EventLoop created " << this << " in thread " << thread_id_;
  if (!poller_) {
    LOG_FATAL << "PollerFactory returned null";
  }
  if (t_loop_in_this_thread != nullptr) {
    LOG_FATAL << "Another EventLoop " << t_loop_in_this_thread
              << " exists in this thread " << thread_id_;
  } else {
    t_loop_in_this_thread = this;
  }
  wakeup_channel_->SetReadCallback([this](Timestamp) { HandleRead(); });
  wakeup_channel_->EnableReading();
  timer_queue_ = std::make_unique<TimerQueue>(this);
}

EventLoop::~EventLoop() {
  LOG_DEBUG << "EventLoop " << this << " of thread " << thread_id_
            << " destructs in thread " << current_thread::Tid();
  if (looping_.load(std::memory_order_acquire)) {
    LOG_ERROR << "EventLoop " << this << " destroyed while looping";
  }
  timer_queue_.reset();
  wakeup_channel_->DisableAll();
  wakeup_channel_->Remove();
  if (wakeup_fd_ >= 0) {
    ::close(wakeup_fd_);
  }
  t_loop_in_this_thread = nullptr;
}

void EventLoop::Loop() {
  if (looping_.load(std::memory_order_acquire)) {
    LOG_FATAL << "EventLoop " << this << " is already looping";
  }
  AssertInLoopThread();
  AtomicBoolGuard looping_guard(&looping_);

  LOG_TRACE << "EventLoop " << this << " start looping";
  while (!quit_.load(std::memory_order_acquire)) {
    LoopOnce(kPollTimeMs);
  }
  LOG_TRACE << "EventLoop " << this << " stop looping";
}

void EventLoop::LoopOnce(int timeout_ms) {
  AssertInLoopThread();
  active_channels_.clear();
  poll_return_time_ = poller_->Poll(timeout_ms, &active_channels_);
  ++iteration_;
  if (GetLogLevel() <= Logger::kTrace) {
    PrintActiveChannels();
  }
  {
    ActiveDispatchGuard guard(&event_handling_, &current_active_channel_);
    for (Channel* channel : active_channels_) {
      current_active_channel_ = channel;
      current_active_channel_->HandleEvent(poll_return_time_);
    }
  }
  DoPendingFunctors();
}

void EventLoop::Quit() {
  quit_.store(true, std::memory_order_release);
  if (!IsInLoopThread()) {
    Wakeup();
  }
}

void EventLoop::RunInLoop(Functor cb) {
  if (IsInLoopThread()) {
    if (cb) {
      cb();
    }
  } else {
    QueueInLoop(std::move(cb));
  }
}

void EventLoop::QueueInLoop(Functor cb) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    pending_functors_.push_back(std::move(cb));
  }

  if (!IsInLoopThread() ||
      calling_pending_functors_.load(std::memory_order_acquire)) {
    Wakeup();
  }
}

size_t EventLoop::QueueSize() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return pending_functors_.size();
}

TimerId EventLoop::RunAt(Timestamp time, TimerCallback cb) {
  const double delay = TimeDifference(time, Timestamp::Now());
  return RunAfter(delay, std::move(cb));
}

TimerId EventLoop::RunAfter(double delay_seconds, TimerCallback cb) {
  const auto now = std::chrono::steady_clock::now();
  return timer_queue_->AddTimer(
      std::move(cb), SafeAddSeconds(now, delay_seconds), 0.0);
}

TimerId EventLoop::RunEvery(double interval_seconds, TimerCallback cb) {
  const auto now = std::chrono::steady_clock::now();
  return timer_queue_->AddTimer(
      std::move(cb), SafeAddSeconds(now, interval_seconds), interval_seconds);
}

void EventLoop::Cancel(TimerId timer_id) { timer_queue_->Cancel(timer_id); }

void EventLoop::Wakeup() {
  uint64_t one = 1;
  ssize_t n = 0;
  do {
    n = ::write(wakeup_fd_, &one, sizeof(one));
  } while (n < 0 && errno == EINTR);
  if (n != sizeof(one)) {
    if (n < 0 && errno == EAGAIN) {
      // Eventfd counter is saturated/non-zero; wakeup is already pending.
      return;
    }
    LOG_SYSERR << "EventLoop::Wakeup() writes " << n
               << " bytes instead of 8";
  }
}

void EventLoop::UpdateChannel(Channel* channel) {
  if (channel == nullptr || channel->OwnerLoop() != this) {
    LOG_FATAL << "EventLoop::UpdateChannel() invalid channel or owner loop";
  }
  AssertInLoopThread();
  poller_->UpdateChannel(channel);
}

void EventLoop::RemoveChannel(Channel* channel) {
  if (channel == nullptr || channel->OwnerLoop() != this) {
    LOG_FATAL << "EventLoop::RemoveChannel() invalid channel or owner loop";
  }
  AssertInLoopThread();
  if (event_handling_) {
    const bool is_current = (current_active_channel_ == channel);
    const bool in_active =
        std::find(active_channels_.begin(), active_channels_.end(), channel) !=
        active_channels_.end();
    if (!is_current && in_active) {
      LOG_FATAL << "EventLoop::RemoveChannel() cannot remove another active "
                   "channel while handling events";
    }
  }
  poller_->RemoveChannel(channel);
}

bool EventLoop::HasChannel(Channel* channel) {
  if (channel == nullptr || channel->OwnerLoop() != this) {
    LOG_FATAL << "EventLoop::HasChannel() invalid channel or owner loop";
  }
  AssertInLoopThread();
  return poller_->HasChannel(channel);
}

void EventLoop::AbortNotInLoopThread() const {
  LOG_FATAL << "EventLoop::AbortNotInLoopThread - EventLoop " << this
            << " was created in thread_id_ = " << thread_id_
            << ", current thread id = " << current_thread::Tid();
}

void EventLoop::HandleRead() {
  uint64_t one = 0;
  ssize_t n = 0;
  do {
    n = ::read(wakeup_fd_, &one, sizeof(one));
  } while (n < 0 && errno == EINTR);
  if (n != sizeof(one)) {
    if (n < 0 && errno == EAGAIN) {
      return;
    }
    LOG_SYSERR << "EventLoop::HandleRead() reads " << n
               << " bytes instead of 8";
  }
}

void EventLoop::DoPendingFunctors() {
  std::vector<Functor> functors;
  AtomicBoolGuard calling_guard(&calling_pending_functors_);

  {
    std::lock_guard<std::mutex> lock(mutex_);
    functors.swap(pending_functors_);
  }

  for (const Functor& functor : functors) {
    if (functor) {
      functor();
    }
  }
}

void EventLoop::PrintActiveChannels() const {
  for (const Channel* channel : active_channels_) {
    LOG_TRACE << "{" << channel->ReventsToString() << "} ";
  }
}

}  // namespace te::net
