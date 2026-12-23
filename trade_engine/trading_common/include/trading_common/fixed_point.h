#pragma once

#include <cstdint>
#include <limits>
#include <stdexcept>

#include "trading_common/types.h"

namespace trading {

inline constexpr Price kPriceScale = 10'000;
inline constexpr Price kPriceTick = 100;

enum class PriceLimitRate : std::int64_t {
  kTenPercent = 1'000,
  kTwentyPercent = 2'000,
};

// 将以元为单位的浮点数换算为四个小数位的定点价格。
constexpr Price ToFixedPrice(double value) {
  const double scaled = value * static_cast<double>(kPriceScale);
  const double limit = static_cast<double>(std::numeric_limits<Price>::max());
  if (scaled != scaled || scaled >= limit || scaled <= -limit) {
    throw std::overflow_error("price is outside the fixed-point range");
  }
  return static_cast<Price>(scaled >= 0.0 ? scaled + 0.5 : scaled - 0.5);
}

// 将定点价格换算为以元为单位的浮点数，仅供展示和测试使用。
constexpr double FromFixedPrice(Price price) {
  return static_cast<double>(price) / static_cast<double>(kPriceScale);
}

// 按最小价位四舍五入；正负价格均按远离零方向处理半价位。
constexpr Price RoundPriceToTick(Price price, Price tick = kPriceTick) {
  if (tick <= 0) {
    throw std::invalid_argument("price tick must be positive");
  }
  if (price >= 0) {
    if (price > std::numeric_limits<Price>::max() - tick / 2) {
      throw std::overflow_error("price rounding overflow");
    }
    return ((price + tick / 2) / tick) * tick;
  }
  if (price < std::numeric_limits<Price>::min() + tick / 2) {
    throw std::overflow_error("price rounding overflow");
  }
  return -(((-price) + tick / 2) / tick) * tick;
}

namespace detail {

constexpr Price CalculatePriceLimit(Price previous_close, PriceLimitRate rate,
                                    bool upward) {
  if (previous_close <= 0) {
    throw std::invalid_argument("previous close must be positive");
  }

  const auto basis_points = static_cast<Price>(rate);
  if (rate != PriceLimitRate::kTenPercent &&
      rate != PriceLimitRate::kTwentyPercent) {
    throw std::invalid_argument("unsupported price limit rate");
  }
  const Price multiplier =
      upward ? kPriceScale + basis_points : kPriceScale - basis_points;
  if (multiplier <= 0 ||
      previous_close >
          (std::numeric_limits<Price>::max() - kPriceScale / 2) / multiplier) {
    throw std::overflow_error("price limit calculation overflow");
  }

  const Price scaled = previous_close * multiplier;
  const Price rounded = (scaled + kPriceScale / 2) / kPriceScale;
  return RoundPriceToTick(rounded);
}

}  // namespace detail

// 计算涨停价，默认对应 A 股 10% 限制。
constexpr Price CalculateLimitUpPrice(
    Price previous_close, PriceLimitRate rate = PriceLimitRate::kTenPercent) {
  return detail::CalculatePriceLimit(previous_close, rate, true);
}

// 计算跌停价，默认对应 A 股 10% 限制。
constexpr Price CalculateLimitDownPrice(
    Price previous_close, PriceLimitRate rate = PriceLimitRate::kTenPercent) {
  return detail::CalculatePriceLimit(previous_close, rate, false);
}

static_assert(ToFixedPrice(0.1) + ToFixedPrice(0.2) == ToFixedPrice(0.3));
static_assert(ToFixedPrice(12.3456) == 123'456);
static_assert(FromFixedPrice(123'456) == 12.3456);
static_assert(CalculateLimitUpPrice(ToFixedPrice(10.0)) ==
              ToFixedPrice(11.0));
static_assert(CalculateLimitDownPrice(ToFixedPrice(10.0)) ==
              ToFixedPrice(9.0));

}  // namespace trading
