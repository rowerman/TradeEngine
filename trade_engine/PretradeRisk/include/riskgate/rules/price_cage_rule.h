#pragma once

#include <cstdint>

#include "riskgate/rules/concepts.h"
#include "trading_common/events.h"

namespace riskgate {

// 按昨收价和配置比例限制限价类订单的申报价格。
class PriceCageRule {
 public:
  template <typename Context>
  bool Check(
      const trading::RiskOrderRequest& request,
      Context& context,
      const RiskConfig& config,
      trading::RiskDecision& decision) const {
    static_cast<void>(context);
    const trading::OrderCommand& command = request.command;
    if (command.cmd_type == trading::CmdType::kCancelOrder ||
        command.order_type == trading::OrderType::kMarket) {
      return true;
    }
    if (command.order_type != trading::OrderType::kLimit &&
        command.order_type != trading::OrderType::kIOC &&
        command.order_type != trading::OrderType::kFOK) {
      return RejectInPlace(
          decision, trading::RejectReason::kInvalidOrder);
    }
    if (command.price <= 0) {
      return RejectInPlace(
          decision, trading::RejectReason::kInvalidOrder);
    }

    const auto symbol = config.symbol_limits.find(command.symbol_id);
    if (symbol == config.symbol_limits.end()) {
      return RejectInPlace(
          decision, trading::RejectReason::kPriceOutsideLimit);
    }

    const SymbolLimitConfig& limit = symbol->second;
    if (limit.prev_close_price <= 0 ||
        config.price_cage_ratio_bps > 10'000) {
      return RejectInPlace(
          decision, trading::RejectReason::kSystemUnavailable);
    }

    __extension__ typedef __int128 WideInt;
    const WideInt price_weight =
        static_cast<WideInt>(command.price) * 10'000;
    const WideInt lower_weight =
        static_cast<WideInt>(limit.prev_close_price) *
        (10'000 - config.price_cage_ratio_bps);
    const WideInt upper_weight =
        static_cast<WideInt>(limit.prev_close_price) *
        (10'000 + config.price_cage_ratio_bps);
    if (price_weight < lower_weight || price_weight > upper_weight) {
      return RejectInPlace(
          decision, trading::RejectReason::kPriceOutsideLimit);
    }
    return true;
  }
};

}  // namespace riskgate
