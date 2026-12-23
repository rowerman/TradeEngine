#include "omsledger/coro/report_dispatcher.h"

#include <cstdint>
#include <memory>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>

#include "trading_common/spin_wait.h"

namespace oms {
namespace {

static_assert(std::is_nothrow_move_constructible_v<trading::MatchEvent>);
static_assert(std::is_nothrow_move_assignable_v<trading::MatchEvent>);
static_assert(std::atomic<std::size_t>::is_always_lock_free);
static_assert(std::atomic<std::uint8_t>::is_always_lock_free);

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
    : transaction_(transaction),
      queue_capacity_(queue_capacity),
      queue_index_mask_(
          queue_capacity != 0 &&
                  (queue_capacity & (queue_capacity - 1)) == 0
              ? queue_capacity - 1
              : 0),
      use_index_mask_(
          queue_capacity != 0 &&
          (queue_capacity & (queue_capacity - 1)) == 0) {
  if (queue_capacity == 0) {
    throw std::invalid_argument("ReportDispatcher 队列容量不能为 0");
  }

  queue_cells_ = std::make_unique<QueueCell[]>(queue_capacity);
  for (std::size_t index = 0; index < queue_capacity; ++index) {
    queue_cells_[index].sequence.store(index, std::memory_order_relaxed);
  }
}

ReportDispatcher::~ReportDispatcher() {
  if (queue_capacity_ == 1) {
    if (single_slot_state_.load(std::memory_order_acquire) == 2) {
      std::destroy_at(DataAt(queue_cells_[0]));
    }
    return;
  }

  std::size_t position = dequeue_position_.load(std::memory_order_relaxed);
  const std::size_t end = enqueue_position_.load(std::memory_order_relaxed);
  while (position != end) {
    QueueCell& cell = CellAt(position);
    if (cell.sequence.load(std::memory_order_acquire) == position + 1) {
      std::destroy_at(DataAt(cell));
    }
    ++position;
  }
}

ReportDispatcher::QueueCell& ReportDispatcher::CellAt(
    std::size_t position) noexcept {
  const std::size_t index =
      use_index_mask_ ? position & queue_index_mask_
                      : position % queue_capacity_;
  return queue_cells_[index];
}

trading::MatchEvent* ReportDispatcher::DataAt(
    QueueCell& cell) noexcept {
  return std::launder(
      reinterpret_cast<trading::MatchEvent*>(cell.storage.data()));
}

bool ReportDispatcher::TryEnqueue(
    trading::MatchEvent&& event) noexcept {
  // 容量 1 时用三态单槽避免逻辑位置映射到同一序号。
  if (queue_capacity_ == 1) {
    std::uint8_t expected = 0;
    if (!single_slot_state_.compare_exchange_strong(
            expected, 1, std::memory_order_acq_rel,
            std::memory_order_acquire)) {
      return false;
    }
    std::construct_at(DataAt(queue_cells_[0]), std::move(event));
    single_slot_state_.store(2, std::memory_order_release);
    return true;
  }

  std::size_t position =
      enqueue_position_.load(std::memory_order_relaxed);
  // 成功预约后发布序号；消费者释放槽位时把序号推进一整圈。
  for (;;) {
    QueueCell& cell = CellAt(position);
    const std::size_t sequence =
        cell.sequence.load(std::memory_order_acquire);
    const auto distance = static_cast<std::intptr_t>(sequence - position);

    if (distance == 0) {
      if (enqueue_position_.compare_exchange_weak(
              position, position + 1, std::memory_order_relaxed)) {
        std::construct_at(DataAt(cell), std::move(event));
        cell.sequence.store(position + 1, std::memory_order_release);
        return true;
      }
    } else if (distance < 0) {
      return false;
    } else {
      position = enqueue_position_.load(std::memory_order_relaxed);
    }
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
  static_cast<void>(EnqueueCountingBackpressure(std::move(event)));
}

std::uint64_t ReportDispatcher::EnqueueCountingBackpressure(
    trading::MatchEvent event) {
  trading::SpinWait wait;
  std::uint64_t backpressure_retries = 0;
  while (!TryEnqueue(std::move(event))) {
    ++backpressure_retries;
    wait.Wait();
  }
  return backpressure_retries;
}

bool ReportDispatcher::TryPop(trading::MatchEvent& event) {
  if (queue_capacity_ == 1) {
    if (single_slot_state_.load(std::memory_order_acquire) != 2) {
      return false;
    }
    trading::MatchEvent* queued = DataAt(queue_cells_[0]);
    event = std::move(*queued);
    std::destroy_at(queued);
    single_slot_state_.store(0, std::memory_order_release);
    return true;
  }

  const std::size_t position =
      dequeue_position_.load(std::memory_order_relaxed);
  QueueCell& cell = CellAt(position);
  if (cell.sequence.load(std::memory_order_acquire) != position + 1) {
    return false;
  }

  trading::MatchEvent* queued = DataAt(cell);
  event = std::move(*queued);
  std::destroy_at(queued);
  cell.sequence.store(
      position + queue_capacity_, std::memory_order_release);
  dequeue_position_.store(position + 1, std::memory_order_release);
  return true;
}

std::optional<trading::MatchEvent> ReportDispatcher::WaitPop(
    std::stop_token stop_token) {
  trading::SpinWait wait;
  for (;;) {
    trading::MatchEvent event;
    if (TryPop(event)) {
      return event;
    }
    if (stop_token.stop_requested()) {
      return std::nullopt;
    }
    wait.Wait();
  }
}

std::size_t ReportDispatcher::capacity() const {
  return queue_capacity_;
}

std::size_t ReportDispatcher::size() const {
  if (queue_capacity_ == 1) {
    return single_slot_state_.load(std::memory_order_acquire) == 0
               ? 0
               : 1;
  }
  const std::size_t dequeued =
      dequeue_position_.load(std::memory_order_acquire);
  const std::size_t enqueued =
      enqueue_position_.load(std::memory_order_acquire);
  return enqueued >= dequeued ? enqueued - dequeued : 0;
}

bool ReportDispatcher::empty() const {
  return size() == 0;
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
