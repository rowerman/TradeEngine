#include "omsledger/coro/report_dispatcher.h"

#include <type_traits>
#include <utility>
#include <variant>

namespace oms {
namespace {

trading::OrderId EventOrderId(const trading::MatchEvent& event) noexcept {
  return std::visit(
      [](const auto& value) {
        using Event = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<Event, trading::TradeEvent>) {
          return trading::OrderId{0};
        } else {
          return value.order_id;
        }
      },
      event);
}

}  // namespace

ReportDispatcher::ReportDispatcher(
    ReportTransactionSink& transaction)
    : transaction_(transaction) {}

bool ReportDispatcher::RegisterOrder(
    OrderMachineContext context, OrderState initial_state) {
  if (context.order_id == 0 ||
      orders_.contains(context.order_id)) {
    return false;
  }

  orders_.try_emplace(context.order_id, std::move(context),
                      std::move(initial_state));
  return true;
}

const OrderStateMachine* ReportDispatcher::FindOrder(
    trading::OrderId order_id) const noexcept {
  const auto found = orders_.find(order_id);
  return found == orders_.end() ? nullptr : &found->second;
}

ReportDispatchStatus ReportDispatcher::Dispatch(
    const trading::MatchEvent& event) {
  if (const auto* trade = std::get_if<trading::TradeEvent>(&event)) {
    return DispatchTrade(*trade);
  }
  return DispatchOrderEvent(event);
}

ReportDispatchStatus ReportDispatcher::DispatchOrderEvent(
    const trading::MatchEvent& event) {
  const trading::OrderId order_id = EventOrderId(event);
  if (order_id == 0) {
    return ReportDispatchStatus::kInvalidEvent;
  }

  auto found = orders_.find(order_id);
  if (found == orders_.end()) {
    return ReportDispatchStatus::kUnknownOrder;
  }

  OrderStateMachine candidate = found->second;
  switch (candidate.Apply(event)) {
    case EventApplyResult::kDuplicate:
      return ReportDispatchStatus::kDuplicate;
    case EventApplyResult::kIgnored:
      return ReportDispatchStatus::kIgnored;
    case EventApplyResult::kInvalidEvent:
      return ReportDispatchStatus::kInvalidEvent;
    case EventApplyResult::kApplied:
      break;
  }

  // 先提交事务，再替换内存状态，失败时不产生部分推进。
  if (!transaction_.CommitOrderEvent(OrderEventCommit{
          .event = event,
          .next_state = candidate.state(),
      })) {
    return ReportDispatchStatus::kTransactionError;
  }
  found->second = std::move(candidate);
  return ReportDispatchStatus::kApplied;
}

ReportDispatchStatus ReportDispatcher::DispatchTrade(
    const trading::TradeEvent& event) {
  if (event.maker_order_id == 0 || event.taker_order_id == 0 ||
      event.maker_order_id == event.taker_order_id) {
    return ReportDispatchStatus::kInvalidEvent;
  }

  auto maker_found = orders_.find(event.maker_order_id);
  auto taker_found = orders_.find(event.taker_order_id);
  if (maker_found == orders_.end() ||
      taker_found == orders_.end()) {
    return ReportDispatchStatus::kUnknownOrder;
  }

  OrderStateMachine maker_candidate = maker_found->second;
  OrderStateMachine taker_candidate = taker_found->second;
  const EventApplyResult maker_result = maker_candidate.Apply(event);
  const EventApplyResult taker_result = taker_candidate.Apply(event);

  if (maker_result == EventApplyResult::kDuplicate &&
      taker_result == EventApplyResult::kDuplicate) {
    return ReportDispatchStatus::kDuplicate;
  }
  if (maker_result == EventApplyResult::kIgnored &&
      taker_result == EventApplyResult::kIgnored) {
    return ReportDispatchStatus::kIgnored;
  }
  if (maker_result != EventApplyResult::kApplied ||
      taker_result != EventApplyResult::kApplied) {
    return ReportDispatchStatus::kInvalidEvent;
  }

  const OrderMachineContext& buyer_context =
      event.aggressor_side == trading::Side::kBuy
          ? taker_found->second.context()
          : maker_found->second.context();
  if (!transaction_.SettleTrade(TradeSettlementRequest{
          .trade = event,
          .maker_fee_terms = maker_found->second.context().fee_terms,
          .taker_fee_terms = taker_found->second.context().fee_terms,
          .buyer_orig_freeze_price =
              buyer_context.orig_freeze_price,
      })) {
    return ReportDispatchStatus::kTransactionError;
  }

  maker_found->second = std::move(maker_candidate);
  taker_found->second = std::move(taker_candidate);
  return ReportDispatchStatus::kApplied;
}

}  // namespace oms
