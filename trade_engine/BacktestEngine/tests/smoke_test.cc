#include <gtest/gtest.h>

#include <string_view>

#include "backtest/version.h"
#include "trading_common/fixed_point.h"

namespace {

static_assert(__cplusplus >= 202002L, "BacktestEngine requires C++20");

TEST(BacktestSmokeTest, VersionIsNonEmpty) {
  const std::string_view version = backtest::Version();
  EXPECT_FALSE(version.empty());
  EXPECT_EQ(version, backtest::kVersion);
}

TEST(BacktestSmokeTest, TradingCommonConstants) {
  EXPECT_EQ(trading::kPriceScale, 10'000);
  EXPECT_EQ(trading::kPriceTick, 100);
}

}  // namespace
