#include "trading_common/events.h"
#include "trading_common/fixed_point.h"

#include <gtest/gtest.h>

#include <type_traits>

namespace {

TEST(EventsTest, InitializesOrderCommandWithSafeDefaults) {
  const trading::OrderCommand command{};
  EXPECT_EQ(command.req_id, 0U);
  EXPECT_EQ(command.cmd_type, trading::CmdType::kNewOrder);
  EXPECT_EQ(command.side, trading::Side::kBuy);
  EXPECT_EQ(command.order_type, trading::OrderType::kLimit);
  EXPECT_EQ(command.qty, 0);
}

TEST(EventsTest, SelectsConservativeFeeRateAndValidatesBounds) {
  const trading::OrderFeeTerms terms{
      .maker_fee_rate_ppm = 200,
      .taker_fee_rate_ppm = 500,
  };
  EXPECT_TRUE(terms.IsValid());
  EXPECT_EQ(terms.ConservativeFeeRatePpm(), 500U);

  const trading::OrderFeeTerms invalid{
      .maker_fee_rate_ppm = 1'000'001,
      .taker_fee_rate_ppm = 0,
  };
  EXPECT_FALSE(invalid.IsValid());
}

TEST(EventsTest, CarriesOrderAndFeeTermsInRiskRequest) {
  trading::RiskOrderRequest request{
      .command = trading::OrderCommand{
          .req_id = 11,
          .order_id = 22,
      },
      .fee_terms = trading::OrderFeeTerms{
          .maker_fee_rate_ppm = 100,
          .taker_fee_rate_ppm = 300,
      },
  };

  EXPECT_EQ(request.command.req_id, 11U);
  EXPECT_EQ(request.command.order_id, 22U);
  EXPECT_EQ(request.fee_terms.maker_fee_rate_ppm, 100U);
  EXPECT_EQ(request.fee_terms.taker_fee_rate_ppm, 300U);
}

TEST(EventsTest, ResolvesBuyerAndSellerForBuyAggressor) {
  trading::TradeEvent trade{};
  trade.aggressor_side = trading::Side::kBuy;
  trade.maker_account_id = 11;
  trade.taker_account_id = 22;
  trade.maker_order_id = 101;
  trade.taker_order_id = 202;

  EXPECT_EQ(trade.BuyerAccountId(), 22U);
  EXPECT_EQ(trade.SellerAccountId(), 11U);
  EXPECT_EQ(trade.BuyerOrderId(), 202U);
  EXPECT_EQ(trade.SellerOrderId(), 101U);
}

TEST(EventsTest, ResolvesBuyerAndSellerForSellAggressor) {
  trading::TradeEvent trade{};
  trade.aggressor_side = trading::Side::kSell;
  trade.maker_account_id = 11;
  trade.taker_account_id = 22;
  trade.maker_order_id = 101;
  trade.taker_order_id = 202;

  EXPECT_EQ(trade.BuyerAccountId(), 11U);
  EXPECT_EQ(trade.SellerAccountId(), 22U);
  EXPECT_EQ(trade.BuyerOrderId(), 101U);
  EXPECT_EQ(trade.SellerOrderId(), 202U);
}

TEST(EventsTest, EncodesMarketFeedFrameWithin48Bytes) {
  trading::MarketFeedFrame frame{};
  frame.feed_seq_num = 42;
  frame.symbol_id = 7;
  frame.frame_type = trading::MarketFeedFrameType::kL2LevelUpdate;
  frame.side = trading::Side::kSell;
  frame.price = trading::ToFixedPrice(12.34);
  frame.qty = 300;
  frame.flags = trading::kMarketFeedFlagDelete;

  EXPECT_EQ(sizeof(frame), 48U);
  EXPECT_EQ(frame.feed_seq_num, 42U);
  EXPECT_EQ(frame.symbol_id, 7U);
  EXPECT_EQ(frame.frame_type, trading::MarketFeedFrameType::kL2LevelUpdate);
  EXPECT_EQ(frame.side, trading::Side::kSell);
  EXPECT_EQ(frame.price, 123'400);
  EXPECT_EQ(frame.qty, 300);
  EXPECT_EQ(frame.flags, trading::kMarketFeedFlagDelete);
}

TEST(EventsTest, SupportsAllMatchEventAlternatives) {
  trading::MatchEvent event = trading::OrderAckEvent{};
  EXPECT_TRUE(std::holds_alternative<trading::OrderAckEvent>(event));

  event = trading::TradeEvent{};
  EXPECT_TRUE(std::holds_alternative<trading::TradeEvent>(event));

  event = trading::OrderCanceledEvent{};
  EXPECT_TRUE(std::holds_alternative<trading::OrderCanceledEvent>(event));

  event = trading::OrderRejectedEvent{};
  EXPECT_TRUE(std::holds_alternative<trading::OrderRejectedEvent>(event));
}

TEST(EventsTest, EncodesL2LevelDeltaWithin32Bytes) {
  trading::L2LevelDelta delta{};
  delta.symbol_id = 7;
  delta.side = trading::Side::kSell;
  delta.price = trading::ToFixedPrice(12.34);
  delta.new_total_qty = 300;
  delta.new_order_count = 3;

  EXPECT_EQ(sizeof(delta), 32U);
  EXPECT_EQ(delta.symbol_id, 7U);
  EXPECT_EQ(delta.side, trading::Side::kSell);
  EXPECT_EQ(delta.price, 123'400);
  EXPECT_EQ(delta.new_total_qty, 300);
  EXPECT_EQ(delta.new_order_count, 3U);
}

TEST(EventsTest, CarriesOrderIdentityThroughRiskDecision) {
  trading::RiskDecision decision{};
  decision.req_id = 99;
  decision.order_id = 1001;
  decision.account_id = 2001;
  decision.approved = true;
  decision.risk_price = trading::ToFixedPrice(10.0);
  decision.approved_qty = 500;
  decision.frozen_amount = 500'000;

  EXPECT_EQ(decision.req_id, 99U);
  EXPECT_EQ(decision.order_id, 1001U);
  EXPECT_TRUE(decision.approved);
  EXPECT_EQ(decision.frozen_amount, 500'000);
}

static_assert(std::is_trivially_copyable_v<trading::OrderCommand>);
static_assert(std::is_trivially_copyable_v<trading::OrderFeeTerms>);
static_assert(std::is_trivially_copyable_v<trading::RiskOrderRequest>);
static_assert(std::is_trivially_copyable_v<trading::RiskDecision>);
static_assert(std::is_trivially_copyable_v<trading::TradeEvent>);
static_assert(std::is_trivially_copyable_v<trading::OrderAckEvent>);
static_assert(std::is_trivially_copyable_v<trading::OrderCanceledEvent>);
static_assert(std::is_trivially_copyable_v<trading::OrderRejectedEvent>);
static_assert(std::is_trivially_copyable_v<trading::L2LevelDelta>);
static_assert(std::is_trivially_copyable_v<trading::MarketFeedFrame>);
static_assert(std::is_trivially_copyable_v<trading::MatchEvent>);

}  // namespace
