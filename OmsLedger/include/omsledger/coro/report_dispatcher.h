#pragma once

#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <optional>
#include <stop_token>
#include <unordered_map>
#include <vector>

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

// 按订单号路由回报；同一订单的事件必须由单线程串行调用。
class ReportDispatcher {
 public:
  explicit ReportDispatcher(
      ReportTransactionSink& transaction,
      std::size_t queue_capacity = kDefaultReportQueueCapacity);

  ReportDispatcher(const ReportDispatcher&) = delete;
  ReportDispatcher& operator=(const ReportDispatcher&) = delete;
  ReportDispatcher(ReportDispatcher&&) = delete;
  ReportDispatcher& operator=(ReportDispatcher&&) = delete;

  // 重复订单号返回 false，不覆盖已有状态机。
  bool RegisterOrder(OrderMachineContext context,
                     OrderState initial_state);

  const OrderStateMachine* FindOrder(
      trading::OrderId order_id) const noexcept;

  // 队列满时阻塞；按值接收以保证调用方栈上事件可安全失效。
  void Enqueue(trading::MatchEvent event);
  [[nodiscard]] bool TryPop(trading::MatchEvent& event);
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

  ReportTransactionSink& transaction_;
  std::unordered_map<trading::OrderId, OrderStateMachine> orders_;

  mutable std::mutex queue_mutex_;
  std::condition_variable_any not_empty_;
  std::condition_variable not_full_;
  std::vector<trading::MatchEvent> queue_;
  std::size_t queue_head_{0};
  std::size_t queue_size_{0};
};

}  // namespace oms
