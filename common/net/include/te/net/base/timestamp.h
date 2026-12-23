#pragma once

#include "te/net/base/copyable.h"

#include <cmath>
#include <cstdint>
#include <ctime>
#include <string>
#include <utility>

namespace te::net {

class Timestamp : public Copyable {
 public:
  static constexpr int64_t kMicroSecondsPerSecond = 1000 * 1000;

  constexpr Timestamp() noexcept : micro_seconds_since_epoch_(0) {}
  constexpr explicit Timestamp(int64_t micro_seconds_since_epoch) noexcept
      : micro_seconds_since_epoch_(micro_seconds_since_epoch) {}

  void Swap(Timestamp& that) noexcept {
    std::swap(micro_seconds_since_epoch_, that.micro_seconds_since_epoch_);
  }

  std::string ToString() const;
  std::string ToFormattedString(bool show_microseconds = true) const;

  constexpr bool Valid() const noexcept {
    return micro_seconds_since_epoch_ > 0;
  }

  constexpr int64_t MicroSecondsSinceEpoch() const noexcept {
    return micro_seconds_since_epoch_;
  }

  constexpr time_t SecondsSinceEpoch() const noexcept {
    return static_cast<time_t>(micro_seconds_since_epoch_ /
                               kMicroSecondsPerSecond);
  }

  static Timestamp Now();
  static constexpr Timestamp Invalid() noexcept { return Timestamp(); }
  static constexpr Timestamp FromUnixTime(time_t t,
                                          int microseconds = 0) noexcept {
    return Timestamp(static_cast<int64_t>(t) * kMicroSecondsPerSecond +
                     static_cast<int64_t>(microseconds));
  }

 private:
  int64_t micro_seconds_since_epoch_;
};

inline constexpr bool operator<(const Timestamp& lhs,
                                const Timestamp& rhs) noexcept {
  return lhs.MicroSecondsSinceEpoch() < rhs.MicroSecondsSinceEpoch();
}

inline constexpr bool operator<=(const Timestamp& lhs,
                                 const Timestamp& rhs) noexcept {
  return lhs.MicroSecondsSinceEpoch() <= rhs.MicroSecondsSinceEpoch();
}

inline constexpr bool operator>(const Timestamp& lhs,
                                const Timestamp& rhs) noexcept {
  return lhs.MicroSecondsSinceEpoch() > rhs.MicroSecondsSinceEpoch();
}

inline constexpr bool operator>=(const Timestamp& lhs,
                                 const Timestamp& rhs) noexcept {
  return lhs.MicroSecondsSinceEpoch() >= rhs.MicroSecondsSinceEpoch();
}

inline constexpr bool operator==(const Timestamp& lhs,
                                 const Timestamp& rhs) noexcept {
  return lhs.MicroSecondsSinceEpoch() == rhs.MicroSecondsSinceEpoch();
}

inline constexpr bool operator!=(const Timestamp& lhs,
                                 const Timestamp& rhs) noexcept {
  return lhs.MicroSecondsSinceEpoch() != rhs.MicroSecondsSinceEpoch();
}

inline double TimeDifference(Timestamp high, Timestamp low) noexcept {
  const bool negative =
      high.MicroSecondsSinceEpoch() < low.MicroSecondsSinceEpoch();
  const uint64_t difference =
      negative
          ? static_cast<uint64_t>(low.MicroSecondsSinceEpoch()) -
                static_cast<uint64_t>(high.MicroSecondsSinceEpoch())
          : static_cast<uint64_t>(high.MicroSecondsSinceEpoch()) -
                static_cast<uint64_t>(low.MicroSecondsSinceEpoch());
  const double seconds =
      static_cast<double>(difference) /
      static_cast<double>(Timestamp::kMicroSecondsPerSecond);
  return negative ? -seconds : seconds;
}

inline Timestamp AddTime(Timestamp timestamp, double seconds) {
  const int64_t delta = std::llround(
      seconds * static_cast<double>(Timestamp::kMicroSecondsPerSecond));
  return Timestamp(timestamp.MicroSecondsSinceEpoch() + delta);
}

}  // namespace te::net
