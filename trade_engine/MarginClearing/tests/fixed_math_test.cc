#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <stdexcept>

#include "margin/fixed_math.h"
#include "margin/types.h"

namespace {

using margin::Amount;
using margin::Bps;
using margin::CheckedFromTradingPrice;
using margin::CheckedMul128;
using margin::CheckedNarrowToInt64;
using margin::CheckedToTradingPriceExact;
using margin::DivRoundDown;
using margin::DivRoundUp;
using margin::FromTradingPrice;
using margin::InstrumentSpec;
using margin::Int128;
using margin::kClearingScale;
using margin::kInt128Max;
using margin::kInt128Min;
using margin::kScaleConversionFactor;
using margin::kBpsScale;
using margin::MulDivRoundDown;
using margin::MulDivRoundUp;
using margin::MulDivToAmountRoundDown;
using margin::MulDivToAmountRoundUp;
using margin::NarrowToInt64;
using margin::Price;
using margin::ToTradingPriceExact;

// Compile-time validation checks.
constexpr bool ConstexprDivDownAllSigns() {
  return DivRoundDown(7, 2) == 3 && DivRoundDown(-7, 2) == -4 &&
         DivRoundDown(7, -2) == -4 && DivRoundDown(-7, -2) == 3;
}
constexpr bool ConstexprDivUpAllSigns() {
  return DivRoundUp(7, 2) == 4 && DivRoundUp(-7, 2) == -3 &&
         DivRoundUp(7, -2) == -3 && DivRoundUp(-7, -2) == 4;
}
constexpr bool ConstexprMinCases() {
  return DivRoundDown(kInt128Min, 1) == kInt128Min &&
         DivRoundUp(kInt128Min, 1) == kInt128Min &&
         DivRoundDown(kInt128Min, 2) == kInt128Min / 2 &&
         DivRoundUp(kInt128Min, 2) == kInt128Min / 2 &&
         DivRoundDown(kInt128Min, 3) == kInt128Min / 3 - 1 &&
         DivRoundUp(kInt128Min, 3) == kInt128Min / 3;
}
constexpr bool ConstexprMulDiv() {
  return MulDivRoundDown(3, 5, 2) == 7 && MulDivRoundUp(3, 5, 2) == 8 &&
         MulDivRoundDown(-3, 5, 2) == -8 && MulDivRoundUp(-3, 5, 2) == -7;
}
constexpr bool ConstexprInstrumentSpecValid() {
  InstrumentSpec spec{};
  return spec.IsValid();
}
constexpr bool ConstexprNarrowSucceeds() {
  std::int64_t out = 0;
  return CheckedNarrowToInt64(42, out) && out == 42;
}
constexpr bool ConstexprNarrowRejectsOverflow() {
  std::int64_t out = 0;
  const Int128 too_big =
      static_cast<Int128>(std::numeric_limits<std::int64_t>::max()) + 1;
  return !CheckedNarrowToInt64(too_big, out);
}
constexpr bool ConstexprMulOverflowDetected() {
  Int128 out = 0;
  return !CheckedMul128(kInt128Min, -1, out) &&
         !CheckedMul128(kInt128Min, 2, out) &&
         CheckedMul128(kInt128Min, 1, out) && out == kInt128Min;
}
constexpr bool ConstexprFromTradingPriceRoundTrip() {
  Price out = 0;
  return CheckedFromTradingPrice(123'456, out) &&
         out == static_cast<Price>(123'456) * kScaleConversionFactor;
}
static_assert(ConstexprDivDownAllSigns());
static_assert(ConstexprDivUpAllSigns());
static_assert(ConstexprMinCases());
static_assert(ConstexprMulDiv());
static_assert(ConstexprInstrumentSpecValid());
static_assert(ConstexprNarrowSucceeds());
static_assert(ConstexprNarrowRejectsOverflow());
static_assert(ConstexprMulOverflowDetected());
static_assert(ConstexprFromTradingPriceRoundTrip());
static_assert(kClearingScale == 100'000'000);
static_assert(kScaleConversionFactor == 10'000);
static_assert(kBpsScale == 10'000);
static_assert(kClearingScale == kScaleConversionFactor * 10'000);

TEST(FixedMathConstantsTest, ScaleConstantsAreFrozen) {
  EXPECT_EQ(kClearingScale, 100'000'000);
  EXPECT_EQ(kScaleConversionFactor, 10'000);
  EXPECT_EQ(kBpsScale, 10'000);
  EXPECT_EQ(kClearingScale % trading::kPriceScale, 0);
  EXPECT_EQ(kClearingScale, trading::kPriceScale * kScaleConversionFactor);
}

TEST(InstrumentSpecTest, ValidPerpetual) {
  InstrumentSpec spec{};
  spec.symbol_id = 1;
  spec.asset_class = margin::AssetClass::kPerpetual;
  spec.settlement_cycle = margin::SettlementCycleType::kTPlusZero;
  spec.contract_multiplier = kClearingScale;
  spec.qty_step = 1;
  spec.price_tick = 1;
  spec.maker_fee_bps = 2;
  spec.taker_fee_bps = 5;
  spec.is_linear = true;
  EXPECT_TRUE(spec.IsValid());
}

TEST(InstrumentSpecTest, ValidFutures) {
  InstrumentSpec spec{};
  spec.asset_class = margin::AssetClass::kFutures;
  spec.settlement_cycle = margin::SettlementCycleType::kTPlusZero;
  EXPECT_TRUE(spec.IsValid());
}

TEST(InstrumentSpecTest, ValidMarginEquityWithTPlusOne) {
  InstrumentSpec spec{};
  spec.asset_class = margin::AssetClass::kMarginEquity;
  spec.settlement_cycle = margin::SettlementCycleType::kTPlusOne;
  EXPECT_TRUE(spec.IsValid());
}

TEST(InstrumentSpecTest, InvalidContractMultiplier) {
  InstrumentSpec spec{};
  spec.contract_multiplier = 0;
  EXPECT_FALSE(spec.IsValid());
  spec.contract_multiplier = -1;
  EXPECT_FALSE(spec.IsValid());
}

TEST(InstrumentSpecTest, InvalidQtyStep) {
  InstrumentSpec spec{};
  spec.qty_step = 0;
  EXPECT_FALSE(spec.IsValid());
  spec.qty_step = -1;
  EXPECT_FALSE(spec.IsValid());
}

TEST(InstrumentSpecTest, InvalidPriceTick) {
  InstrumentSpec spec{};
  spec.price_tick = 0;
  EXPECT_FALSE(spec.IsValid());
  spec.price_tick = -1;
  EXPECT_FALSE(spec.IsValid());
}

TEST(InstrumentSpecTest, InvalidFees) {
  InstrumentSpec spec{};
  spec.maker_fee_bps = -1;
  EXPECT_FALSE(spec.IsValid());
  spec.maker_fee_bps = 0;
  spec.taker_fee_bps = -1;
  EXPECT_FALSE(spec.IsValid());
}

TEST(InstrumentSpecTest, InvalidFeesAtOrAboveBpsScale) {
  InstrumentSpec spec{};
  spec.maker_fee_bps = kBpsScale;
  EXPECT_FALSE(spec.IsValid());
  spec.maker_fee_bps = kBpsScale + 1;
  EXPECT_FALSE(spec.IsValid());
  spec.maker_fee_bps = 0;
  spec.taker_fee_bps = kBpsScale;
  EXPECT_FALSE(spec.IsValid());
  spec.taker_fee_bps = kBpsScale + 1;
  EXPECT_FALSE(spec.IsValid());
  spec.taker_fee_bps = kBpsScale - 1;
  EXPECT_TRUE(spec.IsValid());
}

TEST(InstrumentSpecTest, InvalidEnumCasts) {
  InstrumentSpec bad_asset{};
  bad_asset.asset_class = static_cast<margin::AssetClass>(99);
  EXPECT_FALSE(bad_asset.IsValid());

  InstrumentSpec bad_cycle{};
  bad_cycle.settlement_cycle = static_cast<margin::SettlementCycleType>(99);
  EXPECT_FALSE(bad_cycle.IsValid());

  InstrumentSpec bad_equity_asset{};
  bad_equity_asset.asset_class = static_cast<margin::AssetClass>(99);
  bad_equity_asset.settlement_cycle = margin::SettlementCycleType::kTPlusOne;
  EXPECT_FALSE(bad_equity_asset.IsValid());
}

TEST(InstrumentSpecTest, InvalidNonLinear) {
  InstrumentSpec spec{};
  spec.is_linear = false;
  EXPECT_FALSE(spec.IsValid());
}

TEST(InstrumentSpecTest, InvalidSettlementCycleCombinations) {
  InstrumentSpec equity_t0{};
  equity_t0.asset_class = margin::AssetClass::kMarginEquity;
  equity_t0.settlement_cycle = margin::SettlementCycleType::kTPlusZero;
  EXPECT_FALSE(equity_t0.IsValid());

  InstrumentSpec derivative_t1{};
  derivative_t1.asset_class = margin::AssetClass::kPerpetual;
  derivative_t1.settlement_cycle = margin::SettlementCycleType::kTPlusOne;
  EXPECT_FALSE(derivative_t1.IsValid());

  InstrumentSpec futures_t1{};
  futures_t1.asset_class = margin::AssetClass::kFutures;
  futures_t1.settlement_cycle = margin::SettlementCycleType::kTPlusOne;
  EXPECT_FALSE(futures_t1.IsValid());
}

TEST(ScaleConversionTest, LosslessRoundTrip) {
  const trading::Price samples[] = {0, 1, -1, 123'456, -123'456,
                                    922'337'203'685'477,
                                    -922'337'203'685'477};
  for (const trading::Price p : samples) {
    const Price scaled = FromTradingPrice(p);
    EXPECT_EQ(scaled, static_cast<Price>(p) * kScaleConversionFactor);
    EXPECT_EQ(ToTradingPriceExact(scaled), p);
    trading::Price back = 0;
    EXPECT_TRUE(CheckedToTradingPriceExact(scaled, back));
    EXPECT_EQ(back, p);
  }
}

TEST(ScaleConversionTest, ZeroRoundTrips) {
  Price scaled = 0;
  EXPECT_TRUE(CheckedFromTradingPrice(0, scaled));
  EXPECT_EQ(scaled, 0);
  EXPECT_EQ(ToTradingPriceExact(0), 0);
}

TEST(ScaleConversionTest, ExactBounds) {
  const auto i64_max = std::numeric_limits<std::int64_t>::max();
  const auto i64_min = std::numeric_limits<std::int64_t>::min();
  trading::Price out = 0;

  const Price max_exact =
      (i64_max / kScaleConversionFactor) * kScaleConversionFactor;
  EXPECT_TRUE(CheckedToTradingPriceExact(max_exact, out));
  EXPECT_EQ(out, i64_max / kScaleConversionFactor);

  const Price min_exact =
      (i64_min / kScaleConversionFactor) * kScaleConversionFactor;
  EXPECT_TRUE(CheckedToTradingPriceExact(min_exact, out));
  EXPECT_EQ(out, i64_min / kScaleConversionFactor);

  EXPECT_FALSE(CheckedToTradingPriceExact(i64_max, out));
  EXPECT_FALSE(CheckedToTradingPriceExact(i64_min, out));
}

TEST(ScaleConversionTest, NonExactRejection) {
  trading::Price out = 0;
  EXPECT_FALSE(CheckedToTradingPriceExact(1, out));
  EXPECT_FALSE(CheckedToTradingPriceExact(-1, out));
  EXPECT_FALSE(CheckedToTradingPriceExact(kClearingScale - 1, out));
  EXPECT_THROW(static_cast<void>(ToTradingPriceExact(1)), std::invalid_argument);
  EXPECT_THROW(static_cast<void>(ToTradingPriceExact(-999)), std::invalid_argument);
}

TEST(ScaleConversionTest, FromTradingPriceOverflowBoundaries) {
  const auto i64_max = std::numeric_limits<std::int64_t>::max();
  const auto i64_min = std::numeric_limits<std::int64_t>::min();

  Price out = 0;
  EXPECT_FALSE(CheckedFromTradingPrice(i64_max, out));
  EXPECT_FALSE(CheckedFromTradingPrice(i64_min, out));
  EXPECT_THROW(static_cast<void>(FromTradingPrice(i64_max)), std::overflow_error);
  EXPECT_THROW(static_cast<void>(FromTradingPrice(i64_min)), std::overflow_error);

  const trading::Price max_input = i64_max / kScaleConversionFactor;
  Price scaled = 0;
  EXPECT_TRUE(CheckedFromTradingPrice(max_input, scaled));
  EXPECT_EQ(scaled, max_input * kScaleConversionFactor);

  const trading::Price min_input = i64_min / kScaleConversionFactor;
  EXPECT_TRUE(CheckedFromTradingPrice(min_input, scaled));
  EXPECT_EQ(scaled, min_input * kScaleConversionFactor);

  // One step beyond the representable limit must be rejected.
  EXPECT_FALSE(CheckedFromTradingPrice(max_input + 1, out));
  EXPECT_FALSE(CheckedFromTradingPrice(min_input - 1, out));
}

TEST(NarrowToInt64Test, Boundaries) {
  std::int64_t out = 0;
  EXPECT_TRUE(CheckedNarrowToInt64(
      static_cast<Int128>(std::numeric_limits<std::int64_t>::max()), out));
  EXPECT_EQ(out, std::numeric_limits<std::int64_t>::max());

  EXPECT_TRUE(CheckedNarrowToInt64(
      static_cast<Int128>(std::numeric_limits<std::int64_t>::min()), out));
  EXPECT_EQ(out, std::numeric_limits<std::int64_t>::min());

  EXPECT_FALSE(CheckedNarrowToInt64(
      static_cast<Int128>(std::numeric_limits<std::int64_t>::max()) + 1, out));
  EXPECT_FALSE(CheckedNarrowToInt64(
      static_cast<Int128>(std::numeric_limits<std::int64_t>::min()) - 1, out));

  EXPECT_EQ(NarrowToInt64(static_cast<Int128>(std::numeric_limits<std::int64_t>::max())),
            std::numeric_limits<std::int64_t>::max());
  EXPECT_EQ(NarrowToInt64(static_cast<Int128>(std::numeric_limits<std::int64_t>::min())),
            std::numeric_limits<std::int64_t>::min());
  EXPECT_THROW(static_cast<void>(
      NarrowToInt64(
          static_cast<Int128>(std::numeric_limits<std::int64_t>::max()) + 1)),
      std::overflow_error);
  EXPECT_THROW(static_cast<void>(
      NarrowToInt64(
          static_cast<Int128>(std::numeric_limits<std::int64_t>::min()) - 1)),
      std::overflow_error);
}

TEST(CheckedMul128Test, SignCombinationsAndBoundaries) {
  Int128 out = 0;
  EXPECT_TRUE(CheckedMul128(0, kInt128Min, out));
  EXPECT_TRUE(out == 0);
  EXPECT_TRUE(CheckedMul128(kInt128Min, 0, out));
  EXPECT_TRUE(out == 0);
  EXPECT_TRUE(CheckedMul128(1, kInt128Min, out));
  EXPECT_TRUE(out == kInt128Min);
  EXPECT_TRUE(CheckedMul128(kInt128Min, 1, out));
  EXPECT_TRUE(out == kInt128Min);
  EXPECT_FALSE(CheckedMul128(-1, kInt128Min, out));
  EXPECT_FALSE(CheckedMul128(kInt128Min, -1, out));
  EXPECT_TRUE(CheckedMul128(-1, kInt128Max, out));
  EXPECT_TRUE(out == kInt128Min + 1);
  EXPECT_TRUE(CheckedMul128(kInt128Max, 1, out));
  EXPECT_TRUE(out == kInt128Max);
  EXPECT_FALSE(CheckedMul128(kInt128Max, 2, out));
  EXPECT_FALSE(CheckedMul128(kInt128Max, -2, out));
  EXPECT_FALSE(CheckedMul128(kInt128Min, 2, out));
  EXPECT_FALSE(CheckedMul128(kInt128Min, -2, out));

  // (-2) * 2^126 == kInt128Min exactly; (-2) * (-2^126) == 2^127 overflows.
  const Int128 positive_half = -(kInt128Min / 2);
  EXPECT_TRUE(CheckedMul128(-2, positive_half, out));
  EXPECT_TRUE(out == kInt128Min);
  EXPECT_FALSE(CheckedMul128(-3, positive_half, out));
  EXPECT_FALSE(CheckedMul128(-2, kInt128Min / 2, out));

  // Extreme products must be rejected and leave out unchanged.
  out = 12345;
  EXPECT_FALSE(CheckedMul128(kInt128Min, kInt128Min, out));
  EXPECT_TRUE(out == 12345);
  EXPECT_FALSE(CheckedMul128(kInt128Max, kInt128Max, out));
  EXPECT_TRUE(out == 12345);
  EXPECT_FALSE(CheckedMul128(kInt128Min, kInt128Max, out));
  EXPECT_TRUE(out == 12345);
  EXPECT_TRUE(CheckedMul128(kInt128Max, -1, out));
  EXPECT_TRUE(out == kInt128Min + 1);

  EXPECT_TRUE(CheckedMul128(-12345, 6789, out));
  EXPECT_TRUE(out == -12345 * 6789);
  EXPECT_TRUE(CheckedMul128(-12345, -6789, out));
  EXPECT_TRUE(out == 12345 * 6789);
}

TEST(DivRoundTest, AllSignCombinations) {
  // Exact multiples behave identically for both directions.
  EXPECT_EQ(DivRoundDown(8, 2), 4);
  EXPECT_EQ(DivRoundUp(8, 2), 4);
  EXPECT_EQ(DivRoundDown(-8, 2), -4);
  EXPECT_EQ(DivRoundUp(-8, 2), -4);
  EXPECT_EQ(DivRoundDown(8, -2), -4);
  EXPECT_EQ(DivRoundUp(8, -2), -4);
  EXPECT_EQ(DivRoundDown(-8, -2), 4);
  EXPECT_EQ(DivRoundUp(-8, -2), 4);

  // +/+
  EXPECT_EQ(DivRoundDown(7, 2), 3);
  EXPECT_EQ(DivRoundUp(7, 2), 4);
  // -/+
  EXPECT_EQ(DivRoundDown(-7, 2), -4);
  EXPECT_EQ(DivRoundUp(-7, 2), -3);
  // +/-
  EXPECT_EQ(DivRoundDown(7, -2), -4);
  EXPECT_EQ(DivRoundUp(7, -2), -3);
  // -/-
  EXPECT_EQ(DivRoundDown(-7, -2), 3);
  EXPECT_EQ(DivRoundUp(-7, -2), 4);

  // Zero numerator.
  EXPECT_EQ(DivRoundDown(0, 5), 0);
  EXPECT_EQ(DivRoundUp(0, 5), 0);
  EXPECT_EQ(DivRoundDown(0, -5), 0);
  EXPECT_EQ(DivRoundUp(0, -5), 0);
}

TEST(DivRoundTest, ZeroDenominatorThrows) {
  EXPECT_THROW(static_cast<void>(DivRoundDown(1, 0)), std::invalid_argument);
  EXPECT_THROW(static_cast<void>(DivRoundUp(1, 0)), std::invalid_argument);
  EXPECT_THROW(static_cast<void>(DivRoundDown(0, 0)), std::invalid_argument);
  EXPECT_THROW(static_cast<void>(DivRoundUp(0, 0)), std::invalid_argument);
}

TEST(DivRoundTest, MinNumeratorCases) {
  EXPECT_THROW(static_cast<void>(DivRoundDown(kInt128Min, -1)), std::overflow_error);
  EXPECT_THROW(static_cast<void>(DivRoundUp(kInt128Min, -1)), std::overflow_error);

  EXPECT_EQ(DivRoundDown(kInt128Min, 1), kInt128Min);
  EXPECT_EQ(DivRoundUp(kInt128Min, 1), kInt128Min);

  EXPECT_EQ(DivRoundDown(kInt128Min, 2), kInt128Min / 2);
  EXPECT_EQ(DivRoundUp(kInt128Min, 2), kInt128Min / 2);

  const Int128 trunc = kInt128Min / 3;
  EXPECT_EQ(DivRoundDown(kInt128Min, 3), trunc - 1);
  EXPECT_EQ(DivRoundUp(kInt128Min, 3), trunc);

  EXPECT_EQ(DivRoundDown(kInt128Min, -2), kInt128Min / -2);
  EXPECT_EQ(DivRoundUp(kInt128Min, -2), kInt128Min / -2);

  // kInt128Min / -3 is positive with negative remainder: truncation is floor.
  const Int128 trunc_neg3 = kInt128Min / -3;
  EXPECT_EQ(DivRoundDown(kInt128Min, -3), trunc_neg3);
  EXPECT_EQ(DivRoundUp(kInt128Min, -3), trunc_neg3 + 1);

  EXPECT_EQ(DivRoundDown(kInt128Min, kInt128Max), -2);
  EXPECT_EQ(DivRoundUp(kInt128Min, kInt128Max), -1);

  EXPECT_EQ(DivRoundDown(kInt128Max, kInt128Min), -1);
  EXPECT_EQ(DivRoundUp(kInt128Max, kInt128Min), 0);

  EXPECT_EQ(DivRoundDown(kInt128Max, -1), kInt128Min + 1);
  EXPECT_EQ(DivRoundUp(kInt128Max, -1), kInt128Min + 1);
  EXPECT_EQ(DivRoundDown(kInt128Min, kInt128Min), 1);
  EXPECT_EQ(DivRoundUp(kInt128Min, kInt128Min), 1);

  EXPECT_EQ(DivRoundDown(1, kInt128Min), -1);
  EXPECT_EQ(DivRoundUp(1, kInt128Min), 0);
  EXPECT_EQ(DivRoundDown(-1, kInt128Min), 0);
  EXPECT_EQ(DivRoundUp(-1, kInt128Min), 1);
}

TEST(MulDivTest, LargeNotionalAvoidsInt64Overflow) {
  // price = 100,000 * 1e8, qty = 10,000, multiplier = 1e8.
  const Price price = 100'000 * kClearingScale;
  const auto qty = static_cast<Int128>(10'000);
  const Int128 multiplier = kClearingScale;

  // price * qty fits int64 (1e17), but (price * qty) * multiplier does not
  // (1e25); the 128-bit intermediate must handle it exactly.
  const Int128 price_times_qty = static_cast<Int128>(price) * qty;
  ASSERT_TRUE(price_times_qty == static_cast<Int128>(100'000'000'000'000'000LL));
  const Amount notional = MulDivToAmountRoundDown(
      price_times_qty, multiplier, static_cast<Int128>(kClearingScale));
  EXPECT_EQ(notional, 100'000'000'000'000'000LL);
  EXPECT_EQ(MulDivToAmountRoundUp(price_times_qty, multiplier,
                                  static_cast<Int128>(kClearingScale)),
            100'000'000'000'000'000LL);

  // Direct 128-bit result comparison: product is price * qty * multiplier
  // (1e25) before dividing by kClearingScale.
  EXPECT_TRUE(MulDivRoundDown(static_cast<Int128>(price), qty * multiplier,
                              static_cast<Int128>(kClearingScale)) ==
              static_cast<Int128>(100'000'000'000'000'000LL));
  EXPECT_TRUE(MulDivRoundUp(static_cast<Int128>(price), qty * multiplier,
                            static_cast<Int128>(kClearingScale)) ==
              static_cast<Int128>(100'000'000'000'000'000LL));
}

TEST(MulDivTest, LargeNonExactNotionalRounding) {
  // Product 2^62 * 8 = 2^65 exceeds INT64_MAX, but the divided results fit.
  const Int128 a = static_cast<Int128>(1) << 62;
  const Int128 b = 8;
  const Amount down = MulDivToAmountRoundDown(a, b, 5);
  const Amount up = MulDivToAmountRoundUp(a, b, 5);
  EXPECT_EQ(up - down, 1);
  EXPECT_EQ(down, static_cast<Amount>((a * b) / 5));
  EXPECT_EQ(up, down + 1);
}

TEST(MulDivTest, ZeroDenominatorCheckedBeforeProductOverflow) {
  EXPECT_THROW(static_cast<void>(MulDivRoundDown(kInt128Max, 2, 0)), std::invalid_argument);
  EXPECT_THROW(static_cast<void>(MulDivRoundUp(kInt128Max, 2, 0)), std::invalid_argument);
}

TEST(MulDivTest, NegativeAndSignRounding) {
  EXPECT_EQ(MulDivToAmountRoundDown(7, 1, 2), 3);
  EXPECT_EQ(MulDivToAmountRoundUp(7, 1, 2), 4);
  EXPECT_EQ(MulDivToAmountRoundDown(-7, 1, 2), -4);
  EXPECT_EQ(MulDivToAmountRoundUp(-7, 1, 2), -3);
  EXPECT_EQ(MulDivToAmountRoundDown(7, 1, -2), -4);
  EXPECT_EQ(MulDivToAmountRoundUp(7, 1, -2), -3);
  EXPECT_EQ(MulDivToAmountRoundDown(-7, 1, -2), 3);
  EXPECT_EQ(MulDivToAmountRoundUp(-7, 1, -2), 4);
  EXPECT_EQ(MulDivToAmountRoundDown(-7, -1, 2), 3);
  EXPECT_EQ(MulDivToAmountRoundUp(-7, -1, 2), 4);

  // Zero product and zero denominator handling.
  EXPECT_EQ(MulDivToAmountRoundDown(0, kInt128Min, 7), 0);
  EXPECT_EQ(MulDivToAmountRoundUp(0, kInt128Min, -7), 0);
  EXPECT_THROW(static_cast<void>(MulDivRoundDown(1, 1, 0)), std::invalid_argument);
  EXPECT_THROW(static_cast<void>(MulDivRoundUp(1, 1, 0)), std::invalid_argument);
}

TEST(MulDivTest, OverflowThrows) {
  EXPECT_THROW(static_cast<void>(MulDivRoundDown(kInt128Max, 2, 1)), std::overflow_error);
  EXPECT_THROW(static_cast<void>(MulDivRoundUp(kInt128Max, 2, 1)), std::overflow_error);
  EXPECT_THROW(static_cast<void>(MulDivRoundDown(kInt128Min, -1, 1)), std::overflow_error);
  EXPECT_THROW(static_cast<void>(MulDivRoundUp(kInt128Min, -1, 1)), std::overflow_error);
  EXPECT_THROW(static_cast<void>(MulDivRoundDown(kInt128Min, 2, 1)), std::overflow_error);
  EXPECT_THROW(static_cast<void>(MulDivRoundUp(kInt128Max, -2, 1)), std::overflow_error);

  // Narrowing overflow after a valid 128-bit division.
  EXPECT_THROW(static_cast<void>(MulDivToAmountRoundDown(kInt128Max, 1, 1)), std::overflow_error);
  EXPECT_THROW(static_cast<void>(MulDivToAmountRoundUp(kInt128Min, 1, 1)), std::overflow_error);
  EXPECT_THROW(static_cast<void>(
      MulDivToAmountRoundDown(
          static_cast<Int128>(std::numeric_limits<std::int64_t>::max()) + 1, 1,
          1)),
      std::overflow_error);
  EXPECT_THROW(static_cast<void>(
      MulDivToAmountRoundUp(
          static_cast<Int128>(std::numeric_limits<std::int64_t>::min()) - 1, 1,
          1)),
      std::overflow_error);
  EXPECT_THROW(static_cast<void>(MulDivToAmountRoundDown(1, 1, 0)), std::invalid_argument);
  EXPECT_THROW(static_cast<void>(MulDivToAmountRoundUp(1, 1, 0)), std::invalid_argument);
}

TEST(FixedMathTest, ConstexprEvaluationWorks) {
  static_assert(DivRoundDown(7, 2) == 3);
  static_assert(DivRoundDown(-7, 2) == -4);
  static_assert(DivRoundUp(7, 2) == 4);
  static_assert(DivRoundUp(-7, 2) == -3);
  static_assert(MulDivRoundDown(3, 5, 2) == 7);
  static_assert(MulDivRoundUp(3, 5, 2) == 8);
  static_assert(DivRoundDown(kInt128Min, 3) == kInt128Min / 3 - 1);
  static_assert(MulDivToAmountRoundUp(7, 1, 2) == 4);
  SUCCEED();
}

}  // namespace
