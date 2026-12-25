#pragma once

#include "te/net/base/current_thread.h"
#include "te/net/base/noncopyable.h"
#include "te/net/base/timestamp.h"
#include "te/net/callbacks.h"
#include "te/net/timer_id.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

namespace te::net {

class Channel;
class Poller;
class TimerQueue;

// Reactor event loop. At most one EventLoop instance per thread.
class EventLoop : public NonCopyable {
 public:
  using Functor = std::function<void()>;
  using PollerFactory = std::function<std::unique_ptr<Poller>(EventLoop*)>;

  EventLoop();
  // Creates the loop with an injected Poller factory. A null factory falls
  // back to Poller::NewDefaultPoller(this).
  explicit EventLoop(PollerFactory poller_factory);
  ~EventLoop();

  // Loops forever until Quit() is called.
  // Must be called in the same thread as creation of the object.
  void Loop();

  // Executes a single Poll() + event dispatch + pending functor pass.
  // Supports timeout_ms == 0 for hybrid busy-polling loops.
  // Must be called in the same thread as creation of the object.
  void LoopOnce(int timeout_ms);

  // Quits loop. Safe to call from another thread.
  // The caller must ensure the EventLoop outlives concurrent Quit() calls.
  void Quit();

  // Time when Poll() returned, usually meaning data arrival.
  Timestamp PollReturnTime() const noexcept { return poll_return_time_; }

  int64_t Iteration() const noexcept { return iteration_; }

  // Runs callback immediately in the loop thread.
  // Safe to call from other threads.
  void RunInLoop(Functor cb);

  // Queues callback in the loop thread and wakes up Poll() if needed.
  // Safe to call from other threads.
  void QueueInLoop(Functor cb);

  size_t QueueSize() const;

  // Timers.

  // Runs callback at wall-clock time (converted to monotonic delay).
  // Safe to call from other threads.
  TimerId RunAt(Timestamp time, TimerCallback cb);

  // Runs callback after `delay_seconds` (monotonic clock).
  // Safe to call from other threads.
  TimerId RunAfter(double delay_seconds, TimerCallback cb);

  // Runs callback every `interval_seconds` (monotonic clock).
  // Safe to call from other threads.
  TimerId RunEvery(double interval_seconds, TimerCallback cb);

  // Cancels a previously scheduled timer.
  // Safe to call from other threads.
  void Cancel(TimerId timer_id);

  // Internal usage.
  void Wakeup();
  void UpdateChannel(Channel* channel);
  void RemoveChannel(Channel* channel);
  bool HasChannel(Channel* channel);

  void AssertInLoopThread() const {
    if (!IsInLoopThread()) {
      AbortNotInLoopThread();
    }
  }

  bool IsInLoopThread() const noexcept {
    return thread_id_ == current_thread::Tid();
  }

  bool EventHandling() const noexcept { return event_handling_; }
  bool CallingPendingFunctors() const noexcept {
    return calling_pending_functors_.load(std::memory_order_acquire);
  }

  static EventLoop* GetEventLoopOfCurrentThread() noexcept;

 private:
  using ChannelList = std::vector<Channel*>;

  void AbortNotInLoopThread() const;
  void HandleRead();  // Drains wakeup eventfd.
  void DoPendingFunctors();
  void PrintActiveChannels() const;

  std::atomic<bool> looping_;
  std::atomic<bool> quit_;
  bool event_handling_;
  std::atomic<bool> calling_pending_functors_;
  int64_t iteration_;
  const int thread_id_;
  Timestamp poll_return_time_;
  std::unique_ptr<Poller> poller_;
  int wakeup_fd_;
  std::unique_ptr<Channel> wakeup_channel_;
  std::unique_ptr<TimerQueue> timer_queue_;

  ChannelList active_channels_;
  Channel* current_active_channel_;

  mutable std::mutex mutex_;
  std::vector<Functor> pending_functors_;
};

}  // namespace te::net
