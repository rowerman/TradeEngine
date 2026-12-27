#pragma once

#include <cstdint>
#include <limits>
#include <stdexcept>

#include "margin/types.h"

namespace margin {

inline constexpr UInt128 kUInt128Max = ~UInt128{0};
inline constexpr UInt128 kInt128MinMagnitude = static_cast<UInt128>(kInt128Max) + 1;

[[nodiscard]] inline constexpr bool CheckedNarrowToInt64(Int128 value,
                                           std::int64_t& out) noexcept {
  if (value < static_cast<Int128>(std::numeric_limits<std::int64_t>::min()) ||
      value > static_cast<Int128>(std::numeric_limits<std::int64_t>::max())) {
    return false;
  }
  out = static_cast<std::int64_t>(value);
  return true;
}

[[nodiscard]] inline constexpr std::int64_t NarrowToInt64(Int128 value) {
  std::int64_t out = 0;
  if (!CheckedNarrowToInt64(value, out)) {
    throw std::overflow_error("value outside int64_t range");
  }
  return out;
}

[[nodiscard]] inline constexpr bool CheckedFromTradingPrice(trading::Price price,
                                              Price& out) noexcept {
  const Int128 scaled =
      static_cast<Int128>(price) * static_cast<Int128>(kScaleConversionFactor);
  return CheckedNarrowToInt64(scaled, out);
}

[[nodiscard]] inline constexpr Price FromTradingPrice(trading::Price price) {
  Price out = 0;
  if (!CheckedFromTradingPrice(price, out)) {
    throw std::overflow_error("trading price scaling overflow");
  }
  return out;
}

[[nodiscard]] inline constexpr bool CheckedToTradingPriceExact(Price price,
                                                 trading::Price& out) noexcept {
  if (price % kScaleConversionFactor != 0) {
    return false;
  }
  out = price / kScaleConversionFactor;
  return true;
}

[[nodiscard]] inline constexpr trading::Price ToTradingPriceExact(Price price) {
  if (price % kScaleConversionFactor != 0) {
    throw std::invalid_argument(
        "clearing price is not an exact multiple of the conversion factor");
  }
  return price / kScaleConversionFactor;
}

// Returns magnitude as an unsigned value without negating kInt128Min.
[[nodiscard]] inline constexpr UInt128 MagnitudeAsUnsigned(Int128 value) noexcept {
  const UInt128 bits = static_cast<UInt128>(value);
  return value < 0 ? UInt128{0} - bits : bits;
}

[[nodiscard]] inline constexpr bool CheckedMul128(Int128 a, Int128 b, Int128& out) noexcept {
  if (a == 0 || b == 0) {
    out = 0;
    return true;
  }
  if (a == 1) {
    out = b;
    return true;
  }
  if (b == 1) {
    out = a;
    return true;
  }
  if (a == -1) {
    if (b == kInt128Min) {
      return false;
    }
    out = -b;
    return true;
  }
  if (b == -1) {
    if (a == kInt128Min) {
      return false;
    }
    out = -a;
    return true;
  }

  const UInt128 ua = MagnitudeAsUnsigned(a);
  const UInt128 ub = MagnitudeAsUnsigned(b);
  if (ua > kUInt128Max / ub) {
    return false;
  }
  const UInt128 product = ua * ub;
  const bool negative = (a < 0) != (b < 0);
  if (negative) {
    if (product > kInt128MinMagnitude) {
      return false;
    }
    if (product == kInt128MinMagnitude) {
      out = kInt128Min;
    } else {
      out = -static_cast<Int128>(product);
    }
    return true;
  }
  if (product > static_cast<UInt128>(kInt128Max)) {
    return false;
  }
  out = static_cast<Int128>(product);
  return true;
}

[[nodiscard]] inline constexpr Int128 DivRoundDown(Int128 numerator, Int128 denominator) {
  if (denominator == 0) {
    throw std::invalid_argument("division by zero");
  }
  if (numerator == kInt128Min && denominator == -1) {
    throw std::overflow_error("division overflow");
  }
  Int128 quotient = numerator / denominator;
  const Int128 remainder = numerator % denominator;
  // C++ truncates toward zero; floor differs only when remainder sign and
  // denominator sign are opposite.
  if (remainder != 0 && (remainder < 0) != (denominator < 0)) {
    quotient -= 1;
  }
  return quotient;
}

[[nodiscard]] inline constexpr Int128 DivRoundUp(Int128 numerator, Int128 denominator) {
  if (denominator == 0) {
    throw std::invalid_argument("division by zero");
  }
  if (numerator == kInt128Min && denominator == -1) {
    throw std::overflow_error("division overflow");
  }
  Int128 quotient = numerator / denominator;
  const Int128 remainder = numerator % denominator;
  // Ceil differs from truncation only when remainder sign matches denominator.
  if (remainder != 0 && (remainder < 0) == (denominator < 0)) {
    quotient += 1;
  }
  return quotient;
}

[[nodiscard]] inline constexpr Int128 MulDivRoundDown(Int128 a, Int128 b, Int128 denominator) {
  if (denominator == 0) {
    throw std::invalid_argument("division by zero");
  }
  // Intermediate product a * b must fit in Int128 (no 256-bit widening).
  Int128 product = 0;
  if (!CheckedMul128(a, b, product)) {
    throw std::overflow_error("128-bit multiplication overflow");
  }
  return DivRoundDown(product, denominator);
}

[[nodiscard]] inline constexpr Int128 MulDivRoundUp(Int128 a, Int128 b, Int128 denominator) {
  if (denominator == 0) {
    throw std::invalid_argument("division by zero");
  }
  // Intermediate product a * b must fit in Int128 (no 256-bit widening).
  Int128 product = 0;
  if (!CheckedMul128(a, b, product)) {
    throw std::overflow_error("128-bit multiplication overflow");
  }
  return DivRoundUp(product, denominator);
}

[[nodiscard]] inline constexpr Amount MulDivToAmountRoundDown(Int128 a, Int128 b,
                                                Int128 denominator) {
  return NarrowToInt64(MulDivRoundDown(a, b, denominator));
}

[[nodiscard]] inline constexpr Amount MulDivToAmountRoundUp(Int128 a, Int128 b,
                                              Int128 denominator) {
  return NarrowToInt64(MulDivRoundUp(a, b, denominator));
}

static_assert(DivRoundDown(7, 2) == 3);
static_assert(DivRoundDown(-7, 2) == -4);
static_assert(DivRoundUp(7, 2) == 4);
static_assert(DivRoundUp(-7, 2) == -3);
static_assert(MulDivRoundDown(3, 5, 2) == 7);
static_assert(MulDivRoundUp(3, 5, 2) == 8);
static_assert(MulDivToAmountRoundUp(100'000 * kClearingScale, 10'000,
                                    kClearingScale) == 1'000'000'000);

}  // namespace margin
