#pragma once

#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>

#include "trading_common/fixed_point.h"
#include "trading_common/types.h"

namespace backtest {

// Conservative tick alignment helpers. Unlike trading::RoundPriceToTick, these
// never round small slippage to zero: buys align up to the next tick and sells
// align down to the previous tick. Non-positive ticks leave the price
// unaligned; overflow saturates at the Price limits.
inline constexpr trading::Price CeilPriceToTick(
    trading::Price price, trading::Price tick = trading::kPriceTick) noexcept {
  if (tick <= 0) {
    return price;
  }
  if (price >= 0) {
    const trading::Price rem = price % tick;
    if (rem == 0) {
      return price;
    }
    const trading::Price bump = tick - rem;
    if (price > std::numeric_limits<trading::Price>::max() - bump) {
      return std::numeric_limits<trading::Price>::max();
    }
    return price + bump;
  }
  // Truncated division toward zero already rounds negative values up.
  return (price / tick) * tick;
}

inline constexpr trading::Price FloorPriceToTick(
    trading::Price price, trading::Price tick = trading::kPriceTick) noexcept {
  if (tick <= 0) {
    return price;
  }
  if (price >= 0) {
    return price - price % tick;
  }
  const trading::Price rem = price % tick;
  if (rem == 0) {
    return price;
  }
  const trading::Price truncated = price - rem;
  if (truncated < std::numeric_limits<trading::Price>::min() + tick) {
    return std::numeric_limits<trading::Price>::min();
  }
  return truncated - tick;
}

inline constexpr trading::Price AlignSlippagePriceToTick(
    trading::Side side, trading::Price price,
    trading::Price tick = trading::kPriceTick) noexcept {
  return side == trading::Side::kBuy ? CeilPriceToTick(price, tick)
                                     : FloorPriceToTick(price, tick);
}

enum class SlippageMode : std::uint8_t {
  kZero = 0,
  kFixedBps = 1,
  kSqrtImpact = 2,
};

struct SlippageConfig {
  SlippageMode mode{SlippageMode::kZero};
  double fixed_bps{0.0};  // basis points (1 bps = 1e-4); e.g. 5.0 = 5 bps
  double impact_coeff_k{0.5};  // k in k * sigma_bar * sqrt(q / ADV)
  // Conservative cap; also fallback when ADV == 0 in kSqrtImpact.
  double max_slippage_bps{100.0};
  trading::Price tick_size{trading::kPriceTick};
};

struct SlippageContext {
  trading::Qty order_qty{0};  // q (shares)
  trading::Qty adv{0};        // average daily volume; 0 triggers fallback cap
  double sigma_bar{0.0};      // per-bar return volatility (fraction)
};

class SlippageModel {
 public:
  explicit SlippageModel(SlippageConfig config = {}) noexcept
      : config_(config) {}

  const SlippageConfig& Config() const noexcept { return config_; }

  // Returns a guaranteed-finite, non-negative slippage fraction, clamped to
  // max_slippage_bps (the fallback when ADV <= 0 in kSqrtImpact). NaN/inf
  // inputs are sanitized so callers never observe non-finite values.
  double ComputeSlippageFraction(const SlippageContext& ctx) const noexcept;

  // Applies slippage conservatively: buys are ceiled and aligned up to the
  // next tick, sells are floored and aligned down to the previous tick, so any
  // positive slippage fraction moves the fill price by at least one tick.
  // With a zero fraction the exact base_price is returned. Sells are always
  // kept strictly positive. Returns std::nullopt for non-positive base_price
  // or tick_size.
  std::optional<trading::Price> ApplySlippage(
      trading::Side side, trading::Price base_price,
      const SlippageContext& ctx) const noexcept;

 private:
  SlippageConfig config_{};
};

}  // namespace backtest
