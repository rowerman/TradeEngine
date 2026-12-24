#pragma once

#include "te/net/base/noncopyable.h"
#include "te/net/callbacks.h"
#include "te/net/channel.h"
#include "te/net/timer.h"

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <utility>
#include <vector>

namespace te::net {

class EventLoop;
class TimerId;

// A best-efforts timer queue backed by timerfd(CLOCK_MONOTONIC).
// Strictly operates in the std::chrono::steady_clock domain.
// It is not guaranteed that the callback will be invoked on time.
class TimerQueue : public NonCopyable {
 public:
  using TimePoint = Timer::TimePoint;

  explicit TimerQueue(EventLoop* loop);
  ~TimerQueue();

  // Schedules the callback to be run at given monotonic time_point.
  // Repeats every `interval` seconds if `interval > 0.0`.
  // Must be thread safe. Usually called from other threads.
  TimerId AddTimer(TimerCallback cb, TimePoint when, double interval);

  // Cancels a previously scheduled timer.
  // Must be thread safe. Usually called from other threads.
  void Cancel(TimerId timer_id);

 private:
  using Entry = std::pair<TimePoint, Timer*>;
  using TimerList = std::set<Entry>;
  using ActiveTimer = std::pair<Timer*, int64_t>;
  using ActiveTimerSet = std::map<ActiveTimer, std::unique_ptr<Timer>>;

  void AddTimerInLoop(std::unique_ptr<Timer> timer);
  void CancelInLoop(TimerId timer_id);

  // Called when timerfd alarms.
  void HandleRead();

  // Moves out all expired timers.
  std::vector<std::unique_ptr<Timer>> GetExpired(TimePoint now);

  void Reset(std::vector<std::unique_ptr<Timer>> expired, TimePoint now);
  bool Insert(std::unique_ptr<Timer> timer);

  EventLoop* loop_;
  const int timerfd_;
  Channel timerfd_channel_;

  // Timer list sorted by monotonic expiration.
  TimerList timers_;

  // For cancel() and ownership.
  ActiveTimerSet active_timers_;
  bool calling_expired_timers_;
  std::set<ActiveTimer> canceling_timers_;
};

}  // namespace te::net
