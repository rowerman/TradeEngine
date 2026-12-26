#include "algo/risk_guard.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace algo {
namespace {

TimestampMs SaturatingAdd(TimestampMs a, TimestampMs b) noexcept {
  constexpr TimestampMs kMax = std::numeric_limits<TimestampMs>::max();
  constexpr TimestampMs kMin = std::numeric_limits<TimestampMs>::min();
  if (b > 0 && a > kMax - b) {
    return kMax;
  }
  if (b < 0 && a < kMin - b) {
    return kMin;
  }
  return a + b;
}

bool ExceedsCancelRatio(std::size_t canceled, std::size_t total,
                        double max_ratio) noexcept {
  if (total == 0) {
    return false;
  }
  return static_cast<double>(canceled) / static_cast<double>(total) >
         max_ratio;
}

bool ExceedsPriceDeviation(Price order_price, Price reference_price,
                           double max_bps) noexcept {
  if (order_price <= 0 || reference_price <= 0) {
    return false;
  }
  const Price abs_diff = order_price > reference_price
                             ? (order_price - reference_price)
                             : (reference_price - order_price);
  const long double deviation_bps =
      static_cast<long double>(abs_diff) * 10000.0L /
      static_cast<long double>(reference_price);
  return deviation_bps > static_cast<long double>(max_bps);
}

}  // namespace

bool RiskGuard::ValidateConfig(const RiskConfig& config, std::string* error) {
  if (error != nullptr) {
    error->clear();
  }
  auto fail = [error](const char* message) {
    if (error != nullptr) {
      *error = message;
    }
    return false;
  };
  if (!std::isfinite(config.max_cancel_ratio) ||
      config.max_cancel_ratio < 0.0 || config.max_cancel_ratio > 1.0) {
    return fail("max_cancel_ratio must be finite and in [0.0, 1.0]");
  }
  if (!std::isfinite(config.max_price_deviation_bps) ||
      config.max_price_deviation_bps < 0.0) {
    return fail("max_price_deviation_bps must be finite and non-negative");
  }
  if (config.reject_backoff_ms < 0) {
    return fail("reject_backoff_ms must be non-negative");
  }
  return true;
}

RiskGuard::RiskGuard(RiskConfig config)
    : config_(config), config_valid_(ValidateConfig(config)) {}

void RiskGuard::OnConnectionState(bool connected) noexcept {
  connected_ = connected;
}

void RiskGuard::OnNewOrderSubmitted() noexcept {
  if (total_orders_ < std::numeric_limits<std::size_t>::max()) {
    ++total_orders_;
  }
}

void RiskGuard::OnOrderAccepted() noexcept {
  consecutive_rejects_ = 0;
  backoff_until_ms_ = 0;
}

void RiskGuard::OnOrderRejected(TimestampMs now_ms) noexcept {
  if (consecutive_rejects_ < std::numeric_limits<std::size_t>::max()) {
    ++consecutive_rejects_;
  }
  backoff_until_ms_ = SaturatingAdd(now_ms, config_.reject_backoff_ms);
}

void RiskGuard::OnOrderCanceled() noexcept {
  if (canceled_orders_ < std::numeric_limits<std::size_t>::max()) {
    ++canceled_orders_;
  }
}

double RiskGuard::CancelRatio() const noexcept {
  if (total_orders_ == 0) {
    return 0.0;
  }
  return static_cast<double>(canceled_orders_) /
         static_cast<double>(total_orders_);
}

void RiskGuard::Reset() noexcept {
  tripped_ = false;
  last_trip_reason_ = RiskTripReason::kNone;
  total_orders_ = 0;
  canceled_orders_ = 0;
  consecutive_rejects_ = 0;
  backoff_until_ms_ = 0;
}

void RiskGuard::Trip(RiskTripReason reason) noexcept {
  tripped_ = true;
  last_trip_reason_ = reason;
}

RiskDecision RiskGuard::CheckNewOrder(Price order_price, Price reference_price,
                                      TimestampMs now_ms) noexcept {
  if (!config_valid_) {
    return RiskDecision{false, true, RiskTripReason::kNone, 0};
  }
  if (tripped_) {
    return RiskDecision{false, true, last_trip_reason_, 0};
  }
  if (!connected_) {
    Trip(RiskTripReason::kDisconnected);
    return RiskDecision{false, true, RiskTripReason::kDisconnected, 0};
  }
  if (config_.max_consecutive_rejects > 0 &&
      consecutive_rejects_ >= config_.max_consecutive_rejects) {
    Trip(RiskTripReason::kConsecutiveRejects);
    return RiskDecision{false, true, RiskTripReason::kConsecutiveRejects, 0};
  }
  if (config_.max_cancel_ratio > 0.0 &&
      total_orders_ >=
          std::max<std::size_t>(1, config_.min_orders_for_cancel_ratio) &&
      ExceedsCancelRatio(canceled_orders_, total_orders_,
                         config_.max_cancel_ratio)) {
    Trip(RiskTripReason::kCancelRatioExceeded);
    return RiskDecision{false, true, RiskTripReason::kCancelRatioExceeded, 0};
  }
  if (config_.max_price_deviation_bps > 0.0 &&
      ExceedsPriceDeviation(order_price, reference_price,
                            config_.max_price_deviation_bps)) {
    Trip(RiskTripReason::kPriceDeviationExceeded);
    return RiskDecision{false, true, RiskTripReason::kPriceDeviationExceeded,
                        0};
  }
  if (config_.reject_backoff_ms > 0 && consecutive_rejects_ > 0 &&
      consecutive_rejects_ < config_.max_consecutive_rejects &&
      now_ms < backoff_until_ms_) {
    return RiskDecision{false, false, RiskTripReason::kNone,
                        backoff_until_ms_};
  }
  return RiskDecision{true, false, RiskTripReason::kNone, 0};
}

}  // namespace algo
