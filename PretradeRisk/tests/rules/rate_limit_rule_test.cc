#include <gtest/gtest.h>

#include <chrono>

#include "riskgate/common/risk_config.h"
#include "riskgate/rules/concepts.h"
#include "riskgate/rules/pipeline.h"
#include "riskgate/rules/rate_limit_rule.h"
#include "trading_common/events.h"
#include "../support/rule_test_helpers.h"

namespace {

using TimePoint = riskgate::RateLimitState::TimePoint;

struct TestContext {
  riskgate::RateLimitState rate_limit;
};

struct WrongContext {
  int rate_limit{0};
};

static_assert(riskgate::RateLimitContext<TestContext>);
static_assert(!riskgate::RateLimitContext<WrongContext>);
static_assert(riskgate::RiskRule<riskgate::RateLimitRule, TestContext>);

TimePoint AtMilliseconds(std::int64_t milliseconds) {
  return TimePoint{} + std::chrono::milliseconds(milliseconds);
}

trading::OrderCommand MakeCommand(trading::CmdType cmd_type,
                                  trading::OrderId order_id = 1) {
  trading::OrderCommand command;
  command.req_id = order_id + 1000;
  command.cmd_type = cmd_type;
  command.order_type = trading::OrderType::kLimit;
  command.side = trading::Side::kBuy;
  command.symbol_id = 7;
  command.order_id = order_id;
  command.account_id = 9;
  command.price = 100'000;
  command.qty = 100;
  return command;
}

trading::RiskOrderRequest MakeRequest(trading::CmdType cmd_type,
                                      trading::OrderId order_id = 1) {
  return {.command = MakeCommand(cmd_type, order_id)};
}

riskgate::RiskConfig MakeConfig() {
  riskgate::RiskConfig config;
  config.max_orders_per_sec = 1000;
  config.max_cancels_per_sec = 1000;
  config.max_cancel_ratio_bps = 8000;
  config.min_cancel_ratio_samples = 10;
  return config;
}

TEST(RateLimitRuleTest, RejectsNewOrderAtThresholdUntilWindowExpires) {
  TestContext context;
  context.rate_limit.RecordOrder(AtMilliseconds(100));
  context.rate_limit.RecordOrder(AtMilliseconds(100));
  riskgate::RiskConfig config = MakeConfig();
  config.max_orders_per_sec = 2;
  riskgate::RateLimitRule rule;
  const trading::RiskOrderRequest request =
      MakeRequest(trading::CmdType::kNewOrder);

  const trading::RiskDecision rejected =
      riskgate::test_support::EvaluateRuleAt(
          rule, request, context, config, AtMilliseconds(100));
  const trading::RiskDecision recovered =
      riskgate::test_support::EvaluateRuleAt(
          rule, request, context, config, AtMilliseconds(1100));

  EXPECT_FALSE(rejected.approved);
  EXPECT_EQ(rejected.reject_reason, trading::RejectReason::kRateLimited);
  EXPECT_TRUE(recovered.approved);
}

TEST(RateLimitRuleTest, RejectsCancelAtFrequencyThreshold) {
  TestContext context;
  context.rate_limit.RecordCancel(AtMilliseconds(100));
  context.rate_limit.RecordCancel(AtMilliseconds(100));
  riskgate::RiskConfig config = MakeConfig();
  config.max_cancels_per_sec = 2;
  config.min_cancel_ratio_samples = 1000;
  riskgate::RateLimitRule rule;

  const trading::RiskDecision decision =
      riskgate::test_support::EvaluateRuleAt(
          rule, MakeRequest(trading::CmdType::kCancelOrder),
          context, config, AtMilliseconds(100));

  EXPECT_FALSE(decision.approved);
  EXPECT_EQ(decision.reject_reason, trading::RejectReason::kRateLimited);
}

TEST(RateLimitRuleTest, AllowsCancelRatioExactlyAtThreshold) {
  TestContext context;
  for (int index = 0; index < 10; ++index) {
    context.rate_limit.RecordOrder(AtMilliseconds(100));
  }
  for (int index = 0; index < 4; ++index) {
    context.rate_limit.RecordCancel(AtMilliseconds(100));
  }
  riskgate::RiskConfig config = MakeConfig();
  config.max_cancel_ratio_bps = 5000;
  config.min_cancel_ratio_samples = 10;
  riskgate::RateLimitRule rule;

  const trading::RiskDecision decision =
      riskgate::test_support::EvaluateRuleAt(
          rule, MakeRequest(trading::CmdType::kCancelOrder),
          context, config, AtMilliseconds(100));

  EXPECT_TRUE(decision.approved);
}

TEST(RateLimitRuleTest, RejectsCancelRatioAboveThreshold) {
  TestContext context;
  for (int index = 0; index < 10; ++index) {
    context.rate_limit.RecordOrder(AtMilliseconds(100));
  }
  for (int index = 0; index < 5; ++index) {
    context.rate_limit.RecordCancel(AtMilliseconds(100));
  }
  riskgate::RiskConfig config = MakeConfig();
  config.max_cancel_ratio_bps = 5000;
  config.min_cancel_ratio_samples = 10;
  riskgate::RateLimitRule rule;

  const trading::RiskDecision decision =
      riskgate::test_support::EvaluateRuleAt(
          rule, MakeRequest(trading::CmdType::kCancelOrder),
          context, config, AtMilliseconds(100));

  EXPECT_FALSE(decision.approved);
  EXPECT_EQ(decision.reject_reason, trading::RejectReason::kRateLimited);
}

TEST(RateLimitRuleTest, SkipsCancelRatioBelowMinimumSamples) {
  TestContext context;
  context.rate_limit.RecordOrder(AtMilliseconds(100));
  context.rate_limit.RecordCancel(AtMilliseconds(100));
  riskgate::RiskConfig config = MakeConfig();
  config.max_cancel_ratio_bps = 0;
  config.min_cancel_ratio_samples = 10;
  riskgate::RateLimitRule rule;

  const trading::RiskDecision decision =
      riskgate::test_support::EvaluateRuleAt(
          rule, MakeRequest(trading::CmdType::kCancelOrder),
          context, config, AtMilliseconds(100));

  EXPECT_TRUE(decision.approved);
}

TEST(RateLimitRuleTest, StateRecordsAndResetsBothCounters) {
  riskgate::RateLimitState state;
  state.RecordOrder(AtMilliseconds(10));
  state.RecordCancel(AtMilliseconds(10));

  EXPECT_EQ(state.OrderCount(AtMilliseconds(10)), 1U);
  EXPECT_EQ(state.CancelCount(AtMilliseconds(10)), 1U);

  state.Reset();
  EXPECT_EQ(state.OrderCount(AtMilliseconds(10)), 0U);
  EXPECT_EQ(state.CancelCount(AtMilliseconds(10)), 0U);
}

TEST(RateLimitRuleTest, ComposesWithRiskPipeline) {
  TestContext context;
  context.rate_limit.RecordOrder();
  riskgate::RiskConfig config = MakeConfig();
  config.max_orders_per_sec = 1;
  riskgate::RiskPipeline<riskgate::RateLimitRule> pipeline{
      riskgate::RateLimitRule{}};

  const trading::RiskDecision decision = pipeline.Evaluate(
      MakeRequest(trading::CmdType::kNewOrder), context, config);

  EXPECT_FALSE(decision.approved);
  EXPECT_EQ(decision.reject_reason, trading::RejectReason::kRateLimited);
}

}  // namespace
