#include <gtest/gtest.h>

#include "riskgate/common/risk_config.h"
#include "riskgate/rules/concepts.h"
#include "riskgate/rules/pipeline.h"
#include "riskgate/rules/price_limit_rule.h"
#include "trading_common/events.h"
#include "../support/rule_test_helpers.h"

namespace {

using RiskConfig = riskgate::RiskConfig;

struct TestContext {};

RiskConfig MakeConfig() {
  RiskConfig config;
  config.symbol_limits.emplace(
      7, riskgate::SymbolLimitConfig{
             .prev_close_price = 100'000,
             .upper_limit_price = 110'000,
             .lower_limit_price = 90'000,
             .tick_size = 100,
         });
  return config;
}

trading::RiskOrderRequest MakeRequest(trading::Price price) {
  trading::OrderCommand command;
  command.req_id = 1;
  command.order_id = 2;
  command.account_id = 3;
  command.symbol_id = 7;
  command.price = price;
  command.qty = 100;
  command.order_type = trading::OrderType::kLimit;
  return {.command = command};
}

static_assert(riskgate::RiskRule<riskgate::PriceLimitRule, TestContext>);

TEST(PriceLimitRuleTest, AcceptsUpperAndLowerBounds) {
  riskgate::PriceLimitRule rule;
  TestContext context;
  const RiskConfig config = MakeConfig();

  const trading::RiskDecision upper =
      riskgate::test_support::EvaluateRule(
          rule, MakeRequest(110'000), context, config);
  const trading::RiskDecision lower =
      riskgate::test_support::EvaluateRule(
          rule, MakeRequest(90'000), context, config);

  EXPECT_TRUE(upper.approved);
  EXPECT_TRUE(lower.approved);
  EXPECT_EQ(upper.risk_price, 110'000);
  EXPECT_EQ(lower.risk_price, 90'000);
}

TEST(PriceLimitRuleTest, RejectsOneTickOutsideBounds) {
  riskgate::PriceLimitRule rule;
  TestContext context;
  const RiskConfig config = MakeConfig();

  const trading::RiskDecision above =
      riskgate::test_support::EvaluateRule(
          rule, MakeRequest(110'100), context, config);
  const trading::RiskDecision below =
      riskgate::test_support::EvaluateRule(
          rule, MakeRequest(89'900), context, config);

  EXPECT_FALSE(above.approved);
  EXPECT_EQ(above.reject_reason,
            trading::RejectReason::kPriceOutsideLimit);
  EXPECT_FALSE(below.approved);
  EXPECT_EQ(below.reject_reason,
            trading::RejectReason::kPriceOutsideLimit);
}

TEST(PriceLimitRuleTest, RejectsMisalignedTickAndNonPositivePrice) {
  riskgate::PriceLimitRule rule;
  TestContext context;
  const RiskConfig config = MakeConfig();

  const trading::RiskDecision misaligned =
      riskgate::test_support::EvaluateRule(
          rule, MakeRequest(100'050), context, config);
  const trading::RiskDecision zero =
      riskgate::test_support::EvaluateRule(
          rule, MakeRequest(0), context, config);

  EXPECT_FALSE(misaligned.approved);
  EXPECT_EQ(misaligned.reject_reason,
            trading::RejectReason::kInvalidOrder);
  EXPECT_FALSE(zero.approved);
  EXPECT_EQ(zero.reject_reason,
            trading::RejectReason::kInvalidOrder);
}

TEST(PriceLimitRuleTest, MarketOrderUsesUpperLimitAsRiskPrice) {
  riskgate::PriceLimitRule rule;
  TestContext context;
  const RiskConfig config = MakeConfig();
  trading::RiskOrderRequest request = MakeRequest(0);
  request.command.order_type = trading::OrderType::kMarket;

  const trading::RiskDecision decision =
      riskgate::test_support::EvaluateRule(
          rule, request, context, config);

  EXPECT_TRUE(decision.approved);
  EXPECT_EQ(decision.risk_price, 110'000);
}

TEST(PriceLimitRuleTest, RejectsNonZeroMarketPrice) {
  riskgate::PriceLimitRule rule;
  TestContext context;
  const RiskConfig config = MakeConfig();
  trading::RiskOrderRequest request = MakeRequest(100'000);
  request.command.order_type = trading::OrderType::kMarket;

  const trading::RiskDecision decision =
      riskgate::test_support::EvaluateRule(
          rule, request, context, config);

  EXPECT_FALSE(decision.approved);
  EXPECT_EQ(decision.reject_reason,
            trading::RejectReason::kInvalidOrder);
}

TEST(PriceLimitRuleTest, MissingSymbolFailsClosed) {
  riskgate::PriceLimitRule rule;
  TestContext context;
  const RiskConfig config = MakeConfig();
  trading::RiskOrderRequest request = MakeRequest(100'000);
  request.command.symbol_id = 99;

  const trading::RiskDecision decision =
      riskgate::test_support::EvaluateRule(
          rule, request, context, config);

  EXPECT_FALSE(decision.approved);
  EXPECT_EQ(decision.reject_reason,
            trading::RejectReason::kPriceOutsideLimit);
}

TEST(PriceLimitRuleTest, CancelBypassesPriceChecks) {
  riskgate::PriceLimitRule rule;
  TestContext context;
  const RiskConfig config;
  trading::RiskOrderRequest request = MakeRequest(0);
  request.command.cmd_type = trading::CmdType::kCancelOrder;
  request.command.symbol_id = 99;

  const trading::RiskDecision decision =
      riskgate::test_support::EvaluateRule(
          rule, request, context, config);

  EXPECT_TRUE(decision.approved);
}

TEST(PriceLimitRuleTest, ComposesWithRiskPipeline) {
  riskgate::RiskPipeline<riskgate::PriceLimitRule> pipeline{
      riskgate::PriceLimitRule{}};
  TestContext context;
  const RiskConfig config = MakeConfig();

  const trading::RiskDecision decision =
      pipeline.Evaluate(MakeRequest(100'000), context, config);

  EXPECT_TRUE(decision.approved);
  EXPECT_EQ(decision.risk_price, 100'000);
}

}  // namespace
