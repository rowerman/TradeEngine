#pragma once

#include <string>

#include "algo/parent_order_manager.h"
#include "algo/types.h"

namespace algo {

struct PovConfig {
  // Must be finite and strictly in (0, 1). r == 1.0 is rejected to avoid
  // division by zero in the participation-rate formula.
  double participation_rate{0.1};
  // 0 = no per-child cap; > 0 caps each emitted child slice.
  Qty max_order_qty{0};
  // 0 = no extra minimum beyond the lot_size rule; > 0 suppresses dust slices
  // (except a sell odd-lot tail when remaining_qty < lot_size).
  Qty min_order_qty{0};
};

struct PovDecision {
  // Cumulative target volume implied by the other participants' volume.
  Qty target_cum_qty{0};
  // Quantity to emit for the next child order (0 = do nothing).
  Qty order_qty{0};
};

// Deterministic POV (Percentage of Volume) slice calculator.
//
// Participation is measured against cumulative OTHER participants' volume
// (MarketSnapshot::cum_other_volume), explicitly excluding self-trades so
// our own fills cannot feed back into the target. The cumulative target is
//
//   target_cum = floor(r / (1 - r) * cum_other_vol)
//
// so our own share is r: target_cum / (cum_other_vol + target_cum) ~= r.
class PovExecutor {
 public:
  // Valid iff participation_rate is finite and strictly in (0, 1),
  // max_order_qty >= 0, min_order_qty >= 0, and min_order_qty <= max_order_qty
  // whenever max_order_qty > 0. Fills *error (when non-null) on failure.
  static bool ValidateConfig(const PovConfig& config,
                             std::string* error = nullptr);

  // Returns 0 when participation_rate is not finite or outside (0, 1), or
  // cum_other_vol <= 0. Otherwise floor(r / (1 - r) * cum_other_vol) in long
  // double, clamped to [0, INT64_MAX].
  static Qty ComputeTargetCumQty(double participation_rate,
                                 Qty cum_other_vol) noexcept;

  // Computes the next POV child order for an active parent.
  //
  // Returns {0, 0} when any precondition fails:
  //   - parent.state == ParentState::kActive;
  //   - parent.CheckInvariant();
  //   - parent.remaining_qty > 0 && parent.lot_size > 0;
  //   - snapshot.valid && snapshot.cum_other_volume >= 0;
  //   - ValidateConfig(config).
  //
  // Uses ONLY snapshot.cum_other_volume (never snapshot.cum_market_volume).
  // Deducts filled_qty and the three active leaf buckets so in-flight
  // children are never duplicated:
  //   - if filled_qty >= target_cum, order_qty = 0;
  //   - subtract pending_new_leaves, live_leaves, pending_cancel_leaves
  //     sequentially; if any covers the remaining deficit, order_qty = 0.
  // Then raw_qty = min(deficit, remaining_qty), optionally capped by
  // max_order_qty, aligned down to lot_size (buy never emits odd lots; sell
  // may emit the final odd-lot tail only when remaining_qty < lot_size).
  // If min_order_qty > 0 and order_qty < min_order_qty, order_qty is
  // suppressed to 0 unless it is the sell odd-lot tail.
  static PovDecision ComputeOrderQty(const ParentOrder& parent,
                                     const MarketSnapshot& snapshot,
                                     const PovConfig& config) noexcept;
};

}  // namespace algo
