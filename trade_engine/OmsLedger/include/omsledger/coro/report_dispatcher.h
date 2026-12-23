#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stop_token>
#include <unordered_map>

#include "omsledger/state/order_state.h"
#include "omsledger/state/state_machine.h"
#include "trading_common/events.h"

namespace oms {

inline constexpr std::size_t kDefaultReportQueueCapacity = 8192;

// 单边回报推进后的订单状态提交请求。
struct OrderEventCommit {
  trading::MatchEvent event;
  OrderState next_state;
};

// 双边成交清算请求，费用条款来自接单时固化的订单记录。
struct TradeSettlementRequest {
  trading::TradeEvent trade;
  trading::OrderFeeTerms maker_fee_terms;
  trading::OrderFeeTerms taker_fee_terms;
  trading::Price buyer_orig_freeze_price{0};
};

// ReportDispatcher 调用的持久化与清结算事务端口。
class ReportTransactionSink {
 public:
  virtual ~ReportTransactionSink() = default;

  virtual bool CommitOrderEvent(const OrderEventCommit& commit) = 0;
  virtual bool SettleTrade(const TradeSettlementRequest& request) = 0;
};

enum class ReportDispatchStatus {
  kApplied,
  kDuplicate,
  kIgnored,
  kInvalidEvent,
  kUnknownOrder,
  kTransactionError,
};

// 按订单号路由回报；支持多线程入队，但只有一个消费线程。
class ReportDispatcher {
 public:
  explicit ReportDispatcher(
      ReportTransactionSink& transaction,
      std::size_t queue_capacity = kDefaultReportQueueCapacity);
  ~ReportDispatcher();

  ReportDispatcher(const ReportDispatcher&) = delete;
  ReportDispatcher& operator=(const ReportDispatcher&) = delete;
  ReportDispatcher(ReportDispatcher&&) = delete;
  ReportDispatcher& operator=(ReportDispatcher&&) = delete;

  // 重复订单号返回 false，不覆盖已有状态机。
  bool RegisterOrder(OrderMachineContext context,
                     OrderState initial_state);

  const OrderStateMachine* FindOrder(
      trading::OrderId order_id) const noexcept;

  // 队列满时无锁退避等待；按值接收以复制调用方事件。
  void Enqueue(trading::MatchEvent event);
  // 队列满时无锁退避等待，返回本次入队发生的背压重试次数。
  std::uint64_t EnqueueCountingBackpressure(trading::MatchEvent event);
  // 非阻塞读取队首事件。
  [[nodiscard]] bool TryPop(trading::MatchEvent& event);
  // 无数据时自旋退避，收到停止请求后返回空值。
  [[nodiscard]] std::optional<trading::MatchEvent> WaitPop(
      std::stop_token stop_token);

  [[nodiscard]] std::size_t capacity() const;
  [[nodiscard]] std::size_t size() const;
  [[nodiscard]] bool empty() const;

  ReportDispatchStatus Dispatch(const trading::MatchEvent& event);

 private:
  ReportDispatchStatus DispatchOrderEvent(
      const trading::MatchEvent& event);
  ReportDispatchStatus DispatchTrade(
      const trading::TradeEvent& event);

  struct alignas(64) QueueCell {
    std::atomic<std::size_t> sequence{0};
    alignas(trading::MatchEvent)
        std::array<std::byte, sizeof(trading::MatchEvent)> storage{};
  };

  [[nodiscard]] trading::MatchEvent* DataAt(QueueCell& cell) noexcept;
  [[nodiscard]] QueueCell& CellAt(std::size_t position) noexcept;
  [[nodiscard]] bool TryEnqueue(trading::MatchEvent&& event) noexcept;

  ReportTransactionSink& transaction_;
  std::unordered_map<trading::OrderId, OrderStateMachine> orders_;

  const std::size_t queue_capacity_;
  const std::size_t queue_index_mask_;
  const bool use_index_mask_;
  std::unique_ptr<QueueCell[]> queue_cells_;
  alignas(64) std::atomic<std::size_t> enqueue_position_{0};
  alignas(64) std::atomic<std::size_t> dequeue_position_{0};
  alignas(64) std::atomic<std::uint8_t> single_slot_state_{0};
};

}  // namespace oms
