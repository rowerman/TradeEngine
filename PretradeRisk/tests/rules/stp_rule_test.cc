#include <gtest/gtest.h>

#include <optional>

#include "riskgate/common/risk_config.h"
#include "riskgate/rules/concepts.h"
#include "riskgate/rules/pipeline.h"
#include "riskgate/rules/stp_rule.h"
#include "trading_common/events.h"
#include "../support/rule_test_helpers.h"

namespace {

struct TestContext {
  riskgate::SelfTradePreventionState self_trade_prevention;
};

struct WrongContext {
  int self_trade_prevention{0};
};

static_assert(
    riskgate::SelfTradePreventionContext<TestContext>);
static_assert(
    !riskgate::SelfTradePreventionContext<WrongContext>);
static_assert(
    riskgate::RiskRule<riskgate::SelfTradePreventionRule, TestContext>);

trading::OrderCommand MakeOrder(trading::OrderId order_id,
                                trading::Side side,
                                trading::Price price,
                                trading::Qty qty = 100) {
  trading::OrderCommand command;
  command.req_id = order_id + 1000;
  command.cmd_type = trading::CmdType::kNewOrder;
  command.order_type = trading::OrderType::kLimit;
  command.side = side;
  command.symbol_id = 7;
  command.order_id = order_id;
  command.account_id = 9;
  command.price = price;
  command.qty = qty;
  return command;
}

trading::RiskOrderRequest MakeRequest(const trading::OrderCommand& command) {
  return {.command = command};
}

TEST(SelfTradePreventionRuleTest, RejectsCrossingBuyUntilSellIsRemoved) {
  TestContext context;
  ASSERT_TRUE(context.self_trade_prevention.AddOrder(
      MakeOrder(1, trading::Side::kSell, 100'000)));

  riskgate::SelfTradePreventionRule rule;
  const riskgate::RiskConfig config;
  const trading::OrderCommand buy =
      MakeOrder(2, trading::Side::kBuy, 100'000);

  const trading::RiskDecision rejected =
      riskgate::test_support::EvaluateRule(
          rule, MakeRequest(buy), context, config);
  EXPECT_FALSE(rejected.approved);
  EXPECT_EQ(rejected.reject_reason, trading::RejectReason::kSelfTrade);

  ASSERT_TRUE(context.self_trade_prevention.RemoveOrder(1));
  const trading::RiskDecision accepted =
      riskgate::test_support::EvaluateRule(
          rule, MakeRequest(buy), context, config);
  EXPECT_TRUE(accepted.approved);
}

TEST(SelfTradePreventionRuleTest, RejectsCrossingSell) {
  TestContext context;
  ASSERT_TRUE(context.self_trade_prevention.AddOrder(
      MakeOrder(1, trading::Side::kBuy, 100'000)));
  riskgate::SelfTradePreventionRule rule;
  const riskgate::RiskConfig config;

  const trading::RiskDecision decision =
      riskgate::test_support::EvaluateRule(
          rule,
          MakeRequest(MakeOrder(2, trading::Side::kSell, 99'900)),
          context, config);

  EXPECT_FALSE(decision.approved);
  EXPECT_EQ(decision.reject_reason, trading::RejectReason::kSelfTrade);
}

TEST(SelfTradePreventionRuleTest, TracksHighestBuyAndLowestSell) {
  riskgate::SelfTradePreventionState state;
  ASSERT_TRUE(state.AddOrder(
      MakeOrder(1, trading::Side::kBuy, 99'000)));
  ASSERT_TRUE(state.AddOrder(
      MakeOrder(2, trading::Side::kBuy, 100'000)));
  ASSERT_TRUE(state.AddOrder(
      MakeOrder(3, trading::Side::kSell, 102'000)));
  ASSERT_TRUE(state.AddOrder(
      MakeOrder(4, trading::Side::kSell, 101'000)));

  EXPECT_EQ(state.HighestBuyPrice(7), std::optional<trading::Price>(100'000));
  EXPECT_EQ(state.LowestSellPrice(7), std::optional<trading::Price>(101'000));
}

TEST(SelfTradePreventionRuleTest, MarketOrderCrossesAnyOpposingOrder) {
  TestContext context;
  ASSERT_TRUE(context.self_trade_prevention.AddOrder(
      MakeOrder(1, trading::Side::kSell, 110'000)));
  riskgate::SelfTradePreventionRule rule;
  const riskgate::RiskConfig config;
  trading::OrderCommand market =
      MakeOrder(2, trading::Side::kBuy, 0);
  market.order_type = trading::OrderType::kMarket;

  const trading::RiskDecision decision =
      riskgate::test_support::EvaluateRule(
          rule, MakeRequest(market), context, config);

  EXPECT_FALSE(decision.approved);
  EXPECT_EQ(decision.reject_reason, trading::RejectReason::kSelfTrade);
}

TEST(SelfTradePreventionRuleTest, KeepsLevelUntilLastOrderIsRemoved) {
  riskgate::SelfTradePreventionState state;
  ASSERT_TRUE(state.AddOrder(
      MakeOrder(1, trading::Side::kSell, 100'000, 100)));
  ASSERT_TRUE(state.AddOrder(
      MakeOrder(2, trading::Side::kSell, 100'000, 200)));

  ASSERT_TRUE(state.UpdateLeaves(1, 0));
  EXPECT_EQ(state.ActiveOrderCount(), 1U);
  EXPECT_EQ(state.LowestSellPrice(7), std::optional<trading::Price>(100'000));

  ASSERT_TRUE(state.UpdateLeaves(2, 50));
  EXPECT_EQ(state.ActiveOrderCount(), 1U);
  ASSERT_TRUE(state.RemoveOrder(2));
  EXPECT_EQ(state.ActiveOrderCount(), 0U);
  EXPECT_EQ(state.LowestSellPrice(7), std::nullopt);
}

TEST(SelfTradePreventionRuleTest, RejectsDuplicateAndUnknownOrderOperations) {
  riskgate::SelfTradePreventionState state;
  const trading::OrderCommand order =
      MakeOrder(1, trading::Side::kBuy, 100'000);

  EXPECT_TRUE(state.AddOrder(order));
  EXPECT_FALSE(state.AddOrder(order));
  EXPECT_FALSE(state.UpdateLeaves(1, -1));
  EXPECT_FALSE(state.UpdateLeaves(99, 10));
  EXPECT_FALSE(state.RemoveOrder(99));

  trading::OrderCommand market =
      MakeOrder(2, trading::Side::kSell, 0);
  market.order_type = trading::OrderType::kMarket;
  EXPECT_FALSE(state.AddOrder(market));
}

TEST(SelfTradePreventionRuleTest, CancelBypassesSelfTradeCheck) {
  TestContext context;
  ASSERT_TRUE(context.self_trade_prevention.AddOrder(
      MakeOrder(1, trading::Side::kSell, 100'000)));
  riskgate::SelfTradePreventionRule rule;
  const riskgate::RiskConfig config;
  trading::OrderCommand cancel =
      MakeOrder(2, trading::Side::kBuy, 100'000);
  cancel.cmd_type = trading::CmdType::kCancelOrder;

  const trading::RiskDecision decision =
      riskgate::test_support::EvaluateRule(
          rule, MakeRequest(cancel), context, config);

  EXPECT_TRUE(decision.approved);
}

TEST(SelfTradePreventionRuleTest, ComposesWithRiskPipeline) {
  TestContext context;
  ASSERT_TRUE(context.self_trade_prevention.AddOrder(
      MakeOrder(1, trading::Side::kSell, 100'000)));
  riskgate::RiskPipeline<riskgate::SelfTradePreventionRule> pipeline{
      riskgate::SelfTradePreventionRule{}};
  const riskgate::RiskConfig config;

  const trading::RiskDecision decision = pipeline.Evaluate(
      MakeRequest(MakeOrder(2, trading::Side::kBuy, 100'000)),
      context, config);

  EXPECT_FALSE(decision.approved);
  EXPECT_EQ(decision.reject_reason, trading::RejectReason::kSelfTrade);
}

}  // namespace
