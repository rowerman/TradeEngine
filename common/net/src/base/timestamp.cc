#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "te/net/base/timestamp.h"

#include <chrono>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <time.h>

namespace te::net {

std::string Timestamp::ToString() const {
  const bool negative = micro_seconds_since_epoch_ < 0;
  const uint64_t abs_us =
      negative ? (0ULL - static_cast<uint64_t>(micro_seconds_since_epoch_))
               : static_cast<uint64_t>(micro_seconds_since_epoch_);
  const uint64_t seconds =
      abs_us / static_cast<uint64_t>(kMicroSecondsPerSecond);
  const uint64_t microseconds =
      abs_us % static_cast<uint64_t>(kMicroSecondsPerSecond);
  char buffer[32];
  std::snprintf(buffer, sizeof(buffer), "%s%" PRIu64 ".%06" PRIu64,
                negative ? "-" : "", seconds, microseconds);
  return buffer;
}

std::string Timestamp::ToFormattedString(bool show_microseconds) const {
  int64_t seconds = micro_seconds_since_epoch_ / kMicroSecondsPerSecond;
  int64_t microseconds =
      micro_seconds_since_epoch_ % kMicroSecondsPerSecond;
  if (microseconds < 0) {
    --seconds;
    microseconds += kMicroSecondsPerSecond;
  }

  const time_t time_seconds = static_cast<time_t>(seconds);
  std::tm utc_time{};
  if (::gmtime_r(&time_seconds, &utc_time) == nullptr) {
    return ToString();
  }

  char buffer[64];
  if (show_microseconds) {
    std::snprintf(buffer, sizeof(buffer), "%04d%02d%02d %02d:%02d:%02d.%06d",
                  utc_time.tm_year + 1900, utc_time.tm_mon + 1, utc_time.tm_mday,
                  utc_time.tm_hour, utc_time.tm_min, utc_time.tm_sec,
                  static_cast<int>(microseconds));
  } else {
    std::snprintf(buffer, sizeof(buffer), "%04d%02d%02d %02d:%02d:%02d",
                  utc_time.tm_year + 1900, utc_time.tm_mon + 1, utc_time.tm_mday,
                  utc_time.tm_hour, utc_time.tm_min, utc_time.tm_sec);
  }
  return buffer;
}

Timestamp Timestamp::Now() {
  const auto since_epoch = std::chrono::system_clock::now().time_since_epoch();
  return Timestamp(
      std::chrono::duration_cast<std::chrono::microseconds>(since_epoch).count());
}

}  // namespace te::net
