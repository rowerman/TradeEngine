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

  trading::RiskDecision Check(
      const trading::OrderCommand& command,
      TestContext& context,
      const riskgate::RiskConfig& config) const {
    static_cast<void>(context);
    static_cast<void>(config);
    calls_->push_back(id_);
    if (!approved_) {
      return riskgate::MakeRejectDecision(command, reason_);
    }
    return riskgate::MakePassDecision(command);
  }

 private:
  int id_;
  bool approved_;
  std::vector<int>* calls_;
  trading::RejectReason reason_;
};

class WrongRule {
 public:
  int Check(const trading::OrderCommand&,
            TestContext&,
            const riskgate::RiskConfig&) const {
    return 0;
  }
};

static_assert(riskgate::RiskRule<RecordingRule, TestContext>);
static_assert(!riskgate::RiskRule<WrongRule, TestContext>);

trading::OrderCommand MakeCommand() {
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
  return command;
}

TEST(RiskPipelineTest, EvaluatesRulesInOrderWhenAllPass) {
  std::vector<int> calls;
  riskgate::RiskPipeline pipeline(
      RecordingRule(1, true, &calls),
      RecordingRule(2, true, &calls),
      RecordingRule(3, true, &calls));
  TestContext context;
  const riskgate::RiskConfig config;
  const trading::OrderCommand command = MakeCommand();

  const trading::RiskDecision decision =
      pipeline.Evaluate(command, context, config);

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
  const trading::OrderCommand command = MakeCommand();

  const trading::RiskDecision decision =
      pipeline.Evaluate(command, context, config);

  EXPECT_EQ(calls, (std::vector<int>{1, 2}));
  EXPECT_FALSE(decision.approved);
  EXPECT_EQ(decision.approved_qty, 0);
  EXPECT_EQ(decision.reject_reason, trading::RejectReason::kRateLimited);
}

TEST(RiskPipelineTest, EmptyPipelineReturnsCompletePassDecision) {
  riskgate::RiskPipeline<> pipeline;
  TestContext context;
  const riskgate::RiskConfig config;
  const trading::OrderCommand command = MakeCommand();

  const trading::RiskDecision decision =
      pipeline.Evaluate(command, context, config);

  EXPECT_TRUE(decision.approved);
  EXPECT_EQ(decision.req_id, command.req_id);
  EXPECT_EQ(decision.order_id, command.order_id);
  EXPECT_EQ(decision.account_id, command.account_id);
  EXPECT_EQ(decision.risk_price, command.price);
  EXPECT_EQ(decision.approved_qty, command.qty);
  EXPECT_EQ(decision.cmd_type, command.cmd_type);
  EXPECT_EQ(decision.reject_reason, trading::RejectReason::kNone);
}

}  // namespace
