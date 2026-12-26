#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "algo/parent_order_manager.h"
#include "algo/types.h"

namespace algo {

// Normalized intraday volume distribution over N equal buckets covering the
// continuous trading day (09:30-11:30, 13:00-15:00).
class VwapCurve {
 public:
  // Defaults to the A-share U-shaped curve (16 x 15-minute buckets).
  VwapCurve();

  // 16 equal buckets with higher weights at the open and close than midday.
  // Weights are normalized so their sum is 1.0.
  static VwapCurve DefaultUShapeCurve();

  // Validates non-empty, all finite, all >= 0, and sum > 0, then normalizes
  // the weights so their sum is 1.0. Returns nullopt and fills *error (when
  // non-null) otherwise.
  static std::optional<VwapCurve> FromWeights(std::vector<double> weights,
                                              std::string* error = nullptr);

  // Piecewise-linear CDF over the buckets. progress is clamped to [0, 1] and
  // returns 0.0 at 0.0 and 1.0 at 1.0.
  double CumulativeFractionAt(double progress) const noexcept;

  // CDF(end_progress) - CDF(start_progress), clamped >= 0.
  double WeightFractionBetween(double start_progress,
                               double end_progress) const noexcept;

  const std::vector<double>& Weights() const noexcept;

 private:
  explicit VwapCurve(std::vector<double> normalized_weights);
  std::vector<double> weights_;
};

struct VwapConfig {
  VwapCurve curve{VwapCurve::DefaultUShapeCurve()};
  // Required >= 1. Slice count across the two sessions.
  std::size_t num_slices{0};
  // Finite and strictly in (0, 1). Caps catch-up quantity to
  // floor(max_catchup_participation * market_vol_since_last_slice) when the
  // parent is lagging behind its cumulative VWAP target.
  double max_catchup_participation{0.25};
  // When true, start/end are wall-clock ms-of-day mapped onto the continuous
  // trading calendar so the 11:30-13:00 lunch break is skipped and the curve
  // is evaluated over the window's fraction of the continuous day.
  bool use_trading_calendar{true};
};

struct VwapSlice {
  std::size_t index{0};
  // Wall-clock ms-of-day when use_trading_calendar was true at build time,
  // otherwise the raw timestamp from params.start_ts_ms/end_ts_ms.
  TimestampMs fire_ts_ms{0};
  // Cumulative normalized curve weight through the end of this slice's
  // window (monotonically non-decreasing; last slice == 1.0).
  double cumulative_weight{0.0};
  // Cumulative target quantity through this slice (inclusive).
  Qty target_cum_qty{0};
  Qty target_qty{0};
};

struct VwapPlan {
  std::vector<VwapSlice> slices;
  Qty total_qty{0};
  Qty lot_size{100};
  Side side{Side::kBuy};

  // True iff:
  //   - total_qty >= 0 and slices is non-empty when total_qty > 0;
  //   - lot_size > 0;
  //   - fire_ts_ms is monotonically non-decreasing across slices;
  //   - cumulative_weight is finite, in [0, 1] and non-decreasing;
  //   - target_cum_qty equals the running sum of target_qty through this slice
  //     (and thus is non-negative, non-decreasing and <= total_qty);
  //   - every target_qty >= 0 and their sum equals total_qty;
  //   - for Side::kBuy every target_qty is a multiple of lot_size.
  bool Valid() const noexcept;
};

// Deterministic VWAP plan builder and catch-up calculator.
//
// Plan construction semantics:
//   - Slice i fires at the start of its interval over the continuous trading
//     window [cont_start, cont_end] (lunch skipped in calendar mode).
//   - Each slice's weight is the curve's WeightFractionBetween over its
//     progress window. In calendar mode progress is measured against the full
//     continuous day (cont / kTotalTradingDurationMs); in raw mode progress is
//     relative to [cont_start, cont_end] mapped to [0, 1]. Slice weights are
//     renormalized to sum to 1.0. If the curve has zero total weight over the
//     window (e.g. zero-duration window), weights fall back to uniform.
//   - Whole lots are allocated with the largest-remainder (Hamilton) method so
//     each slice's lot count is within one lot of its exact curve share and
//     sum(target_qty) == total_qty holds exactly.
//   - For Side::kSell, the odd-lot remainder (< lot_size) is appended to the
//     last slice. Side::kBuy rejects any non-lot-multiple total_qty.
class VwapExecutor {
 public:
  // Returns nullopt and fills *error (when non-null) on invalid input.
  static std::optional<VwapPlan> BuildPlan(const ParentOrderParams& params,
                                           const VwapConfig& config,
                                           std::string* error = nullptr);

  // Computes the catch-up child order quantity for an active parent.
  //
  // Semantics:
  //   - Returns 0 unless parent.state == kActive, plan.Valid(),
  //     parent.CheckInvariant(), parent.side/lot_size/total_qty match the plan,
  //     parent.remaining_qty > 0, parent.lot_size > 0, parent.filled_qty >= 0,
  //     max_catchup_participation is finite and strictly in (0, 1), and
  //     market_vol_since_last_slice >= 0.
  //   - target_cum_qty is the target_cum_qty of the latest plan slice with
  //     fire_ts_ms <= now_ms (0 if now_ms precedes the first slice). now_ms
  //     must share the plan's fire_ts_ms timeline (wall-clock ms-of-day when
  //     built with use_trading_calendar, raw timestamps otherwise);
  //     use_trading_calendar is accepted for call-site symmetry but comparison
  //     is always direct.
  //   - deficit = max(0, target_cum_qty - parent.filled_qty -
  //     parent.ActiveLeaves()), so in-flight child leaves are never duplicated.
  //   - catchup_cap = floor(max_catchup_participation *
  //     market_vol_since_last_slice). Zero market volume yields zero (never
  //     blasts into a dry tape).
  //   - raw_qty = min(deficit, catchup_cap, parent.remaining_qty).
  //   - Side::kBuy: floor raw_qty down to a multiple of parent.lot_size
  //     (never emits an odd-lot buy).
  //   - Side::kSell: when parent.remaining_qty < parent.lot_size, the odd-lot
  //     tail can only be sold in one shot, so return parent.remaining_qty iff
  //     raw_qty == parent.remaining_qty (which implies both deficit and
  //     catchup_cap cover the whole tail), otherwise 0. When remaining_qty >=
  //     lot_size, floor raw_qty down to a multiple of parent.lot_size.
  static Qty ComputeCatchupOrderQty(
      const ParentOrder& parent, const VwapPlan& plan, TimestampMs now_ms,
      Qty market_vol_since_last_slice, double max_catchup_participation,
      bool use_trading_calendar = true) noexcept;
};

}  // namespace algo
