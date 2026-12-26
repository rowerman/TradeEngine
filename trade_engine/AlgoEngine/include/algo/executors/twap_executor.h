#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "algo/algo_engine.h"
#include "algo/parent_order_manager.h"
#include "algo/types.h"

namespace algo {

struct TwapConfig {
  // Required >= 1. Slice count across the (continuous) trading window.
  std::size_t num_slices{0};
  // Fraction of one slice interval; must be finite and in [0.0, 0.5).
  double time_jitter_ratio{0.0};
  // Fraction of a slice's base quantity; must be finite and in [0.0, 0.5).
  double qty_jitter_ratio{0.0};
  // Fixed seed for 100% reproducible time and quantity perturbations.
  std::uint64_t seed{0};
  // When true, start/end are wall-clock ms-of-day mapped onto the continuous
  // trading calendar so the 11:30-13:00 lunch break is skipped.
  bool use_trading_calendar{true};
};

struct TwapSlice {
  std::size_t index{0};
  // Wall-clock ms-of-day when use_trading_calendar is true, otherwise the raw
  // millisecond timestamp from params.start_ts_ms/end_ts_ms.
  TimestampMs fire_ts_ms{0};
  Qty target_qty{0};
};

struct TwapPlan {
  std::vector<TwapSlice> slices;
  Qty total_qty{0};
  Qty lot_size{100};
  Side side{Side::kBuy};

  // True iff:
  //   - slices is non-empty when total_qty > 0;
  //   - fire_ts_ms is monotonically non-decreasing across slices;
  //   - every target_qty >= 0 and their sum equals total_qty;
  //   - for Side::kBuy every target_qty is a multiple of lot_size.
  bool Valid() const noexcept;
};

// Deterministic TWAP plan builder.
//
// Slicing semantics:
//   - Each slice fires at the start of its interval, evenly spaced over the
//     continuous trading window [cont_start, cont_end].
//   - Time jitter is drawn from std::mt19937_64(config.seed), bounded by
//     +/-(interval * time_jitter_ratio), clamped to [cont_start, cont_end],
//     and forced monotonically non-decreasing.
//   - Whole lots are distributed evenly (the first `total_lots % num_slices`
//     slices receive one extra lot). Slices may be target_qty == 0 when there
//     are fewer lots than slices; total_qty is always conserved exactly.
//   - Slices 0..num_slices-2 receive whole-lot quantity jitter drawn from a
//     domain-separated std::mt19937_64(config.seed ^
//     0x9e3779b97f4a7c15ULL); the last slice absorbs the residual
//     in whole lots so the sum stays exact and every slice stays >= 0.
//   - For Side::kSell, the odd-lot remainder (< lot_size) is appended to the
//     last slice. Side::kBuy rejects any non-lot-multiple total_qty.
class TwapExecutor {
 public:
  // Returns nullopt and fills *error (when non-null) on invalid input.
  static std::optional<TwapPlan> BuildPlan(const ParentOrderParams& params,
                                           const TwapConfig& config,
                                           std::string* error = nullptr);

  // Schedules each positive-quantity slice on engine.TimerWheel() at its
  // fire_ts_ms. Requires a valid plan and an existing kActive parent whose
  // side, lot_size and total_qty match the plan; otherwise returns 0 without
  // scheduling anything. When out_timer_ids is non-null, each scheduled
  // TimerId is appended so callers can cancel pending slice timers on
  // pause/cancel. The callback submits a child order for that slice. NOTE: if
  // SubmitChildOrder returns false at fire time (e.g. parent paused or sender
  // disconnected), the slice is skipped with no automatic retry. The timer
  // wheel timeline is monotonic ms, so callers must pass a plan whose
  // fire_ts_ms values are on the same timeline as the engine's clock. Returns
  // the number of timers actually scheduled.
  static std::size_t ScheduleOnEngine(
      AlgoEngine& engine, ParentOrderId parent_id, const TwapPlan& plan,
      OrderType order_type, Price price,
      std::vector<TimerId>* out_timer_ids = nullptr);
};

}  // namespace algo
