#include <gtest/gtest.h>

#include <cstdint>
#include <limits>

#include "riskgate/common/risk_config.h"
#include "riskgate/rules/balance_rule.h"
#include "riskgate/rules/concepts.h"
#include "riskgate/rules/pipeline.h"
#include "trading_common/events.h"
#include "../support/rule_test_helpers.h"

namespace {

struct TestContext {
  riskgate::BalanceState balance;
};

struct WrongContext {
  int balance{0};
};

static_assert(riskgate::BalanceContext<TestContext>);
static_assert(!riskgate::BalanceContext<WrongContext>);
static_assert(riskgate::RiskRule<riskgate::BalanceRule, TestContext>);

riskgate::RiskConfig MakeConfig() {
  riskgate::RiskConfig config;
  config.symbol_limits.emplace(
      7, riskgate::SymbolLimitConfig{
             .prev_close_price = 100'000,
             .upper_limit_price = 110'000,
             .lower_limit_price = 90'000,
             .tick_size = 100,
         });
  return config;
}

trading::OrderCommand MakeCommand(trading::Side side,
                                  trading::Price price,
                                  trading::Qty qty,
                                  trading::OrderId order_id = 1) {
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

trading::RiskOrderRequest MakeRequest(
    trading::Side side,
    trading::Price price,
    trading::Qty qty,
    trading::OrderId order_id = 1,
    const trading::OrderFeeTerms& fee_terms = {}) {
  return {
      .command = MakeCommand(side, price, qty, order_id),
      .fee_terms = fee_terms,
  };
}

TEST(BalanceRuleTest, FreezesLimitBuyCashAndRecordsOrder) {
  TestContext context;
  ASSERT_TRUE(context.balance.SetAvailableCash(10'500'000));
  riskgate::BalanceRule rule;
  const riskgate::RiskConfig config;

  const trading::RiskDecision decision =
      riskgate::test_support::EvaluateRule(
          rule,
          MakeRequest(trading::Side::kBuy, 105'000, 100),
          context, config);

  EXPECT_TRUE(decision.approved);
  EXPECT_EQ(decision.risk_price, 105'000);
  EXPECT_EQ(decision.frozen_amount, 10'500'000);
  EXPECT_EQ(context.balance.AvailableCash(), 0);
  EXPECT_EQ(context.balance.FrozenCash(), 10'500'000);

  const riskgate::OrderFreezeRecord* record =
      context.balance.FindFreezeRecord(1);
  ASSERT_NE(record, nullptr);
  EXPECT_EQ(record->orig_freeze_price, 105'000);
  EXPECT_EQ(record->orig_qty, 100);
  EXPECT_EQ(record->leaves_qty, 100);
  EXPECT_EQ(record->fee_terms,
            trading::OrderFeeTerms{});
}

TEST(BalanceRuleTest, FreezesMarketBuyAtUpperLimit) {
  TestContext context;
  ASSERT_TRUE(context.balance.SetAvailableCash(11'000'000));
  riskgate::BalanceRule rule;
  const riskgate::RiskConfig config = MakeConfig();
  trading::RiskOrderRequest request =
      MakeRequest(trading::Side::kBuy, 0, 100);
  request.command.order_type = trading::OrderType::kMarket;

  const trading::RiskDecision decision =
      riskgate::test_support::EvaluateRule(
          rule, request, context, config);

  EXPECT_TRUE(decision.approved);
  EXPECT_EQ(decision.risk_price, 110'000);
  EXPECT_EQ(decision.frozen_amount, 11'000'000);
  EXPECT_EQ(context.balance.AvailableCash(), 0);
  EXPECT_EQ(context.balance.FindFreezeRecord(1)->orig_freeze_price, 110'000);
}

TEST(BalanceRuleTest, RejectsMarketBuyWhenBalanceIsShort) {
  TestContext context;
  ASSERT_TRUE(context.balance.SetAvailableCash(10'999'999));
  riskgate::BalanceRule rule;
  const riskgate::RiskConfig config = MakeConfig();
  trading::RiskOrderRequest request =
      MakeRequest(trading::Side::kBuy, 0, 100);
  request.command.order_type = trading::OrderType::kMarket;

  const trading::RiskDecision decision =
      riskgate::test_support::EvaluateRule(
          rule, request, context, config);

  EXPECT_FALSE(decision.approved);
  EXPECT_EQ(decision.reject_reason,
            trading::RejectReason::kInsufficientFunds);
  EXPECT_EQ(context.balance.AvailableCash(), 10'999'999);
  EXPECT_EQ(context.balance.FrozenCash(), 0);
  EXPECT_EQ(context.balance.ActiveOrderCount(), 0U);
}

TEST(BalanceRuleTest, RoundsEstimatedFeeUpToSmallestCashUnit) {
  TestContext context;
  ASSERT_TRUE(context.balance.SetAvailableCash(1'000'002));
  riskgate::BalanceRule rule;
  const riskgate::RiskConfig config;
  const trading::OrderFeeTerms fee_terms{
      .maker_fee_rate_ppm = 1,
      .taker_fee_rate_ppm = 2,
  };

  const trading::RiskDecision decision =
      riskgate::test_support::EvaluateRule(
          rule,
          MakeRequest(
              trading::Side::kBuy, 10'000, 100, 1, fee_terms),
          context, config);

  EXPECT_TRUE(decision.approved);
  EXPECT_EQ(decision.frozen_amount, 1'000'002);
  EXPECT_EQ(context.balance.AvailableCash(), 0);
  EXPECT_EQ(context.balance.FindFreezeRecord(1)->estimated_fee, 2);
}

TEST(BalanceRuleTest, FreezesAndValidatesSellPosition) {
  TestContext context;
  ASSERT_TRUE(context.balance.SetAvailablePosition(7, 100));
  riskgate::BalanceRule rule;
  const riskgate::RiskConfig config;

  const trading::RiskDecision accepted =
      riskgate::test_support::EvaluateRule(
          rule,
          MakeRequest(trading::Side::kSell, 100'000, 60),
          context, config);

  EXPECT_TRUE(accepted.approved);
  EXPECT_EQ(context.balance.AvailablePosition(7), 40);
  EXPECT_EQ(context.balance.FrozenPosition(7), 60);
  EXPECT_EQ(context.balance.FindFreezeRecord(1)->side, trading::Side::kSell);

  const trading::RiskDecision rejected =
      riskgate::test_support::EvaluateRule(
          rule,
          MakeRequest(trading::Side::kSell, 100'000, 41, 2),
          context, config);

  EXPECT_FALSE(rejected.approved);
  EXPECT_EQ(rejected.reject_reason,
            trading::RejectReason::kInsufficientPosition);
  EXPECT_EQ(context.balance.AvailablePosition(7), 40);
  EXPECT_EQ(context.balance.FrozenPosition(7), 60);
}

TEST(BalanceRuleTest, RejectsDuplicateOrderWithoutDoubleFreeze) {
  TestContext context;
  ASSERT_TRUE(context.balance.SetAvailableCash(10'500'000));
  riskgate::BalanceRule rule;
  const riskgate::RiskConfig config;
  const trading::RiskOrderRequest request =
      MakeRequest(trading::Side::kBuy, 105'000, 100);

  ASSERT_TRUE(
      riskgate::test_support::EvaluateRule(
          rule, request, context, config)
          .approved);
  const trading::RiskDecision duplicate =
      riskgate::test_support::EvaluateRule(
          rule, request, context, config);

  EXPECT_FALSE(duplicate.approved);
  EXPECT_EQ(duplicate.reject_reason,
            trading::RejectReason::kInvalidOrder);
  EXPECT_EQ(context.balance.AvailableCash(), 0);
  EXPECT_EQ(context.balance.FrozenCash(), 10'500'000);
  EXPECT_EQ(context.balance.ActiveOrderCount(), 1U);
}

TEST(BalanceRuleTest, RejectsInvalidFeeTermsWithoutFreezing) {
  TestContext context;
  ASSERT_TRUE(context.balance.SetAvailableCash(10'500'000));
  riskgate::BalanceRule rule;
  const riskgate::RiskConfig config;
  const trading::OrderFeeTerms invalid_terms{
      .maker_fee_rate_ppm = 1'000'001,
      .taker_fee_rate_ppm = 0,
  };

  const trading::RiskDecision decision =
      riskgate::test_support::EvaluateRule(
          rule,
          MakeRequest(
              trading::Side::kBuy, 105'000, 100, 1, invalid_terms),
          context, config);

  EXPECT_FALSE(decision.approved);
  EXPECT_EQ(decision.reject_reason,
            trading::RejectReason::kInvalidOrder);
  EXPECT_EQ(context.balance.AvailableCash(), 10'500'000);
  EXPECT_EQ(context.balance.FrozenCash(), 0);
  EXPECT_EQ(context.balance.ActiveOrderCount(), 0U);
}

TEST(BalanceRuleTest, RejectsInvalidQuantityAndOverflow) {
  TestContext context;
  ASSERT_TRUE(context.balance.SetAvailableCash(
      std::numeric_limits<std::int64_t>::max()));
  riskgate::BalanceRule rule;
  const riskgate::RiskConfig config;

  const trading::RiskDecision zero_qty =
      riskgate::test_support::EvaluateRule(
          rule,
          MakeRequest(trading::Side::kBuy, 100'000, 0),
          context, config);
  const trading::RiskDecision overflow =
      riskgate::test_support::EvaluateRule(
          rule,
          MakeRequest(
              trading::Side::kBuy,
              std::numeric_limits<trading::Price>::max(), 2, 2),
          context, config);

  EXPECT_FALSE(zero_qty.approved);
  EXPECT_EQ(zero_qty.reject_reason,
            trading::RejectReason::kInvalidOrder);
  EXPECT_FALSE(overflow.approved);
  EXPECT_EQ(overflow.reject_reason,
            trading::RejectReason::kInvalidOrder);
  EXPECT_EQ(context.balance.ActiveOrderCount(), 0U);
}

TEST(BalanceRuleTest, CancelBypassesFreeze) {
  TestContext context;
  riskgate::BalanceRule rule;
  const riskgate::RiskConfig config;
  trading::RiskOrderRequest cancel =
      MakeRequest(trading::Side::kBuy, 105'000, 100);
  cancel.command.cmd_type = trading::CmdType::kCancelOrder;

  const trading::RiskDecision decision =
      riskgate::test_support::EvaluateRule(
          rule, cancel, context, config);

  EXPECT_TRUE(decision.approved);
  EXPECT_EQ(context.balance.ActiveOrderCount(), 0U);
}

TEST(BalanceRuleTest, ComposesWithRiskPipeline) {
  TestContext context;
  ASSERT_TRUE(context.balance.SetAvailableCash(10'500'000));
  riskgate::RiskPipeline<riskgate::BalanceRule> pipeline{
      riskgate::BalanceRule{}};
  const riskgate::RiskConfig config;

  const trading::RiskDecision decision = pipeline.Evaluate(
      MakeRequest(trading::Side::kBuy, 105'000, 100),
      context, config);

  EXPECT_TRUE(decision.approved);
  EXPECT_EQ(decision.frozen_amount, 10'500'000);
  EXPECT_EQ(context.balance.ActiveOrderCount(), 1U);
}

}  // namespace
