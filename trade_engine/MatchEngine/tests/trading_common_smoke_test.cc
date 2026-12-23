#include <cstdint>
#include <type_traits>
#include <variant>

#include <gtest/gtest.h>

#include "trading_common/events.h"

namespace {

static_assert(std::is_trivially_copyable_v<trading::MarketFeedFrame>);
static_assert(sizeof(trading::MarketFeedFrame) == 128);
static_assert(alignof(trading::MarketFeedFrame) == 64);

TEST(TradingCommonContractTest, EventsHeaderIsUsable) {
  trading::TradeEvent trade{};
  trade.trade_id = 11;
  trade.aggressor_side = trading::Side::kBuy;
  trade.maker_account_id = 21;
  trade.taker_account_id = 22;

  EXPECT_EQ(trade.BuyerAccountId(), 22U);
  EXPECT_EQ(trade.SellerAccountId(), 21U);

  trading::MatchEvent event = trade;
  ASSERT_TRUE(std::holds_alternative<trading::TradeEvent>(event));
  EXPECT_EQ(std::get<trading::TradeEvent>(event).trade_id, 11U);
}

}  // namespace
