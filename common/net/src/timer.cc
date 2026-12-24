#include "te/net/timer.h"

namespace te::net {

std::atomic<int64_t> Timer::s_num_created_{0};

void Timer::Restart(TimePoint now) {
  if (repeat_) {
    expiration_ = SafeAddSeconds(now, interval_);
  } else {
    expiration_ = TimePoint{};
  }
}

}  // namespace te::net
