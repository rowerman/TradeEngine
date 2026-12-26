#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "algo/types.h"

namespace algo {

enum class RiskTripReason : std::uint8_t {
  kNone,
  kDisconnected,
  kConsecutiveRejects,
  kCancelRatioExceeded,
  kPriceDeviationExceeded,
};

struct RiskConfig {
  // 0 disables consecutive-reject tripping (and reject backoff).
  std::size_t max_consecutive_rejects{3};
  // Cancel-ratio check is armed once total_orders >= max(1, this value).
  std::size_t min_orders_for_cancel_ratio{10};
  // Finite in [0.0, 1.0]. 0.0 disables the cancel-ratio check.
  double max_cancel_ratio{0.8};
  // Finite >= 0.0. 0.0 disables the price-deviation check.
  double max_price_deviation_bps{500.0};
  // Cooldown hint after a rejected order; must be >= 0. 0 disables backoff.
  TimestampMs reject_backoff_ms{1000};
};

struct RiskDecision {
  bool allowed{true};
  bool should_pause{false};
  RiskTripReason reason{RiskTripReason::kNone};
  // Absolute backoff deadline on the monotonic clock (ms) while in reject
  // cooldown; 0 otherwise. now_ms is expected non-negative (matching
  // IClock::NowMs()), but may be negative in edge cases, so callers should
  // detect an active reject cooldown via allowed == false &&
  // should_pause == false rather than retry_after_ms > 0.
  TimestampMs retry_after_ms{0};
};

// Standalone pre-trade risk guard.
//
// Trip semantics are latched: once any rule trips, CheckNewOrder keeps
// returning allowed=false with the recorded reason until Reset() is called,
// even if the underlying condition (e.g. connection) recovers. Reset() clears
// the latch, counters and backoff but preserves the connection state.
//
// An invalid RiskConfig fails closed: CheckNewOrder returns
// {allowed=false, should_pause=true, reason=kNone, retry_after_ms=0} without
// latching or throwing.
class RiskGuard {
 public:
  // Valid iff max_cancel_ratio is finite and in [0.0, 1.0],
  // max_price_deviation_bps is finite and >= 0.0, and reject_backoff_ms >= 0.
  // Fills *error (when non-null) on failure.
  static bool ValidateConfig(const RiskConfig& config,
                             std::string* error = nullptr);

  explicit RiskGuard(RiskConfig config = {});

  bool IsValid() const noexcept { return config_valid_; }
  const RiskConfig& Config() const noexcept { return config_; }

  void OnConnectionState(bool connected) noexcept;
  void OnNewOrderSubmitted() noexcept;
  // Resets consecutive_rejects to 0 and clears the reject backoff deadline.
  void OnOrderAccepted() noexcept;
  // Increments consecutive_rejects and arms backoff until
  // saturating(now_ms + reject_backoff_ms). now_ms is a monotonic clock
  // timestamp (expected non-negative, matching IClock::NowMs()); negative
  // values are handled without overflow. backoff_until_ms_ is always recorded
  // for observability, even when max_consecutive_rejects == 0.
  void OnOrderRejected(TimestampMs now_ms) noexcept;
  void OnOrderCanceled() noexcept;

  // Evaluates, in priority order:
  //   1. disconnected                       -> kDisconnected
  //   2. consecutive_rejects >= limit (> 0) -> kConsecutiveRejects
  //   3. cancel ratio > max (> 0, armed)    -> kCancelRatioExceeded
  //   4. price deviation > max bps (> 0)    -> kPriceDeviationExceeded
  //   5. reject cooldown active             -> blocked without pausing
  // Rules 1-4 latch the trip; rule 5 applies only while
  // 0 < consecutive_rejects < max_consecutive_rejects.
  RiskDecision CheckNewOrder(Price order_price, Price reference_price,
                             TimestampMs now_ms) noexcept;

  bool IsConnected() const noexcept { return connected_; }
  bool IsTripped() const noexcept { return tripped_; }
  RiskTripReason LastTripReason() const noexcept { return last_trip_reason_; }
  std::size_t ConsecutiveRejects() const noexcept {
    return consecutive_rejects_;
  }
  std::size_t TotalOrders() const noexcept { return total_orders_; }
  std::size_t CanceledOrders() const noexcept { return canceled_orders_; }
  double CancelRatio() const noexcept;
  // Last recorded reject deadline (observability only; recorded even when
  // max_consecutive_rejects == 0 disables cooldown enforcement).
  TimestampMs BackoffUntilMs() const noexcept { return backoff_until_ms_; }

  // Clears latch, last trip reason, counters and backoff; connection state is
  // preserved.
  void Reset() noexcept;

 private:
  void Trip(RiskTripReason reason) noexcept;

  RiskConfig config_;
  bool config_valid_{true};
  bool connected_{true};
  bool tripped_{false};
  RiskTripReason last_trip_reason_{RiskTripReason::kNone};
  std::size_t total_orders_{0};
  std::size_t canceled_orders_{0};
  std::size_t consecutive_rejects_{0};
  TimestampMs backoff_until_ms_{0};
};

}  // namespace algo
