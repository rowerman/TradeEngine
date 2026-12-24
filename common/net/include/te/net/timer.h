#pragma once

#include "te/net/base/noncopyable.h"
#include "te/net/callbacks.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <utility>

namespace te::net {

// Internal class for timer events, driven strictly by steady_clock.
class Timer : public NonCopyable {
 public:
  using TimePoint = std::chrono::steady_clock::time_point;

  Timer(TimerCallback cb, TimePoint when, double interval)
      : callback_(std::move(cb)),
        expiration_(when),
        interval_(interval),
        repeat_(interval > 0.0),
        sequence_(s_num_created_.fetch_add(1, std::memory_order_relaxed) + 1) {}

  void Run() const {
    if (callback_) {
      callback_();
    }
  }

  TimePoint Expiration() const noexcept { return expiration_; }
  bool Repeat() const noexcept { return repeat_; }
  int64_t Sequence() const noexcept { return sequence_; }

  void Restart(TimePoint now);

  static int64_t NumCreated() noexcept {
    return s_num_created_.load(std::memory_order_relaxed);
  }

 private:
  const TimerCallback callback_;
  TimePoint expiration_;
  const double interval_;
  const bool repeat_;
  const int64_t sequence_;

  static std::atomic<int64_t> s_num_created_;
};

// Adds `seconds` to a monotonic TimePoint without signed/float overflow UB.
// Non-positive and NaN values return `base`. +Inf and huge values saturate.
inline Timer::TimePoint SafeAddSeconds(Timer::TimePoint base,
                                       double seconds) noexcept {
  if (!(seconds > 0.0)) {
    return base;
  }
  constexpr auto kMaxDuration = std::chrono::steady_clock::duration::max();
  const auto max_delta = base > Timer::TimePoint{}
                             ? (Timer::TimePoint::max() - base)
                             : kMaxDuration;
  const double max_seconds =
      std::chrono::duration<double>(max_delta).count();
  // Guard against double rounding at the upper boundary of int64_t.
  if (!std::isfinite(seconds) || seconds >= max_seconds * 0.5) {
    return base > Timer::TimePoint{} ? Timer::TimePoint::max()
                                     : (base + kMaxDuration);
  }
  const auto delta =
      std::chrono::duration_cast<std::chrono::steady_clock::duration>(
          std::chrono::duration<double>(seconds));
  if (delta >= max_delta) {
    return base + max_delta;
  }
  return base + delta;
}

}  // namespace te::net
