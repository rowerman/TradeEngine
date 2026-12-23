#pragma once

#include <cstdint>
#include <unordered_set>

#include "omsledger/state/order_state.h"

namespace oms {

// 状态机绑定的订单身份与不可变冻结条款。
struct OrderMachineContext {
  trading::OrderId order_id{0};
  trading::AccountId account_id{0};
  trading::SymbolId symbol_id{0};
  trading::Side side{trading::Side::kBuy};
  trading::Price orig_freeze_price{0};
  std::int64_t frozen_cash{0};
  trading::OrderFeeTerms fee_terms{};
  // 恢复已有订单时用于继续计算成交均价。
  std::int64_t cumulative_notional{0};
};

enum class EventApplyResult {
  kApplied,
  kDuplicate,
  kIgnored,
  kInvalidEvent,
};

// 单订单、单线程状态机；事件到达顺序由调用方串行化。
class OrderStateMachine {
 public:
  OrderStateMachine(OrderMachineContext context, OrderState initial_state);

  // 消费一份回报，所有失败均不产生部分状态修改。
  EventApplyResult Apply(const trading::MatchEvent& event);

  const OrderState& state() const noexcept { return state_; }
  const OrderMachineContext& context() const noexcept { return context_; }

  bool HasProcessedTrade(trading::TradeId trade_id) const noexcept {
    return processed_trade_ids_.contains(trade_id);
  }

 private:
  EventApplyResult ApplyAck(const trading::OrderAckEvent& event);
  EventApplyResult ApplyTrade(const trading::TradeEvent& event);
  EventApplyResult ApplyCanceled(
      const trading::OrderCanceledEvent& event);
  EventApplyResult ApplyRejected(
      const trading::OrderRejectedEvent& event);

  bool MatchesOrder(trading::OrderId order_id,
                    trading::AccountId account_id,
                    trading::SymbolId symbol_id,
                    trading::Side side) const noexcept;
  bool AccumulateNotional(trading::Price price,
                          trading::Qty qty) noexcept;

  OrderMachineContext context_;
  OrderState state_;
  std::int64_t cumulative_notional_{0};
  std::unordered_set<trading::TradeId> processed_trade_ids_;
};

}  // namespace oms
