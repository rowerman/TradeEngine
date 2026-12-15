#include <gtest/gtest.h>

#include <vector>

#include "riskgate/common/risk_config.h"
#include "riskgate/rules/concepts.h"
#include "riskgate/rules/pipeline.h"
#include "trading_common/events.h"

namespace {

struct TestContext {
  int value{0};
};

class RecordingRule {
 public:
  RecordingRule(int id, bool approved, std::vector<int>* calls,
                trading::RejectReason reason = trading::RejectReason::kNone)
      : id_(id), approved_(approved), calls_(calls), reason_(reason) {}

  bool Check(
      const trading::RiskOrderRequest& request,
      TestContext& context,
      const riskgate::RiskConfig& config,
      trading::RiskDecision& decision) const {
    static_cast<void>(request);
    static_cast<void>(context);
    static_cast<void>(config);
    calls_->push_back(id_);
    if (!approved_) {
      return riskgate::RejectInPlace(decision, reason_);
    }
    return true;
  }

 private:
  int id_;
  bool approved_;
  std::vector<int>* calls_;
  trading::RejectReason reason_;
};

class WrongRule {
 public:
  int Check(const trading::RiskOrderRequest&,
            TestContext&,
            const riskgate::RiskConfig&) const {
    return 0;
  }
};

class LegacyRule {
 public:
  trading::RiskDecision Check(
      const trading::RiskOrderRequest& request,
      TestContext&,
      const riskgate::RiskConfig&) const {
    return riskgate::MakePassDecision(request.command);
  }
};

static_assert(riskgate::RiskRule<RecordingRule, TestContext>);
static_assert(!riskgate::RiskRule<WrongRule, TestContext>);
static_assert(!riskgate::RiskRule<LegacyRule, TestContext>);

trading::RiskOrderRequest MakeRequest() {
  trading::OrderCommand command;
  command.req_id = 1001;
  command.cmd_type = trading::CmdType::kNewOrder;
  command.side = trading::Side::kBuy;
  command.order_type = trading::OrderType::kLimit;
  command.symbol_id = 7;
  command.order_id = 2001;
  command.account_id = 3001;
  command.price = 105'000;
  command.qty = 100;
  command.timestamp_ns = 4001;
  return {.command = command};
}

TEST(RiskPipelineTest, EvaluatesRulesInOrderWhenAllPass) {
  std::vector<int> calls;
  riskgate::RiskPipeline pipeline(
      RecordingRule(1, true, &calls),
      RecordingRule(2, true, &calls),
      RecordingRule(3, true, &calls));
  TestContext context;
  const riskgate::RiskConfig config;
  const trading::RiskOrderRequest request = MakeRequest();
  const trading::OrderCommand& command = request.command;

  const trading::RiskDecision decision =
      pipeline.Evaluate(request, context, config);

  EXPECT_EQ(calls, (std::vector<int>{1, 2, 3}));
  EXPECT_TRUE(decision.approved);
  EXPECT_EQ(decision.req_id, command.req_id);
  EXPECT_EQ(decision.order_id, command.order_id);
  EXPECT_EQ(decision.account_id, command.account_id);
  EXPECT_EQ(decision.approved_qty, command.qty);
  EXPECT_EQ(decision.risk_price, command.price);
}

TEST(RiskPipelineTest, StopsAtFirstRejectedRule) {
  std::vector<int> calls;
  riskgate::RiskPipeline pipeline(
      RecordingRule(1, true, &calls),
      RecordingRule(2, false, &calls, trading::RejectReason::kRateLimited),
      RecordingRule(3, true, &calls));
  TestContext context;
  const riskgate::RiskConfig config;
  const trading::RiskOrderRequest request = MakeRequest();

  const trading::RiskDecision decision =
      pipeline.Evaluate(request, context, config);

  EXPECT_EQ(calls, (std::vector<int>{1, 2}));
  EXPECT_FALSE(decision.approved);
  EXPECT_EQ(decision.approved_qty, 0);
  EXPECT_EQ(decision.reject_reason, trading::RejectReason::kRateLimited);
}

TEST(RiskPipelineTest, EmptyPipelineReturnsCompletePassDecision) {
  riskgate::RiskPipeline<> pipeline;
  TestContext context;
  const riskgate::RiskConfig config;
  const trading::RiskOrderRequest request = MakeRequest();
  const trading::OrderCommand& command = request.command;

  const trading::RiskDecision decision =
      pipeline.Evaluate(request, context, config);

  EXPECT_TRUE(decision.approved);
  EXPECT_EQ(decision.req_id, command.req_id);
  EXPECT_EQ(decision.order_id, command.order_id);
  EXPECT_EQ(decision.account_id, command.account_id);
  EXPECT_EQ(decision.risk_price, command.price);
  EXPECT_EQ(decision.approved_qty, command.qty);
  EXPECT_EQ(decision.cmd_type, command.cmd_type);
  EXPECT_EQ(decision.reject_reason, trading::RejectReason::kNone);
}

TEST(RiskPipelineTest, RejectInPlaceClearsApprovalFields) {
  const trading::RiskOrderRequest request = MakeRequest();
  trading::RiskDecision decision =
      riskgate::MakePassDecision(request.command);
  decision.risk_price = 110'000;
  decision.frozen_amount = 1'000;

  const bool passed = riskgate::RejectInPlace(
      decision, trading::RejectReason::kSelfTrade);

  EXPECT_FALSE(passed);
  EXPECT_FALSE(decision.approved);
  EXPECT_EQ(decision.approved_qty, 0);
  EXPECT_EQ(decision.frozen_amount, 0);
  EXPECT_EQ(decision.risk_price, 110'000);
  EXPECT_EQ(decision.reject_reason, trading::RejectReason::kSelfTrade);
}

}  // namespace
