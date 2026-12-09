#pragma once

#include "riskgate/common/risk_config.h"
#include "riskgate/rules/concepts.h"
#include "trading_common/events.h"

namespace riskgate {

// 校验限价类订单边界和 tick 对齐，并为市价单设置保守风险价。
class PriceLimitRule {
 public:
  template <typename Context>
  trading::RiskDecision Check(
      const trading::RiskOrderRequest& request,
      Context& context,
      const RiskConfig& config) const {
    const trading::OrderCommand& command = request.command;
    static_cast<void>(context);
    if (command.cmd_type == trading::CmdType::kCancelOrder) {
      return MakePassDecision(command);
    }

    const auto symbol = config.symbol_limits.find(command.symbol_id);
    if (symbol == config.symbol_limits.end()) {
      return MakeRejectDecision(
          command, trading::RejectReason::kPriceOutsideLimit);
    }

    const SymbolLimitConfig& limit = symbol->second;
    if (limit.prev_close_price <= 0 || limit.lower_limit_price <= 0 ||
        limit.upper_limit_price < limit.prev_close_price ||
        limit.lower_limit_price > limit.prev_close_price ||
        limit.tick_size <= 0) {
      return MakeRejectDecision(
          command, trading::RejectReason::kSystemUnavailable);
    }

    if (command.order_type == trading::OrderType::kMarket) {
      if (command.price != 0) {
        return MakeRejectDecision(
            command, trading::RejectReason::kInvalidOrder);
      }
      trading::RiskDecision decision = MakePassDecision(command);
      decision.risk_price = limit.upper_limit_price;
      return decision;
    }

    if (command.order_type != trading::OrderType::kLimit &&
        command.order_type != trading::OrderType::kIOC &&
        command.order_type != trading::OrderType::kFOK) {
      return MakeRejectDecision(
          command, trading::RejectReason::kInvalidOrder);
    }
    if (command.price <= 0 ||
        command.price % limit.tick_size != 0) {
      return MakeRejectDecision(
          command, trading::RejectReason::kInvalidOrder);
    }
    if (command.price < limit.lower_limit_price ||
        command.price > limit.upper_limit_price) {
      return MakeRejectDecision(
          command, trading::RejectReason::kPriceOutsideLimit);
    }

    trading::RiskDecision decision = MakePassDecision(command);
    decision.risk_price = command.price;
    return decision;
  }
};

}  // namespace riskgate
