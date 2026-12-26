#pragma once

#include <limits>
#include <stdexcept>

#include "algo/types.h"
#include "trading_common/fixed_point.h"

namespace algo {

namespace detail {

// Throws if q * tick would leave the representable Price range (tick > 0).
constexpr void CheckTickProductRange(Price q, Price tick) {
  if (q > 0 && q > std::numeric_limits<Price>::max() / tick) {
    throw std::overflow_error("price tick rounding overflow");
  }
  if (q < 0 && q < std::numeric_limits<Price>::min() / tick) {
    throw std::overflow_error("price tick rounding overflow");
  }
}

}  // namespace detail

// Rounds price DOWN to the nearest multiple of tick (toward -infinity):
// result <= price, and result is the greatest tick multiple <= price.
// Unlike trading::RoundPriceToTick, negative prices round toward -infinity
// (e.g. -150 with tick 100 -> -200).
// Throws std::invalid_argument if tick <= 0, std::overflow_error on overflow.
constexpr Price FloorPriceToTick(Price price, Price tick = kPriceTick) {
  if (tick <= 0) {
    throw std::invalid_argument("price tick must be positive");
  }
  Price q = price / tick;
  const Price r = price % tick;
  // C++ division truncates toward zero; for negative non-multiples the true
  // floor quotient is one lower.
  if (r != 0 && price < 0) {
    --q;
  }
  detail::CheckTickProductRange(q, tick);
  return q * tick;
}

// Rounds price UP to the nearest multiple of tick (toward +infinity):
// result >= price, and result is the least tick multiple >= price.
// (e.g. -150 with tick 100 -> -100).
// Throws std::invalid_argument if tick <= 0, std::overflow_error on overflow.
constexpr Price CeilPriceToTick(Price price, Price tick = kPriceTick) {
  if (tick <= 0) {
    throw std::invalid_argument("price tick must be positive");
  }
  Price q = price / tick;
  const Price r = price % tick;
  if (r != 0 && price > 0) {
    ++q;
  }
  detail::CheckTickProductRange(q, tick);
  return q * tick;
}

// True iff tick > 0 and price is an exact multiple of tick.
constexpr bool IsTickAligned(Price price, Price tick = kPriceTick) noexcept {
  return tick > 0 && (price % tick) == 0;
}

// Clamps raw_price into the allowed price band and aligns it to the tick grid.
//
// Bound semantics:
//   - limit_price == 0 is the sole sentinel for 'no algo hard limit';
//     negative limit_price is rejected with std::invalid_argument.
//   - limit_up_price <= 0: no upper bound supplied/unknown.
//   - limit_down_price <= 0: no lower bound supplied/unknown.
//     (mirrors MarketSnapshot, where <= 0 means unknown / no bound)
//   Positive limit_price is combined with the exchange price limits:
//     kBuy  effective upper = min(positive limit_price, positive limit_up_price)
//           effective lower = positive limit_down_price
//     kSell effective lower = max(positive limit_price, positive limit_down_price)
//           effective upper = positive limit_up_price
//
// Alignment:
//   - kBuy rounds DOWN (FloorPriceToTick) and never exceeds the effective
//     upper bound and never falls below the effective lower bound (raised with
//     CeilPriceToTick when necessary).
//   - kSell rounds UP (CeilPriceToTick) and never falls below the effective
//     lower bound and never exceeds the effective upper bound (capped with
//     FloorPriceToTick when necessary).
//
// Degenerate/inverted bounds are resolved on the aligned grid: if the aligned
// lower bound exceeds the aligned upper bound, no tick-aligned price can
// satisfy both, and std::invalid_argument is thrown. Throws
// std::invalid_argument if tick <= 0 and std::overflow_error on arithmetic
// overflow.
constexpr Price ClampPriceToBounds(Price raw_price, Side side, Price limit_price,
                                   Price limit_up_price, Price limit_down_price,
                                   Price tick = kPriceTick) {
  if (tick <= 0) {
    throw std::invalid_argument("price tick must be positive");
  }
  if (limit_price < 0) {
    throw std::invalid_argument("limit_price must be non-negative");
  }

  bool has_lower = false;
  bool has_upper = false;
  Price lower = 0;
  Price upper = 0;

  if (limit_up_price > 0) {
    has_upper = true;
    upper = limit_up_price;
  }
  if (limit_down_price > 0) {
    has_lower = true;
    lower = limit_down_price;
  }

  if (side == Side::kBuy) {
    if (limit_price > 0 && (!has_upper || limit_price < upper)) {
      has_upper = true;
      upper = limit_price;
    }
  } else {
    if (limit_price > 0 && (!has_lower || limit_price > lower)) {
      has_lower = true;
      lower = limit_price;
    }
  }

  // Align bounds inward so any price inside [aligned_lower, aligned_upper]
  // satisfies both the raw bounds and the tick grid.
  Price aligned_lower = 0;
  Price aligned_upper = 0;
  if (has_lower) {
    aligned_lower = CeilPriceToTick(lower, tick);
  }
  if (has_upper) {
    aligned_upper = FloorPriceToTick(upper, tick);
  }
  if (has_lower && has_upper && aligned_lower > aligned_upper) {
    throw std::invalid_argument(
        "no tick-aligned price satisfies the price bounds");
  }

  if (side == Side::kBuy) {
    if (has_upper && raw_price >= aligned_upper) {
      return aligned_upper;
    }
    if (has_lower && raw_price < aligned_lower) {
      return aligned_lower;
    }
    return FloorPriceToTick(raw_price, tick);
  }

  if (has_lower && raw_price <= aligned_lower) {
    return aligned_lower;
  }
  if (has_upper && raw_price > aligned_upper) {
    return aligned_upper;
  }
  return CeilPriceToTick(raw_price, tick);
}

// Compile-time verification of core rounding invariants.
static_assert(FloorPriceToTick(150) == 100);
static_assert(FloorPriceToTick(200) == 200);
static_assert(FloorPriceToTick(-150) == -200);
static_assert(FloorPriceToTick(-200) == -200);
static_assert(CeilPriceToTick(150) == 200);
static_assert(CeilPriceToTick(200) == 200);
static_assert(CeilPriceToTick(-150) == -100);
static_assert(CeilPriceToTick(-200) == -200);
static_assert(FloorPriceToTick(15, 10) == 10);
static_assert(CeilPriceToTick(15, 10) == 20);
static_assert(FloorPriceToTick(-15, 10) == -20);
static_assert(CeilPriceToTick(-15, 10) == -10);
static_assert(IsTickAligned(200));
static_assert(IsTickAligned(-200));
static_assert(!IsTickAligned(150));
static_assert(!IsTickAligned(100, 0));
static_assert(!IsTickAligned(100, -100));

}  // namespace algo
