#include "trading_common/fixed_point.h"

#include <gtest/gtest.h>

#include <limits>
#include <stdexcept>

namespace {

TEST(FixedPointTest, ConvertsCommonDecimalValuesExactly) {
  EXPECT_EQ(trading::ToFixedPrice(0.1) + trading::ToFixedPrice(0.2),
            trading::ToFixedPrice(0.3));
  EXPECT_EQ(trading::ToFixedPrice(12.3456), 123'456);
  EXPECT_DOUBLE_EQ(trading::FromFixedPrice(123'456), 12.3456);
}

TEST(FixedPointTest, RoundsSignedValuesAwayFromZero) {
  EXPECT_EQ(trading::ToFixedPrice(0.00005), 1);
  EXPECT_EQ(trading::ToFixedPrice(-0.00005), -1);
}

TEST(FixedPointTest, RejectsNonFiniteAndOutOfRangeValues) {
  EXPECT_THROW(trading::ToFixedPrice(std::numeric_limits<double>::quiet_NaN()),
               std::overflow_error);
  EXPECT_THROW(
      trading::ToFixedPrice(std::numeric_limits<double>::infinity()),
      std::overflow_error);
}

TEST(FixedPointTest, RoundsPricesToCentTick) {
  EXPECT_EQ(trading::RoundPriceToTick(1'234), 1'200);
  EXPECT_EQ(trading::RoundPriceToTick(1'250), 1'300);
  EXPECT_EQ(trading::RoundPriceToTick(-1'250), -1'300);
}

TEST(FixedPointTest, RejectsInvalidTick) {
  EXPECT_THROW(trading::RoundPriceToTick(100, 0), std::invalid_argument);
}

TEST(FixedPointTest, CalculatesTenPercentLimits) {
  EXPECT_EQ(trading::CalculateLimitUpPrice(trading::ToFixedPrice(12.34)),
            trading::ToFixedPrice(13.57));
  EXPECT_EQ(trading::CalculateLimitDownPrice(trading::ToFixedPrice(12.34)),
            trading::ToFixedPrice(11.11));
}

TEST(FixedPointTest, CalculatesTwentyPercentLimits) {
  EXPECT_EQ(
      trading::CalculateLimitUpPrice(
          trading::ToFixedPrice(10.05), trading::PriceLimitRate::kTwentyPercent),
      trading::ToFixedPrice(12.06));
  EXPECT_EQ(trading::CalculateLimitDownPrice(
                trading::ToFixedPrice(10.05),
                trading::PriceLimitRate::kTwentyPercent),
            trading::ToFixedPrice(8.04));
}

TEST(FixedPointTest, RejectsInvalidPreviousClose) {
  EXPECT_THROW(trading::CalculateLimitUpPrice(0), std::invalid_argument);
  EXPECT_THROW(trading::CalculateLimitDownPrice(-100), std::invalid_argument);
}

TEST(FixedPointTest, RejectsUnsupportedLimitRate) {
  EXPECT_THROW(
      trading::CalculateLimitUpPrice(
          trading::ToFixedPrice(10.0), static_cast<trading::PriceLimitRate>(0)),
      std::invalid_argument);
}

}  // namespace
