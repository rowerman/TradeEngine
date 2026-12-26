#include <gtest/gtest.h>

#include <limits>
#include <stdexcept>

#include "algo/price_utils.h"

namespace {

using algo::CeilPriceToTick;
using algo::ClampPriceToBounds;
using algo::FloorPriceToTick;
using algo::IsTickAligned;
using algo::Price;
using algo::Side;

constexpr Price kMax = std::numeric_limits<Price>::max();
constexpr Price kMin = std::numeric_limits<Price>::min();

TEST(PriceUtilsTest, FloorPositiveAndExactMultiples) {
  EXPECT_EQ(FloorPriceToTick(0), 0);
  EXPECT_EQ(FloorPriceToTick(100), 100);
  EXPECT_EQ(FloorPriceToTick(199), 100);
  EXPECT_EQ(FloorPriceToTick(200), 200);
  EXPECT_EQ(FloorPriceToTick(201), 200);
  EXPECT_EQ(FloorPriceToTick(1'050), 1'000);
  EXPECT_EQ(FloorPriceToTick(kMax), kMax / 100 * 100);
}

TEST(PriceUtilsTest, CeilPositiveAndExactMultiples) {
  EXPECT_EQ(CeilPriceToTick(0), 0);
  EXPECT_EQ(CeilPriceToTick(100), 100);
  EXPECT_EQ(CeilPriceToTick(101), 200);
  EXPECT_EQ(CeilPriceToTick(200), 200);
  EXPECT_EQ(CeilPriceToTick(201), 300);
  EXPECT_EQ(CeilPriceToTick(1'001), 1'100);
  EXPECT_EQ(CeilPriceToTick(kMax / 100 * 100), kMax / 100 * 100);
  // The next tick multiple above kMax/100*100 exceeds kMax.
  EXPECT_THROW(CeilPriceToTick(kMax - 1), std::overflow_error);
}

TEST(PriceUtilsTest, NegativePricesRoundDirectionally) {
  EXPECT_EQ(FloorPriceToTick(-1), -100);
  EXPECT_EQ(FloorPriceToTick(-100), -100);
  EXPECT_EQ(FloorPriceToTick(-101), -200);
  EXPECT_EQ(FloorPriceToTick(-199), -200);
  EXPECT_EQ(FloorPriceToTick(-200), -200);
  EXPECT_EQ(CeilPriceToTick(-1), 0);
  EXPECT_EQ(CeilPriceToTick(-100), -100);
  EXPECT_EQ(CeilPriceToTick(-101), -100);
  EXPECT_EQ(CeilPriceToTick(-199), -100);
  EXPECT_EQ(CeilPriceToTick(-200), -200);

  // Directionality invariants on arbitrary values.
  for (Price p = -1'000; p <= 1'000; p += 37) {
    const Price f = FloorPriceToTick(p);
    const Price c = CeilPriceToTick(p);
    EXPECT_LE(f, p);
    EXPECT_GE(c, p);
    EXPECT_TRUE(IsTickAligned(f));
    EXPECT_TRUE(IsTickAligned(c));
    EXPECT_LT(p - f, 100);
    EXPECT_LT(c - p, 100);
  }
}

TEST(PriceUtilsTest, NonDefaultTick) {
  EXPECT_EQ(FloorPriceToTick(15, 10), 10);
  EXPECT_EQ(FloorPriceToTick(-15, 10), -20);
  EXPECT_EQ(CeilPriceToTick(15, 10), 20);
  EXPECT_EQ(CeilPriceToTick(-15, 10), -10);
  EXPECT_EQ(FloorPriceToTick(7, 5), 5);
  EXPECT_EQ(CeilPriceToTick(7, 5), 10);
  EXPECT_EQ(FloorPriceToTick(10, 5), 10);
  EXPECT_EQ(FloorPriceToTick(123, 1), 123);
  EXPECT_EQ(CeilPriceToTick(-123, 1), -123);
}

TEST(PriceUtilsTest, InvalidTickThrows) {
  EXPECT_THROW(FloorPriceToTick(100, 0), std::invalid_argument);
  EXPECT_THROW(FloorPriceToTick(100, -100), std::invalid_argument);
  EXPECT_THROW(CeilPriceToTick(100, 0), std::invalid_argument);
  EXPECT_THROW(CeilPriceToTick(100, -1), std::invalid_argument);
}

TEST(PriceUtilsTest, OverflowGuards) {
  EXPECT_THROW(FloorPriceToTick(kMin, 100), std::overflow_error);
  EXPECT_THROW(FloorPriceToTick(kMin, 3), std::overflow_error);
  EXPECT_THROW(CeilPriceToTick(kMax, 100), std::overflow_error);
  EXPECT_THROW(CeilPriceToTick(kMax, 6), std::overflow_error);

  // Extreme values that remain representable must not throw.
  EXPECT_EQ(FloorPriceToTick(kMin, 1), kMin);
  EXPECT_EQ(FloorPriceToTick(kMin, 2), kMin);
  EXPECT_EQ(CeilPriceToTick(kMax, 1), kMax);
  EXPECT_EQ(CeilPriceToTick(kMax, 7), kMax);
  EXPECT_EQ(FloorPriceToTick(kMax, 100), kMax / 100 * 100);
  EXPECT_EQ(CeilPriceToTick(kMin, 100), kMin / 100 * 100);
}

TEST(PriceUtilsTest, IsTickAligned) {
  EXPECT_TRUE(IsTickAligned(0));
  EXPECT_TRUE(IsTickAligned(100));
  EXPECT_TRUE(IsTickAligned(-200));
  EXPECT_FALSE(IsTickAligned(150));
  EXPECT_FALSE(IsTickAligned(-150));
  EXPECT_TRUE(IsTickAligned(1'000, 100));
  EXPECT_TRUE(IsTickAligned(35, 5));
  EXPECT_FALSE(IsTickAligned(36, 5));
  EXPECT_FALSE(IsTickAligned(100, 0));
  EXPECT_FALSE(IsTickAligned(100, -100));
}

TEST(PriceUtilsTest, ClampBuyNeverExceedsLimitOrLimitUp) {
  // Buy with algo limit tighter than exchange limit_up.
  EXPECT_EQ(ClampPriceToBounds(1'250, Side::kBuy, 1'180, 1'450, 900), 1'100);

  // Buy with exchange limit_up tighter than algo limit.
  EXPECT_EQ(ClampPriceToBounds(1'450, Side::kBuy, 1'500, 1'380, 900), 1'300);

  // Buy at exact limits stays tick aligned.
  EXPECT_EQ(ClampPriceToBounds(1'100, Side::kBuy, 1'100, 1'450, 900), 1'100);

  // Buy raw below limit_down is raised to a valid tick-aligned price.
  EXPECT_EQ(ClampPriceToBounds(500, Side::kBuy, 0, 1'450, 900), 900);
  EXPECT_EQ(ClampPriceToBounds(500, Side::kBuy, 0, 1'450, 950), 1'000);

  // Buy raw rounds down (never rounds up past the cap).
  EXPECT_EQ(ClampPriceToBounds(1'099, Side::kBuy, 1'450, 1'450, 900), 1'000);
}

TEST(PriceUtilsTest, ClampSellNeverDropsBelowLimitOrLimitDown) {
  // Sell with algo limit higher than exchange limit_down.
  EXPECT_EQ(ClampPriceToBounds(850, Side::kSell, 950, 1'450, 800), 1'000);

  // Sell with exchange limit_down higher than algo limit.
  EXPECT_EQ(ClampPriceToBounds(750, Side::kSell, 0, 1'450, 900), 900);

  // Sell raw above limit_up is capped with floor rounding.
  EXPECT_EQ(ClampPriceToBounds(1'470, Side::kSell, 0, 1'430, 800), 1'400);
  // Unaligned limit_price 1450 raises the aligned lower bound to 1500.
  EXPECT_EQ(ClampPriceToBounds(1'470, Side::kSell, 1'450, 1'500, 800), 1'500);
  EXPECT_EQ(ClampPriceToBounds(1'470, Side::kSell, 1'400, 1'500, 800), 1'500);

  // Sell raw rounds up (never drops below limit due to rounding).
  EXPECT_EQ(ClampPriceToBounds(901, Side::kSell, 0, 1'450, 800), 1'000);
}

TEST(PriceUtilsTest, ClampLimitPriceZeroSentinel) {
  // limit_price == 0 means no algo hard limit but exchange limits still apply.
  EXPECT_EQ(ClampPriceToBounds(2'000, Side::kBuy, 0, 1'150, 800), 1'100);
  EXPECT_EQ(ClampPriceToBounds(500, Side::kSell, 0, 1'450, 850), 900);

  // No bounds at all: only directional rounding.
  EXPECT_EQ(ClampPriceToBounds(1'234, Side::kBuy, 0, 0, 0), 1'200);
  EXPECT_EQ(ClampPriceToBounds(1'201, Side::kSell, 0, 0, 0), 1'300);
}

TEST(PriceUtilsTest, ClampDegenerateBoundsThrow) {
  // Inverted exchange limits.
  EXPECT_THROW(ClampPriceToBounds(1'000, Side::kBuy, 0, 1'100, 1'200),
               std::invalid_argument);
  EXPECT_THROW(ClampPriceToBounds(1'000, Side::kSell, 0, 1'100, 1'200),
               std::invalid_argument);

  // Inverted algo/exchange combination: buy limit below limit_down.
  EXPECT_THROW(ClampPriceToBounds(1'000, Side::kBuy, 800, 1'100, 900),
               std::invalid_argument);
  // Sell limit above limit_up.
  EXPECT_THROW(ClampPriceToBounds(1'000, Side::kSell, 1'200, 1'100, 800),
               std::invalid_argument);

  // Bounds overlap in value space but no tick-aligned price exists inside.
  EXPECT_THROW(ClampPriceToBounds(1'000, Side::kBuy, 0, 1'080, 1'050),
               std::invalid_argument);
}

TEST(PriceUtilsTest, ClampInvalidTickThrows) {
  EXPECT_THROW(ClampPriceToBounds(100, Side::kBuy, 0, 0, 0, 0),
               std::invalid_argument);
  EXPECT_THROW(ClampPriceToBounds(100, Side::kSell, 0, 0, 0, -100),
               std::invalid_argument);
}

TEST(PriceUtilsTest, ClampNegativeAndNonDefaultTick) {
  EXPECT_EQ(ClampPriceToBounds(-150, Side::kBuy, 0, 0, 0, 100), -200);
  EXPECT_EQ(ClampPriceToBounds(-150, Side::kSell, 0, 0, 0, 100), -100);
  EXPECT_EQ(ClampPriceToBounds(15, Side::kBuy, 12, 18, 8, 5), 10);
  EXPECT_EQ(ClampPriceToBounds(15, Side::kSell, 12, 18, 8, 5), 15);
  EXPECT_EQ(ClampPriceToBounds(15, Side::kSell, 13, 18, 8, 5), 15);
  EXPECT_EQ(ClampPriceToBounds(7, Side::kBuy, 7, 18, 3, 5), 5);
  EXPECT_THROW(ClampPriceToBounds(7, Side::kBuy, 7, 18, 8, 5),
               std::invalid_argument);
}

TEST(PriceUtilsTest, ClampNegativeLimitPriceThrows) {
  EXPECT_THROW(ClampPriceToBounds(1'000, Side::kBuy, -1, 1'450, 900),
               std::invalid_argument);
  EXPECT_THROW(ClampPriceToBounds(1'000, Side::kSell, -1, 1'450, 900),
               std::invalid_argument);
  EXPECT_THROW(ClampPriceToBounds(1'000, Side::kBuy, -100, 0, 0),
               std::invalid_argument);
  EXPECT_THROW(ClampPriceToBounds(1'000, Side::kSell, -100, 0, 0),
               std::invalid_argument);
}

TEST(PriceUtilsTest, ClampExtremeRawPriceClampsCleanly) {
  // Buy at INT64_MIN must clamp to lower aligned bound, not overflow-floor.
  EXPECT_EQ(ClampPriceToBounds(kMin, Side::kBuy, 0, 1'450, 900), 900);
  EXPECT_EQ(ClampPriceToBounds(kMin, Side::kBuy, 1'000, 1'450, 900), 900);

  // Sell at INT64_MAX must clamp to upper aligned bound, not overflow-ceil.
  EXPECT_EQ(ClampPriceToBounds(kMax, Side::kSell, 0, 1'450, 900), 1'400);
  EXPECT_EQ(ClampPriceToBounds(kMax, Side::kSell, 1'000, 1'450, 900), 1'400);

  // Values on the opposite side of the band still round normally.
  EXPECT_EQ(ClampPriceToBounds(kMax, Side::kBuy, 0, 1'450, 900), 1'400);
  EXPECT_EQ(ClampPriceToBounds(kMin, Side::kSell, 0, 1'450, 900), 900);
}

TEST(PriceUtilsTest, ClampLimitPriceWithNoExchangeBounds) {
  // limit_price > 0 with unknown exchange limits (both 0).
  EXPECT_EQ(ClampPriceToBounds(1'500, Side::kBuy, 1'200, 0, 0), 1'200);
  EXPECT_EQ(ClampPriceToBounds(800, Side::kBuy, 1'200, 0, 0), 800);
  EXPECT_EQ(ClampPriceToBounds(800, Side::kSell, 1'200, 0, 0), 1'200);
  EXPECT_EQ(ClampPriceToBounds(1'500, Side::kSell, 1'200, 0, 0), 1'500);
}

TEST(PriceUtilsTest, ClampLockedLimitBoard) {
  // Locked board (limit_up == limit_down) at a tick-aligned price succeeds and
  // returns that exact price regardless of raw price and side.
  EXPECT_EQ(ClampPriceToBounds(1'234, Side::kBuy, 0, 1'000, 1'000), 1'000);
  EXPECT_EQ(ClampPriceToBounds(800, Side::kBuy, 0, 1'000, 1'000), 1'000);
  EXPECT_EQ(ClampPriceToBounds(1'234, Side::kSell, 0, 1'000, 1'000), 1'000);
  EXPECT_EQ(ClampPriceToBounds(800, Side::kSell, 0, 1'000, 1'000), 1'000);

  // Locked board at a non-aligned price leaves no valid tick grid point.
  EXPECT_THROW(ClampPriceToBounds(1'234, Side::kBuy, 0, 1'050, 1'050),
               std::invalid_argument);
  EXPECT_THROW(ClampPriceToBounds(1'234, Side::kSell, 0, 1'050, 1'050),
               std::invalid_argument);
}

TEST(PriceUtilsTest, ClampInvariantsHoldOverRange) {
  const Price limit_up = 1'450;
  const Price limit_down = 1'050;
  for (Price raw = 800; raw <= 1'800; raw += 25) {
    for (Price limit : {Price{0}, Price{1'100}, Price{1'300}}) {
      const Price buy =
          ClampPriceToBounds(raw, Side::kBuy, limit, limit_up, limit_down);
      EXPECT_TRUE(IsTickAligned(buy));
      EXPECT_GE(buy, limit_down);
      EXPECT_LE(buy, limit_up);
      if (limit > 0) {
        EXPECT_LE(buy, limit);
      }

      const Price sell =
          ClampPriceToBounds(raw, Side::kSell, limit, limit_up, limit_down);
      EXPECT_TRUE(IsTickAligned(sell));
      EXPECT_GE(sell, limit_down);
      EXPECT_LE(sell, limit_up);
      if (limit > 0) {
        EXPECT_GE(sell, limit);
      }
    }
  }
}

}  // namespace
