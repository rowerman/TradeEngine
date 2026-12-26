#pragma once

#include <cstddef>
#include <cstdint>
#include <random>
#include <string>

#include "algo/parent_order_manager.h"
#include "algo/types.h"

namespace algo {

struct IcebergConfig {
  // Required > 0. Hard ceiling on exposed active leaves at any moment.
  Qty display_qty{0};
  // Finite and in [0.0, 1.0). Randomly reduces the exposed slice downward;
  // active leaves never exceed display_qty.
  double display_jitter_ratio{0.0};
  // 0 = unlimited; > 0 limits total emitted child slices (initial +
  // replenishments).
  std::size_t max_replenish_rounds{0};
  // Fixed seed for 100% deterministic display jitter (std::mt19937_64).
  std::uint64_t seed{0};
};

struct IcebergDecision {
  Qty order_qty{0};
  // 1-based round number when order_qty > 0; 0 otherwise.
  std::size_t round_index{0};
  // True when max_replenish_rounds > 0 && rounds_emitted >=
  // max_replenish_rounds blocks further emission.
  bool round_limit_reached{false};
};

// Deterministic iceberg (hidden total quantity) slice calculator.
//
// Exposed active leaves (pending_new + live + pending_cancel) plus the newly
// emitted slice never exceed display_qty. Replenishment is passive: while the
// exposed leaves already fill the display cap the executor emits nothing and
// waits for fills/cancels to free room.
class IcebergExecutor {
 public:
  // Valid iff display_qty > 0 and display_jitter_ratio is finite and in
  // [0, 1). Fills *error (when non-null) on failure.
  static bool ValidateConfig(const IcebergConfig& config,
                             std::string* error = nullptr);

  explicit IcebergExecutor(IcebergConfig config);

  // Computes the next iceberg child slice for an active parent.
  //
  // Returns {0, 0, false} when any precondition fails:
  //   - ValidateConfig(config);
  //   - parent.state == ParentState::kActive;
  //   - parent.CheckInvariant();
  //   - parent.remaining_qty > 0 && parent.lot_size > 0.
  //
  // Returns {0, 0, true} once max_replenish_rounds > 0 rounds have been
  // emitted. Otherwise subtracts pending_new_leaves, live_leaves and
  // pending_cancel_leaves sequentially from display_qty; if any bucket covers
  // the remaining cap, returns {0, 0, false}. The exposed slice is capped by
  // min(remaining_cap, remaining_qty), optionally jittered downward, and lot
  // aligned (buy never emits odd lots; sell may emit the final odd-lot tail
  // only when remaining_cap >= remaining_qty). A jittered slice that floors to
  // zero while target_cap >= lot_size falls back to flooring target_cap so
  // replenishment never spuriously stalls.
  IcebergDecision NextOrderQty(const ParentOrder& parent) noexcept;

  // Caller should invoke this when SendNewOrder returns false after
  // NextOrderQty emitted a slice, so a failed submit does not consume a
  // replenish round.
  void RollbackRound() noexcept;

  std::size_t RoundsEmitted() const noexcept { return rounds_emitted_; }
  const IcebergConfig& Config() const noexcept { return config_; }

  // Resets the round counter and re-seeds the jitter RNG with config.seed.
  void Reset() noexcept;

 private:
  IcebergConfig config_;
  std::mt19937_64 rng_;
  std::size_t rounds_emitted_{0};
};

}  // namespace algo
