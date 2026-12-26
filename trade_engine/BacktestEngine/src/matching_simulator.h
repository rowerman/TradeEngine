#pragma once

#include <cstddef>
#include <map>
#include <set>

#include "backtest/events.h"
#include "event_queue.h"
#include "latency_model.h"

namespace backtest {

// Exchange-side view of a single order tracked by MatchingSimulator.
struct SimOrder {
  trading::OrderId client_order_id{0};
  trading::SymbolId symbol{0};
  trading::Side side{trading::Side::kBuy};
  trading::OrderType order_type{trading::OrderType::kLimit};
  trading::Price price{0};
  trading::Qty qty{0};
  trading::Qty cum_qty{0};
  trading::Qty leaves_qty{0};
  OrderStatus status{OrderStatus::kPendingNew};
  RejectReason reject_reason{RejectReason::kNone};
  TimestampNs submit_ts_ns{0};
  TimestampNs arrival_ts_ns{0};
};

// Minimal exchange-side matching simulator for latency and cancel-race
// testing. Owns no queue: `queue` must outlive the simulator.
class MatchingSimulator {
 public:
  explicit MatchingSimulator(EventQueue& queue,
                             LatencyModel latency = LatencyModel{});

  // Overwrites caller-supplied client_order_id and submit_ts_ns, then schedules
  // kOrderArrive after order latency. Returns the assigned order ID.
  trading::OrderId SubmitOrder(OrderRequest req, TimestampNs submit_ts_ns);

  // Schedules kCancelArrive after order latency; symbol is resolved from known
  // orders when available, otherwise 0. Always returns true (wire-dispatch
  // semantics: the cancel is accepted for delivery even for unknown orders;
  // rejection is reported when the cancel arrives).
  bool SubmitCancel(trading::OrderId client_order_id,
                    TimestampNs submit_ts_ns);

  void ProcessOrderArrival(const OrderRequest& req,
                           TimestampNs arrival_ts_ns);
  void ProcessCancelArrival(const CancelRequest& req,
                            TimestampNs arrival_ts_ns);

  // Minimal fill helper for F1.3 testing; matches only already-arrived live
  // orders against the tick in FIFO OrderId order (ascending client_order_id)
  // and reports fills/updates at report latency.
  std::size_t OnTradeTick(const TradeTickEvent& tick);
  bool TryFillOrderForTesting(trading::OrderId client_order_id,
                              const TradeTickEvent& tick);

  const SimOrder* FindOrder(trading::OrderId client_order_id) const noexcept;

  trading::OrderId NextOrderId() const noexcept { return next_order_id_; }
  trading::TradeId NextTradeId() const noexcept { return next_trade_id_; }
  const LatencyModel& Latency() const noexcept { return latency_; }

 private:
  bool TryFillOrder(SimOrder& order, const TradeTickEvent& tick,
                    trading::Qty* remaining_tick_qty);
  void EnqueueOrderUpdate(const SimOrder& order, OrderStatus status,
                          trading::Qty leaves_qty, trading::Qty cum_qty,
                          RejectReason reject_reason,
                          TimestampNs exchange_ts_ns);

  EventQueue& queue_;
  LatencyModel latency_;
  std::map<trading::OrderId, SimOrder> orders_;
  std::map<trading::OrderId, trading::SymbolId> submitted_symbols_;
  std::set<trading::OrderId> pending_cancels_;
  trading::OrderId next_order_id_{1};
  trading::TradeId next_trade_id_{1};
};

}  // namespace backtest
