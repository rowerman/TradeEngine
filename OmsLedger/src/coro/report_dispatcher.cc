#include "omsledger/coro/report_dispatcher.h"

#include <stdexcept>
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
    ReportTransactionSink& transaction, std::size_t queue_capacity)
    : transaction_(transaction), queue_(queue_capacity) {
  if (queue_capacity == 0) {
    throw std::invalid_argument("ReportDispatcher 队列容量不能为 0");
  }
}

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

void ReportDispatcher::Enqueue(trading::MatchEvent event) {
  {
    std::unique_lock lock{queue_mutex_};
    not_full_.wait(lock, [this] {
      return queue_size_ < queue_.size();
    });
    queue_[(queue_head_ + queue_size_) % queue_.size()] =
        std::move(event);
    ++queue_size_;
  }
  not_empty_.notify_one();
}

bool ReportDispatcher::TryPop(trading::MatchEvent& event) {
  {
    std::lock_guard lock{queue_mutex_};
    if (queue_size_ == 0) {
      return false;
    }
    event = std::move(queue_[queue_head_]);
    queue_head_ = (queue_head_ + 1) % queue_.size();
    --queue_size_;
  }
  not_full_.notify_one();
  return true;
}

std::optional<trading::MatchEvent> ReportDispatcher::WaitPop(
    std::stop_token stop_token) {
  std::optional<trading::MatchEvent> event;
  {
    std::unique_lock lock{queue_mutex_};
    not_empty_.wait(lock, stop_token, [this] {
      return queue_size_ != 0;
    });
    if (queue_size_ == 0) {
      return std::nullopt;
    }
    event.emplace(std::move(queue_[queue_head_]));
    queue_head_ = (queue_head_ + 1) % queue_.size();
    --queue_size_;
  }
  not_full_.notify_one();
  return event;
}

std::size_t ReportDispatcher::capacity() const {
  std::lock_guard lock{queue_mutex_};
  return queue_.size();
}

std::size_t ReportDispatcher::size() const {
  std::lock_guard lock{queue_mutex_};
  return queue_size_;
}

bool ReportDispatcher::empty() const {
  std::lock_guard lock{queue_mutex_};
  return queue_size_ == 0;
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
