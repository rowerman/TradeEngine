#pragma once

#include <limits>

#include "backtest/events.h"

namespace backtest {

// Adds two nanosecond timestamps, clamping at uint64_t max instead of wrapping.
inline constexpr TimestampNs SaturatingAddTsNs(TimestampNs base,
                                              TimestampNs delta) noexcept {
  constexpr TimestampNs kMax = std::numeric_limits<TimestampNs>::max();
  if (delta > kMax - base) {
    return kMax;
  }
  return base + delta;
}

struct LatencyConfig {
  // Strategy -> Exchange wire latency for both orders and cancels.
  TimestampNs order_latency_ns{0};
  // Exchange -> Strategy wire latency for order updates and fills.
  TimestampNs report_latency_ns{0};
};

class LatencyModel {
 public:
  explicit LatencyModel(LatencyConfig config = {}) noexcept : config_(config) {}

  TimestampNs OrderArrivalTs(TimestampNs submit_ts_ns) const noexcept {
    return SaturatingAddTsNs(submit_ts_ns, config_.order_latency_ns);
  }

  TimestampNs CancelArrivalTs(TimestampNs submit_ts_ns) const noexcept {
    return SaturatingAddTsNs(submit_ts_ns, config_.order_latency_ns);
  }

  TimestampNs ReportDeliveryTs(TimestampNs exchange_ts_ns) const noexcept {
    return SaturatingAddTsNs(exchange_ts_ns, config_.report_latency_ns);
  }

  const LatencyConfig& Config() const noexcept { return config_; }

 private:
  LatencyConfig config_{};
};

}  // namespace backtest
