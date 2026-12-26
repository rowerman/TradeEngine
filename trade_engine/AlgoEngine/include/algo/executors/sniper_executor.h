#pragma once

#include <string>

#include "algo/parent_order_manager.h"
#include "algo/types.h"

namespace algo {

struct SniperConfig {
  // Depth threshold on the opposite side of the L2 top of book. Must be >= 0;
  // the opposite-side top-level quantity must be > 0 in all cases and
  // >= min_trigger_qty when min_trigger_qty > 0.
  Qty min_trigger_qty{0};
  // 0 = unlimited; > 0 caps each emitted kIOC child slice.
  Qty max_order_qty{0};
  // 0 = no extra minimum beyond the lot_size rule; > 0 suppresses dust slices
  // (except a sell odd-lot tail when remaining_qty < lot_size).
  Qty min_order_qty{0};
};

struct SniperDecision {
  Qty order_qty{0};
  Price price{0};
  OrderType order_type{OrderType::kIOC};
};

// L2 top-of-book liquidity sniper: emits a single kIOC child order at the
// opposite best quote when the price band allows execution and the displayed
// depth reaches the trigger threshold.
//
// Stateless with respect to in-flight sweeps: sizing uses remaining_qty (the
// five-bucket conservation invariant), so callers needing overlap protection
// should throttle/gate concurrent kIOC submissions against stale books.
class SniperExecutor {
 public:
  // Valid iff min_trigger_qty >= 0, max_order_qty >= 0, min_order_qty >= 0,
  // and min_order_qty <= max_order_qty whenever max_order_qty > 0. Fills
  // *error (when non-null) on failure.
  static bool ValidateConfig(const SniperConfig& config,
                             std::string* error = nullptr);

  // Computes the next sniper child order for an active parent.
  //
  // Returns {0, 0, OrderType::kIOC} when any precondition fails or no sweep
  // should fire:
  //   - ValidateConfig(config);
  //   - parent.state == ParentState::kActive;
  //   - parent.CheckInvariant();
  //   - parent.remaining_qty > 0 && parent.lot_size > 0;
  //   - snapshot.valid && parent.tick_size > 0.
  //
  // Side::kBuy observes best_ask/ask_qty; Side::kSell observes best_bid/bid_qty.
  // Each side requires a positive opposite quote and positive displayed depth,
  // stays silent when the opposite quote violates parent.limit_price or either
  // exchange price limit (limit_up_price / limit_down_price), and stays silent
  // when depth < min_trigger_qty.
  //
  // The child price is ClampPriceToBounds(opposite_quote, side, limit_price,
  // limit_up_price, limit_down_price, tick_size). Any alignment/clamp exception
  // or non-positive result stays silent, and the price must equal the opposite
  // touch exactly (price == top_price); unaligned quotes or any bound-induced
  // shift off the touch stay silent.
  //
  // Sizing: raw = min(opposite_depth, remaining_qty), capped by max_order_qty
  // when positive. Buy floors to lot_size and never emits odd lots. Sell floors
  // to lot_size unless remaining_qty < lot_size, in which case the full
  // remaining odd-lot tail is emitted only when raw == remaining_qty. A final
  // qty below positive min_order_qty is suppressed to 0 unless it is the sell
  // odd-lot tail.
  static SniperDecision ComputeOrder(const ParentOrder& parent,
                                     const MarketSnapshot& snapshot,
                                     const SniperConfig& config) noexcept;
};

}  // namespace algo
