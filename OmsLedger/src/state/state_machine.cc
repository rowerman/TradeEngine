#include "omsledger/state/state_machine.h"

#include <limits>
#include <utility>

namespace oms {

OrderStateMachine::OrderStateMachine(OrderMachineContext context,
                                     OrderState initial_state)
    : context_(std::move(context)),
      state_(std::move(initial_state)),
      cumulative_notional_(context_.cumulative_notional) {}

EventApplyResult OrderStateMachine::Apply(
    const trading::MatchEvent& event) {
  return std::visit(
      overloaded{
          [this](const trading::OrderAckEvent& value) {
            return ApplyAck(value);
          },
          [this](const trading::TradeEvent& value) {
            return ApplyTrade(value);
          },
          [this](const trading::OrderCanceledEvent& value) {
            return ApplyCanceled(value);
          },
          [this](const trading::OrderRejectedEvent& value) {
            return ApplyRejected(value);
          },
      },
      event);
}

EventApplyResult OrderStateMachine::ApplyAck(
    const trading::OrderAckEvent& event) {
  if (!MatchesOrder(event.order_id, event.account_id, event.symbol_id,
                    event.side) ||
      event.qty <= 0 || event.price < 0) {
    return EventApplyResult::kInvalidEvent;
  }
  if (IsTerminal(state_)) {
    return EventApplyResult::kIgnored;
  }

  if (const auto* working = std::get_if<StateWorking>(&state_)) {
    return event.qty == working->leaves_qty + working->cum_qty
               ? EventApplyResult::kDuplicate
               : EventApplyResult::kInvalidEvent;
  }
  if (!std::holds_alternative<StateCreated>(state_)) {
    return EventApplyResult::kInvalidEvent;
  }

  const trading::Price freeze_price =
      context_.orig_freeze_price > 0 ? context_.orig_freeze_price
                                     : event.price;
  state_ = StateWorking{
      .leaves_qty = event.qty,
      .cum_qty = 0,
      .orig_freeze_price = freeze_price,
      .frozen_cash = context_.frozen_cash,
      .fee_terms = context_.fee_terms,
  };
  cumulative_notional_ = context_.cumulative_notional;
  return EventApplyResult::kApplied;
}

EventApplyResult OrderStateMachine::ApplyTrade(
    const trading::TradeEvent& event) {
  if (event.trade_id == 0 || event.symbol_id == 0 ||
      event.exec_price <= 0 || event.exec_qty <= 0 ||
      event.maker_leaves_qty < 0 || event.taker_leaves_qty < 0) {
    return EventApplyResult::kInvalidEvent;
  }

  const bool is_maker = event.maker_order_id == context_.order_id;
  const bool is_taker = event.taker_order_id == context_.order_id;
  if (is_maker == is_taker) {
    return EventApplyResult::kInvalidEvent;
  }

  const trading::Side event_side =
      is_taker
          ? event.aggressor_side
          : (event.aggressor_side == trading::Side::kBuy
                 ? trading::Side::kSell
                 : trading::Side::kBuy);
  const trading::AccountId account_id =
      is_taker ? event.taker_account_id : event.maker_account_id;
  const trading::Qty leaves_qty =
      is_taker ? event.taker_leaves_qty : event.maker_leaves_qty;
  if (!MatchesOrder(context_.order_id, account_id, event.symbol_id,
                    event_side)) {
    return EventApplyResult::kInvalidEvent;
  }
  if (processed_trade_ids_.contains(event.trade_id)) {
    return EventApplyResult::kDuplicate;
  }
  if (IsTerminal(state_)) {
    return EventApplyResult::kIgnored;
  }

  auto* working = std::get_if<StateWorking>(&state_);
  if (working == nullptr) {
    return EventApplyResult::kInvalidEvent;
  }
  if (leaves_qty >= working->leaves_qty) {
    return EventApplyResult::kIgnored;
  }

  const trading::Qty expected_leaves =
      working->leaves_qty - event.exec_qty;
  constexpr trading::Qty kMaxQty =
      std::numeric_limits<trading::Qty>::max();
  if (expected_leaves < 0 || leaves_qty != expected_leaves ||
      event.exec_qty > kMaxQty - working->cum_qty ||
      !AccumulateNotional(event.exec_price, event.exec_qty)) {
    return EventApplyResult::kInvalidEvent;
  }

  working->leaves_qty = leaves_qty;
  working->cum_qty += event.exec_qty;
  processed_trade_ids_.insert(event.trade_id);

  if (working->leaves_qty == 0) {
    state_ = StateFilled{
        .filled_qty = working->cum_qty,
        .avg_price = cumulative_notional_ / working->cum_qty,
        .total_fee = 0,
    };
  }
  return EventApplyResult::kApplied;
}

EventApplyResult OrderStateMachine::ApplyCanceled(
    const trading::OrderCanceledEvent& event) {
  if (event.canceled_qty <= 0 ||
      !MatchesOrder(event.order_id, event.account_id, event.symbol_id,
                    event.side)) {
    return EventApplyResult::kInvalidEvent;
  }
  if (IsTerminal(state_)) {
    return EventApplyResult::kIgnored;
  }

  auto* working = std::get_if<StateWorking>(&state_);
  if (working == nullptr || event.canceled_qty != working->leaves_qty) {
    return EventApplyResult::kInvalidEvent;
  }

  state_ = StateCanceled{
      .filled_qty = working->cum_qty,
      .canceled_qty = working->leaves_qty,
  };
  return EventApplyResult::kApplied;
}

EventApplyResult OrderStateMachine::ApplyRejected(
    const trading::OrderRejectedEvent& event) {
  if (!MatchesOrder(event.order_id, event.account_id, event.symbol_id,
                    event.side)) {
    return EventApplyResult::kInvalidEvent;
  }
  if (IsTerminal(state_)) {
    return EventApplyResult::kIgnored;
  }

  if (event.cmd_type == trading::CmdType::kCancelOrder) {
    return EventApplyResult::kIgnored;
  }
  if (!std::holds_alternative<StateCreated>(state_) ||
      event.reason == trading::RejectReason::kNone) {
    return EventApplyResult::kInvalidEvent;
  }

  state_ = StateRejected{.reject_reason = event.reason};
  return EventApplyResult::kApplied;
}

bool OrderStateMachine::MatchesOrder(
    trading::OrderId order_id, trading::AccountId account_id,
    trading::SymbolId symbol_id, trading::Side side) const noexcept {
  return order_id == context_.order_id &&
         account_id == context_.account_id &&
         symbol_id == context_.symbol_id &&
         side == context_.side;
}

bool OrderStateMachine::AccumulateNotional(trading::Price price,
                                           trading::Qty qty) noexcept {
  constexpr std::int64_t kMax =
      std::numeric_limits<std::int64_t>::max();
  if (price > kMax / qty) {
    return false;
  }
  const std::int64_t delta = price * qty;
  if (cumulative_notional_ > kMax - delta) {
    return false;
  }
  cumulative_notional_ += delta;
  return true;
}

}  // namespace oms
