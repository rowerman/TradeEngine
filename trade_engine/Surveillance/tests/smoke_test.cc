#include <gtest/gtest.h>

#include <string_view>

#include "common_ds/double_buffer.h"
#include "surveillance/version.h"
#include "trading_common/fixed_point.h"

namespace {

TEST(SurveillanceSmokeTest, VersionIsExposed) {
  EXPECT_FALSE(surveillance::kVersion.empty());
  EXPECT_EQ(surveillance::kVersion, "0.1.0");
  EXPECT_FALSE(surveillance::Version().empty());
  EXPECT_EQ(surveillance::Version(), "0.1.0");
}

TEST(SurveillanceSmokeTest, LinksTradingCommon) {
  EXPECT_EQ(trading::kPriceScale, 10'000);
}

TEST(SurveillanceSmokeTest, LinksCommonDsDoubleBuffer) {
  common_ds::DoubleBuffer<int> buffer{1};
  {
    const auto read_guard = buffer.AcquireRead();
    EXPECT_EQ(*read_guard, 1);
  }
  buffer.Update(2);
  {
    const auto read_guard = buffer.AcquireRead();
    EXPECT_EQ(*read_guard, 2);
  }
}

}  // namespace
