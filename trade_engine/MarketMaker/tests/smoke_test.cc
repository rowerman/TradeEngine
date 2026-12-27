#include <gtest/gtest.h>

#include <string_view>

#include "gateway/protocol/md_wire.h"
#include "gateway/protocol/order_wire.h"
#include "mm/version.h"
#include "trading_common/fixed_point.h"
#include "trading_common/types.h"

namespace {

static_assert(__cplusplus >= 202002L, "MarketMaker requires C++20");

TEST(MarketMakerSmokeTest, VersionIsNonEmpty) {
  const std::string_view version = mm::Version();
  EXPECT_FALSE(version.empty());
  EXPECT_EQ(version, mm::kVersion);
  EXPECT_EQ(version, "0.1.0");
}

TEST(MarketMakerSmokeTest, TradingCommonConstants) {
  EXPECT_EQ(trading::kPriceScale, 10'000);
  EXPECT_EQ(trading::kPriceTick, 100);
}

TEST(MarketMakerSmokeTest, GatewayProtocolHeadersUsable) {
  gateway::wire::SnapshotBeginMessage begin;
  begin.symbol_id = 1;
  begin.last_incremental_sequence = 42;
  EXPECT_EQ(begin.symbol_id, 1u);
  EXPECT_EQ(begin.last_incremental_sequence, 42u);

  gateway::wire::LogonMessage logon;
  logon.session_id = 7;
  EXPECT_EQ(logon.session_id, 7u);

  static_assert(sizeof(gateway::wire::ResendRequestMessage) > 0);
  static_assert(sizeof(gateway::wire::CancelOrderMessage) > 0);
}

}  // namespace
