#pragma once

#include <cstdint>
#include <string>

#include "algo/types.h"

namespace algo {

enum class ChaseStage : std::uint8_t {
  kPassive,
  kMid,
  kCross,
};

struct ChaseConfig {
  // Elapsed ms after which kPassive escalates to kMid. Must be >= 0.
  TimestampMs mid_delay_ms{1000};
  // Elapsed ms after which kMid escalates to kCross. Must be
  // >= mid_delay_ms; equal delays skip kMid.
  TimestampMs cross_delay_ms{3000};
  // Extra aggressive ticks past the opposite touch in kCross. Must be >= 0;
  // still strictly clamped by limit_price and exchange limit_up/limit_down.
  Price cross_offset_ticks{0};
};

struct ChaseDecision {
  bool valid{false};
  ChaseStage stage{ChaseStage::kPassive};
  Price price{0};
  // True iff the directionally tick-aligned uncapped raw target strictly
  // violated the effective upper bound (buy) or lower bound (sell) and was
  // clamped.
  bool capped_by_limit{false};
};

// Three-stage dynamic chase ladder (Passive -> Mid -> Cross).
//
// Prices are always directionally aligned to the tick grid (buy floors, sell
// ceils) and clamped by the effective algo limit_price and exchange
// limit_up/limit_down via ClampPriceToBounds.
class ChasePolicy {
 public:
  // Valid iff mid_delay_ms >= 0, cross_delay_ms >= mid_delay_ms, and
  // cross_offset_ticks >= 0. Fills *error (when non-null) on failure.
  static bool ValidateConfig(const ChaseConfig& config,
                             std::string* error = nullptr);

  // Maps elapsed ms to a chase stage:
  //   elapsed < mid_delay_ms   -> kPassive
  //   elapsed < cross_delay_ms -> kMid
  //   otherwise                -> kCross
  // Negative elapsed_ms or an invalid config (mid_delay_ms < 0 or
  // cross_delay_ms < mid_delay_ms) fails safe to kPassive.
  static ChaseStage ResolveStage(TimestampMs elapsed_ms,
                                 const ChaseConfig& config) noexcept;

  // Computes the chase price for one side and stage.
  //
  // Preconditions (violation returns an invalid ChaseDecision):
  //   - ValidateConfig(config);
  //   - snapshot.valid;
  //   - tick_size > 0;
  //   - limit_price >= 0 (0 is the "no algo hard limit" sentinel);
  //   - snapshot.best_bid > 0 && snapshot.best_ask > 0 &&
  //     snapshot.best_bid <= snapshot.best_ask.
  //
  // Raw targets before directional alignment and clamping:
  //   - kPassive: buy -> best_bid, sell -> best_ask.
  //   - kMid:     buy -> floor midpoint best_bid + (best_ask - best_bid) / 2,
  //               sell -> ceil midpoint best_bid + (best_ask - best_bid) / 2
  //                       + ((best_ask - best_bid) % 2).
  //               Both stay within [best_bid, best_ask] without overflow.
  //   - kCross:   buy -> best_ask + cross_offset_ticks * tick_size,
  //               sell -> best_bid - cross_offset_ticks * tick_size.
  //               Arbitrary-precision overflow/underflow or a non-positive
  //               sell target returns an invalid decision.
  //
  // The raw target is clamped with ClampPriceToBounds(raw, side, limit_price,
  // limit_up_price, limit_down_price, tick_size) inside a try/catch so
  // exceptions never escape noexcept. A non-positive clamped price or an
  // unsatisfiable bound interval returns an invalid decision.
  //
  // capped_by_limit is then computed separately against the directionally
  // aligned uncapped target (buy: FloorPriceToTick(raw), sell:
  // CeilPriceToTick(raw)). It is true when the aligned uncapped price
  // strictly violated the effective bound (buy: aligned_uncapped > clamped,
  // sell: aligned_uncapped < clamped). A sell ceil overflow means the
  // uncapped target exceeds Price::max() >= clamped, so capped_by_limit is
  // false and the decision remains valid.
  static ChaseDecision ComputePrice(Side side, ChaseStage stage,
                                    const MarketSnapshot& snapshot,
                                    Price limit_price, Price tick_size,
                                    const ChaseConfig& config = {}) noexcept;
};

}  // namespace algo
