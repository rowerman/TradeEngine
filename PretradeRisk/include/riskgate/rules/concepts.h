#pragma once

#include <concepts>

#include "riskgate/common/risk_config.h"
#include "trading_common/events.h"

namespace riskgate {

template <typename Rule, typename Context>
concept RiskRule = requires(const Rule& rule,
                            const trading::RiskOrderRequest& request,
                            Context& context,
                            const RiskConfig& config) {
  {
    rule.Check(request, context, config)
  } -> std::same_as<trading::RiskDecision>;
};

// 从命令构造默认通过结果，供各规则补齐自身判断。
inline trading::RiskDecision MakePassDecision(
    const trading::OrderCommand& command) noexcept {
  trading::RiskDecision decision;
  decision.req_id = command.req_id;
  decision.order_id = command.order_id;
  decision.account_id = command.account_id;
  decision.risk_price = command.price;
  decision.approved_qty = command.qty;
  decision.cmd_type = command.cmd_type;
  decision.approved = true;
  decision.reject_reason = trading::RejectReason::kNone;
  return decision;
}

// 从默认通过结果构造拒绝结果。
inline trading::RiskDecision MakeRejectDecision(
    const trading::OrderCommand& command,
    trading::RejectReason reason) noexcept {
  trading::RiskDecision decision = MakePassDecision(command);
  decision.approved = false;
  decision.approved_qty = 0;
  decision.reject_reason = reason;
  return decision;
}

}  // namespace riskgate
