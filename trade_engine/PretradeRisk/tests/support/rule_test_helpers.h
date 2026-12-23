#pragma once

#include <gtest/gtest.h>

#include "riskgate/rules/concepts.h"

namespace riskgate::test_support {

template <typename Rule, typename Context>
trading::RiskDecision EvaluateRule(
    const Rule& rule,
    const trading::RiskOrderRequest& request,
    Context& context,
    const RiskConfig& config) {
  trading::RiskDecision decision =
      MakePassDecision(request.command);
  const bool passed =
      rule.Check(request, context, config, decision);
  EXPECT_EQ(passed, decision.approved);
  return decision;
}

template <typename Rule, typename Context, typename TimePoint>
trading::RiskDecision EvaluateRuleAt(
    const Rule& rule,
    const trading::RiskOrderRequest& request,
    Context& context,
    const RiskConfig& config,
    TimePoint now) {
  trading::RiskDecision decision =
      MakePassDecision(request.command);
  const bool passed =
      rule.CheckAt(request, context, config, now, decision);
  EXPECT_EQ(passed, decision.approved);
  return decision;
}

}  // namespace riskgate::test_support
