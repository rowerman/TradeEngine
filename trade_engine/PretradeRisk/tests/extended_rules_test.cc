#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>

#include "riskgate/common/risk_config.h"
#include "riskgate/rules/cancel_ratio_rule.h"
#include "riskgate/rules/concepts.h"
#include "riskgate/rules/pipeline.h"
#include "riskgate/rules/price_cage_rule.h"
#include "riskgate/rules/price_limit_rule.h"
#include "trading_common/events.h"
#include "support/rule_test_helpers.h"

namespace {

using TimePoint = riskgate::RateLimitState::TimePoint;

struct TestContext {
  riskgate::RateLimitState rate_limit;
};

static_assert(riskgate::RiskRule<riskgate::PriceCageRule, TestContext>);
static_assert(riskgate::RiskRule<riskgate::CancelRatioRule, TestContext>);

TimePoint AtMilliseconds(std::int64_t milliseconds) {
  return TimePoint{} + std::chrono::milliseconds(milliseconds);
}

trading::RiskOrderRequest MakeRequest(
    trading::Price price,
    trading::OrderType order_type = trading::OrderType::kLimit,
    trading::Side side = trading::Side::kBuy,
    trading::CmdType cmd_type = trading::CmdType::kNewOrder,
    trading::SymbolId symbol_id = 7) {
  trading::OrderCommand command;
  command.req_id = 1;
  command.cmd_type = cmd_type;
  command.side = side;
  command.order_type = order_type;
  command.symbol_id = symbol_id;
  command.order_id = 2;
  command.account_id = 3;
  command.price = price;
  command.qty = 100;
  return {.command = command};
}

riskgate::RiskConfig MakeConfig(std::uint32_t cage_ratio_bps = 200) {
  riskgate::RiskConfig config;
  config.max_cancel_ratio_bps = 5'000;
  config.min_cancel_ratio_samples = 10;
  config.price_cage_ratio_bps = cage_ratio_bps;
  config.symbol_limits.emplace(
      7, riskgate::SymbolLimitConfig{
             .prev_close_price = 100'100,
             .upper_limit_price = 110'100,
             .lower_limit_price = 90'100,
             .tick_size = 100,
         });
  return config;
}

void ExpectPassDecisionUnchanged(
    const trading::RiskDecision& decision,
    const trading::OrderCommand& command) {
  EXPECT_TRUE(decision.approved);
  EXPECT_EQ(decision.req_id, command.req_id);
  EXPECT_EQ(decision.order_id, command.order_id);
  EXPECT_EQ(decision.account_id, command.account_id);
  EXPECT_EQ(decision.risk_price, command.price);
  EXPECT_EQ(decision.approved_qty, command.qty);
  EXPECT_EQ(decision.frozen_amount, 0);
  EXPECT_EQ(decision.cmd_type, command.cmd_type);
  EXPECT_EQ(decision.reject_reason, trading::RejectReason::kNone);
}

TEST(PriceCageRuleTest, AcceptsClosedBoundariesForBothSides) {
  const riskgate::PriceCageRule rule;
  TestContext context;
  const riskgate::RiskConfig config = MakeConfig();

  for (const trading::Side side :
       {trading::Side::kBuy, trading::Side::kSell}) {
    for (const trading::Price price :
         {98'098, 102'102}) {
      const trading::RiskOrderRequest request =
          MakeRequest(price, trading::OrderType::kLimit, side);
      const trading::RiskDecision decision =
          riskgate::test_support::EvaluateRule(
              rule, request, context, config);
      ExpectPassDecisionUnchanged(decision, request.command);
    }
  }
}

TEST(PriceCageRuleTest, RejectsFirstTickOutsideExactRationalBounds) {
  const riskgate::PriceCageRule rule;
  TestContext context;
  const riskgate::RiskConfig config = MakeConfig();
  const trading::RiskOrderRequest lower =
      MakeRequest(98'000);
  const trading::RiskOrderRequest upper =
      MakeRequest(102'200);

  const trading::RiskDecision lower_decision =
      riskgate::test_support::EvaluateRule(
          rule, lower, context, config);
  const trading::RiskDecision upper_decision =
      riskgate::test_support::EvaluateRule(
          rule, upper, context, config);

  EXPECT_FALSE(lower_decision.approved);
  EXPECT_EQ(lower_decision.reject_reason,
            trading::RejectReason::kPriceOutsideLimit);
  EXPECT_FALSE(upper_decision.approved);
  EXPECT_EQ(upper_decision.reject_reason,
            trading::RejectReason::kPriceOutsideLimit);
}

TEST(PriceCageRuleTest, AllowsPricesImmediatelyInsideExactBounds) {
  const riskgate::PriceCageRule rule;
  TestContext context;
  const riskgate::RiskConfig config = MakeConfig();

  for (const trading::Price price :
       {98'100, 102'100}) {
    const trading::RiskOrderRequest request = MakeRequest(price);
    const trading::RiskDecision decision =
        riskgate::test_support::EvaluateRule(
            rule, request, context, config);
    ExpectPassDecisionUnchanged(decision, request.command);
  }
}

TEST(PriceCageRuleTest, MarketAndCancelCommandsBypassPriceChecks) {
  const riskgate::PriceCageRule rule;
  TestContext context;
  const riskgate::RiskConfig config;

  const trading::RiskOrderRequest market =
      MakeRequest(0, trading::OrderType::kMarket, trading::Side::kBuy,
                  trading::CmdType::kNewOrder, 99);
  const trading::RiskOrderRequest cancel =
      MakeRequest(0, trading::OrderType::kLimit, trading::Side::kBuy,
                  trading::CmdType::kCancelOrder, 99);
  const trading::RiskDecision market_decision =
      riskgate::test_support::EvaluateRule(
          rule, market, context, config);
  const trading::RiskDecision cancel_decision =
      riskgate::test_support::EvaluateRule(
          rule, cancel, context, config);

  ExpectPassDecisionUnchanged(market_decision, market.command);
  ExpectPassDecisionUnchanged(cancel_decision, cancel.command);
}

TEST(PriceCageRuleTest, MissingSymbolAndInvalidConfigFailClosed) {
  const riskgate::PriceCageRule rule;
  TestContext context;
  const riskgate::RiskConfig valid_config = MakeConfig();
  const trading::RiskOrderRequest missing_symbol =
      MakeRequest(100'000, trading::OrderType::kLimit,
                  trading::Side::kBuy, trading::CmdType::kNewOrder, 99);

  const trading::RiskDecision missing =
      riskgate::test_support::EvaluateRule(
          rule, missing_symbol, context, valid_config);
  EXPECT_FALSE(missing.approved);
  EXPECT_EQ(missing.reject_reason,
            trading::RejectReason::kPriceOutsideLimit);

  riskgate::RiskConfig bad_reference = valid_config;
  bad_reference.symbol_limits.at(7).prev_close_price = 0;
  const trading::RiskOrderRequest request = MakeRequest(100'100);
  const trading::RiskDecision bad_reference_decision =
      riskgate::test_support::EvaluateRule(
          rule, request, context, bad_reference);
  EXPECT_FALSE(bad_reference_decision.approved);
  EXPECT_EQ(bad_reference_decision.reject_reason,
            trading::RejectReason::kSystemUnavailable);

  const riskgate::RiskConfig bad_ratio = MakeConfig(10'001);
  const trading::RiskDecision bad_ratio_decision =
      riskgate::test_support::EvaluateRule(
          rule, request, context, bad_ratio);
  EXPECT_FALSE(bad_ratio_decision.approved);
  EXPECT_EQ(bad_ratio_decision.reject_reason,
            trading::RejectReason::kSystemUnavailable);
}

TEST(PriceCageRuleTest, ComposesAfterHardPriceLimit) {
  riskgate::RiskPipeline<riskgate::PriceLimitRule,
                         riskgate::PriceCageRule>
      pipeline{riskgate::PriceLimitRule{},
               riskgate::PriceCageRule{}};
  TestContext context;
  const riskgate::RiskConfig config = MakeConfig();

  const trading::RiskDecision rejected = pipeline.Evaluate(
      MakeRequest(103'000), context, config);
  const trading::RiskOrderRequest accepted_request =
      MakeRequest(102'100);
  const trading::RiskDecision accepted = pipeline.Evaluate(
      accepted_request, context, config);

  EXPECT_FALSE(rejected.approved);
  EXPECT_EQ(rejected.reject_reason,
            trading::RejectReason::kPriceOutsideLimit);
  EXPECT_TRUE(accepted.approved);
  EXPECT_EQ(accepted.risk_price, 102'100);
}

TEST(CancelRatioRuleTest, NewOrderPassesWithoutChangingDecision) {
  const riskgate::CancelRatioRule rule;
  TestContext context;
  for (int index = 0; index < 10; ++index) {
    context.rate_limit.RecordCancel(AtMilliseconds(100));
  }
  riskgate::RiskConfig config = MakeConfig();
  config.max_cancel_ratio_bps = 0;
  const trading::RiskOrderRequest request =
      MakeRequest(100'100);
  trading::RiskDecision decision = riskgate::MakePassDecision(request.command);
  decision.risk_price = 123'400;
  decision.approved_qty = 7;
  decision.frozen_amount = 9;

  EXPECT_TRUE(rule.CheckAt(request, context, config,
                           AtMilliseconds(100), decision));
  EXPECT_EQ(decision.risk_price, 123'400);
  EXPECT_EQ(decision.approved_qty, 7);
  EXPECT_EQ(decision.frozen_amount, 9);
  EXPECT_EQ(decision.reject_reason, trading::RejectReason::kNone);
}

TEST(CancelRatioRuleTest, SkipsRatioCheckBelowMinimumSamples) {
  const riskgate::CancelRatioRule rule;
  TestContext context;
  for (int index = 0; index < 9; ++index) {
    context.rate_limit.RecordOrder(AtMilliseconds(100));
  }
  for (int index = 0; index < 8; ++index) {
    context.rate_limit.RecordCancel(AtMilliseconds(100));
  }
  riskgate::RiskConfig config = MakeConfig();
  config.max_cancel_ratio_bps = 0;

  const trading::RiskDecision decision =
      riskgate::test_support::EvaluateRuleAt(
          rule, MakeRequest(0, trading::OrderType::kLimit,
                            trading::Side::kBuy,
                            trading::CmdType::kCancelOrder),
          context, config, AtMilliseconds(100));

  EXPECT_TRUE(decision.approved);
}

TEST(CancelRatioRuleTest, AllowsRatioExactlyAtThreshold) {
  const riskgate::CancelRatioRule rule;
  TestContext context;
  for (int index = 0; index < 10; ++index) {
    context.rate_limit.RecordOrder(AtMilliseconds(100));
  }
  for (int index = 0; index < 4; ++index) {
    context.rate_limit.RecordCancel(AtMilliseconds(100));
  }

  const trading::RiskDecision decision =
      riskgate::test_support::EvaluateRuleAt(
          rule, MakeRequest(0, trading::OrderType::kLimit,
                            trading::Side::kBuy,
                            trading::CmdType::kCancelOrder),
          context, MakeConfig(), AtMilliseconds(100));

  EXPECT_TRUE(decision.approved);
  EXPECT_EQ(decision.reject_reason, trading::RejectReason::kNone);
}

TEST(CancelRatioRuleTest, RejectsRatioAboveThreshold) {
  const riskgate::CancelRatioRule rule;
  TestContext context;
  for (int index = 0; index < 10; ++index) {
    context.rate_limit.RecordOrder(AtMilliseconds(100));
  }
  for (int index = 0; index < 5; ++index) {
    context.rate_limit.RecordCancel(AtMilliseconds(100));
  }

  const trading::RiskDecision decision =
      riskgate::test_support::EvaluateRuleAt(
          rule, MakeRequest(0, trading::OrderType::kLimit,
                            trading::Side::kBuy,
                            trading::CmdType::kCancelOrder),
          context, MakeConfig(), AtMilliseconds(100));

  EXPECT_FALSE(decision.approved);
  EXPECT_EQ(decision.reject_reason,
            trading::RejectReason::kRateLimited);
  EXPECT_EQ(decision.approved_qty, 0);
  EXPECT_EQ(decision.frozen_amount, 0);
}

TEST(CancelRatioRuleTest, WindowExpirationClearsCountsAndAllowsCancel) {
  const riskgate::CancelRatioRule rule;
  TestContext context;
  for (int index = 0; index < 10; ++index) {
    context.rate_limit.RecordOrder(AtMilliseconds(100));
  }
  for (int index = 0; index < 5; ++index) {
    context.rate_limit.RecordCancel(AtMilliseconds(100));
  }
  const trading::RiskOrderRequest request =
      MakeRequest(0, trading::OrderType::kLimit, trading::Side::kBuy,
                  trading::CmdType::kCancelOrder);

  const trading::RiskDecision rejected =
      riskgate::test_support::EvaluateRuleAt(
          rule, request, context, MakeConfig(),
          AtMilliseconds(100));
  const trading::RiskDecision recovered =
      riskgate::test_support::EvaluateRuleAt(
          rule, request, context, MakeConfig(),
          AtMilliseconds(1'100));

  EXPECT_FALSE(rejected.approved);
  EXPECT_TRUE(recovered.approved);
}

TEST(CancelRatioRuleTest, ComposesWithPriceCageRule) {
  riskgate::RiskPipeline<riskgate::PriceCageRule,
                         riskgate::CancelRatioRule>
      pipeline{riskgate::PriceCageRule{},
               riskgate::CancelRatioRule{}};
  TestContext context;
  for (int index = 0; index < 10; ++index) {
    context.rate_limit.RecordOrder();
  }
  for (int index = 0; index < 5; ++index) {
    context.rate_limit.RecordCancel();
  }

  const trading::RiskDecision decision = pipeline.Evaluate(
      MakeRequest(0, trading::OrderType::kLimit, trading::Side::kBuy,
                  trading::CmdType::kCancelOrder),
      context, MakeConfig());

  EXPECT_FALSE(decision.approved);
  EXPECT_EQ(decision.reject_reason,
            trading::RejectReason::kRateLimited);
}

}  // namespace
