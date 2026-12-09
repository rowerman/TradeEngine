#pragma once

#include <unordered_map>

#include "omsledger/state/order_state.h"
#include "omsledger/state/state_machine.h"
#include "trading_common/events.h"

namespace oms {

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
  explicit ReportDispatcher(ReportTransactionSink& transaction);

  ReportDispatcher(const ReportDispatcher&) = delete;
  ReportDispatcher& operator=(const ReportDispatcher&) = delete;
  ReportDispatcher(ReportDispatcher&&) = delete;
  ReportDispatcher& operator=(ReportDispatcher&&) = delete;

  // 重复订单号返回 false，不覆盖已有状态机。
  bool RegisterOrder(OrderMachineContext context,
                     OrderState initial_state);

  const OrderStateMachine* FindOrder(
      trading::OrderId order_id) const noexcept;

  ReportDispatchStatus Dispatch(const trading::MatchEvent& event);

 private:
  ReportDispatchStatus DispatchOrderEvent(
      const trading::MatchEvent& event);
  ReportDispatchStatus DispatchTrade(
      const trading::TradeEvent& event);

  ReportTransactionSink& transaction_;
  std::unordered_map<trading::OrderId, OrderStateMachine> orders_;
};

}  // namespace oms
