#include <gtest/gtest.h>

#include <string_view>

#include "common_ds/double_buffer.h"
#include "margin/version.h"
#include "trading_common/fixed_point.h"

namespace {

TEST(MarginClearingSmokeTest, VersionIsExposed) {
  EXPECT_FALSE(margin::kVersion.empty());
  EXPECT_EQ(margin::kVersion, "0.1.0");
  EXPECT_EQ(margin::Version(), "0.1.0");
}

TEST(MarginClearingSmokeTest, LinksTradingCommon) {
  EXPECT_EQ(trading::kPriceScale, 10'000);
}

TEST(MarginClearingSmokeTest, LinksCommonDsDoubleBuffer) {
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
