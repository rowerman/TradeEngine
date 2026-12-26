#include <gtest/gtest.h>

#include <string_view>

#include "algo/version.h"
#include "trading_common/fixed_point.h"

namespace {

static_assert(__cplusplus >= 202002L, "AlgoEngine requires C++20");

TEST(AlgoSmokeTest, VersionIsNonEmpty) {
  const std::string_view version = algo::Version();
  EXPECT_FALSE(version.empty());
  EXPECT_EQ(version, algo::kVersion);
}

TEST(AlgoSmokeTest, TradingCommonConstants) {
  EXPECT_EQ(trading::kPriceScale, 10'000);
  EXPECT_EQ(trading::kPriceTick, 100);
}

}  // namespace
