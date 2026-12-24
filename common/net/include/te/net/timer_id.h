#pragma once

#include "te/net/base/copyable.h"

#include <cstdint>

namespace te::net {

class Timer;

// An opaque identifier for canceling a Timer.
class TimerId : public Copyable {
 public:
  TimerId() noexcept : timer_(nullptr), sequence_(0) {}

  TimerId(Timer* timer, int64_t seq) noexcept
      : timer_(timer), sequence_(seq) {}

  bool Valid() const noexcept { return timer_ != nullptr; }

  friend class TimerQueue;

 private:
  Timer* timer_;
  int64_t sequence_;
};

}  // namespace te::net
