#include "matching_simulator.h"

#include <algorithm>
#include <utility>

namespace backtest {
namespace {

bool IsLiveStatus(OrderStatus status) noexcept {
  return status == OrderStatus::kNew ||
         status == OrderStatus::kPartiallyFilled;
}

bool IsTerminalStatus(OrderStatus status) noexcept {
  return status == OrderStatus::kFilled || status == OrderStatus::kCancelled ||
         status == OrderStatus::kRejected;
}

}  // namespace

MatchingSimulator::MatchingSimulator(EventQueue& queue, LatencyModel latency)
    : queue_(queue), latency_(latency) {}

trading::OrderId MatchingSimulator::SubmitOrder(OrderRequest req,
                                                TimestampNs submit_ts_ns) {
  const trading::OrderId assigned_id = next_order_id_++;
  req.client_order_id = assigned_id;
  req.submit_ts_ns = submit_ts_ns;
  submitted_symbols_[assigned_id] = req.symbol;
  queue_.Push(latency_.OrderArrivalTs(submit_ts_ns),
              EventPriority::kOrderArrive, std::move(req));
  return assigned_id;
}

bool MatchingSimulator::SubmitCancel(trading::OrderId client_order_id,
                                     TimestampNs submit_ts_ns) {
  CancelRequest req;
  req.client_order_id = client_order_id;
  req.submit_ts_ns = submit_ts_ns;
  if (const auto sym_it = submitted_symbols_.find(client_order_id);
      sym_it != submitted_symbols_.end()) {
    req.symbol = sym_it->second;
  } else if (const auto ord_it = orders_.find(client_order_id);
             ord_it != orders_.end()) {
    req.symbol = ord_it->second.symbol;
  }
  queue_.Push(latency_.CancelArrivalTs(submit_ts_ns),
              EventPriority::kCancelArrive, std::move(req));
  return true;
}

void MatchingSimulator::ProcessOrderArrival(const OrderRequest& req,
                                            TimestampNs arrival_ts_ns) {
  submitted_symbols_.erase(req.client_order_id);
  SimOrder order;
  order.client_order_id = req.client_order_id;
  order.symbol = req.symbol;
  order.side = req.side;
  order.order_type = req.order_type;
  order.price = req.price;
  order.qty = req.qty;
  order.submit_ts_ns = req.submit_ts_ns;
  order.arrival_ts_ns = arrival_ts_ns;

  const bool valid_order_type =
      req.order_type == trading::OrderType::kLimit ||
      req.order_type == trading::OrderType::kMarket;
  const bool invalid = req.qty <= 0 || !valid_order_type ||
                       (req.order_type == trading::OrderType::kLimit &&
                        req.price <= 0);
  const bool cancelled_while_pending =
      pending_cancels_.erase(req.client_order_id) > 0;
  if (invalid) {
    order.cum_qty = 0;
    order.leaves_qty = 0;
    order.status = OrderStatus::kRejected;
    order.reject_reason = RejectReason::kInvalidOrder;
    orders_.try_emplace(order.client_order_id, order);
    EnqueueOrderUpdate(order, OrderStatus::kRejected, 0, 0,
                       RejectReason::kInvalidOrder, arrival_ts_ns);
    return;
  }

  order.cum_qty = 0;
  if (cancelled_while_pending) {
    order.leaves_qty = 0;
    order.status = OrderStatus::kCancelled;
    order.reject_reason = RejectReason::kNone;
    orders_.try_emplace(order.client_order_id, order);
    EnqueueOrderUpdate(order, OrderStatus::kCancelled, 0, 0,
                       RejectReason::kNone, arrival_ts_ns);
    return;
  }
  order.leaves_qty = req.qty;
  order.status = OrderStatus::kNew;
  order.reject_reason = RejectReason::kNone;
  orders_.try_emplace(order.client_order_id, order);
  EnqueueOrderUpdate(order, OrderStatus::kNew, order.leaves_qty, 0,
                     RejectReason::kNone, arrival_ts_ns);
}

void MatchingSimulator::ProcessCancelArrival(const CancelRequest& req,
                                             TimestampNs arrival_ts_ns) {
  const auto it = orders_.find(req.client_order_id);
  if (it == orders_.end()) {
    // Cancel overtook its own order in flight; defer until the order arrives.
    if (submitted_symbols_.find(req.client_order_id) !=
        submitted_symbols_.end()) {
      pending_cancels_.insert(req.client_order_id);
      return;
    }
    SimOrder missing;
    missing.client_order_id = req.client_order_id;
    missing.symbol = req.symbol;
    EnqueueOrderUpdate(missing, OrderStatus::kRejected, 0, 0,
                       RejectReason::kOrderNotFound, arrival_ts_ns);
    return;
  }

  SimOrder& order = it->second;
  if (IsTerminalStatus(order.status)) {
    // Cancel arrived after the order already reached a terminal state (for
    // example a fill beat the cancel in flight). Preserve the terminal status.
    EnqueueOrderUpdate(order, OrderStatus::kRejected, 0, order.cum_qty,
                       RejectReason::kOrderNotFound, arrival_ts_ns);
    return;
  }

  if (IsLiveStatus(order.status)) {
    order.status = OrderStatus::kCancelled;
    order.leaves_qty = 0;
    EnqueueOrderUpdate(order, OrderStatus::kCancelled, 0, order.cum_qty,
                       RejectReason::kNone, arrival_ts_ns);
  }
}

std::size_t MatchingSimulator::OnTradeTick(const TradeTickEvent& tick) {
  if (tick.qty <= 0 || tick.price <= 0) {
    return 0;
  }
  std::size_t fill_count = 0;
  trading::Qty remaining_tick_qty = tick.qty;
  for (auto& entry : orders_) {
    if (remaining_tick_qty <= 0) {
      break;
    }
    if (TryFillOrder(entry.second, tick, &remaining_tick_qty)) {
      ++fill_count;
    }
  }
  return fill_count;
}

bool MatchingSimulator::TryFillOrderForTesting(
    trading::OrderId client_order_id, const TradeTickEvent& tick) {
  if (tick.qty <= 0 || tick.price <= 0) {
    return false;
  }
  const auto it = orders_.find(client_order_id);
  if (it == orders_.end()) {
    return false;
  }
  trading::Qty remaining_tick_qty = tick.qty;
  return TryFillOrder(it->second, tick, &remaining_tick_qty);
}

bool MatchingSimulator::TryFillOrder(SimOrder& order,
                                     const TradeTickEvent& tick,
                                     trading::Qty* remaining_tick_qty) {
  if (!IsLiveStatus(order.status) || remaining_tick_qty == nullptr ||
      *remaining_tick_qty <= 0) {
    return false;
  }
  if (order.symbol != tick.symbol || order.arrival_ts_ns > tick.ts_ns) {
    return false;
  }
  if (order.order_type == trading::OrderType::kLimit) {
    const bool price_crossed =
        order.side == trading::Side::kBuy ? tick.price <= order.price
                                          : tick.price >= order.price;
    if (!price_crossed) {
      return false;
    }
  }

  const trading::Qty fill_qty = std::min(order.leaves_qty, *remaining_tick_qty);
  if (fill_qty <= 0) {
    return false;
  }
  *remaining_tick_qty -= fill_qty;
  order.cum_qty += fill_qty;
  order.leaves_qty -= fill_qty;
  const OrderStatus new_status = order.leaves_qty == 0
                                     ? OrderStatus::kFilled
                                     : OrderStatus::kPartiallyFilled;
  order.status = new_status;

  const TimestampNs delivery_ts = latency_.ReportDeliveryTs(tick.ts_ns);
  FillEvent fill;
  fill.client_order_id = order.client_order_id;
  fill.trade_id = next_trade_id_++;
  fill.symbol = order.symbol;
  fill.side = order.side;
  fill.fill_price = tick.price;
  fill.fill_qty = fill_qty;
  fill.fee = 0;
  fill.stamp_tax = 0;
  fill.ts_ns = delivery_ts;
  queue_.Push(delivery_ts, EventPriority::kReportDeliver, fill);
  EnqueueOrderUpdate(order, new_status, order.leaves_qty, order.cum_qty,
                     RejectReason::kNone, tick.ts_ns);
  return true;
}

const SimOrder* MatchingSimulator::FindOrder(
    trading::OrderId client_order_id) const noexcept {
  const auto it = orders_.find(client_order_id);
  return it == orders_.end() ? nullptr : &it->second;
}

void MatchingSimulator::EnqueueOrderUpdate(const SimOrder& order,
                                           OrderStatus status,
                                           trading::Qty leaves_qty,
                                           trading::Qty cum_qty,
                                           RejectReason reject_reason,
                                           TimestampNs exchange_ts_ns) {
  const TimestampNs delivery_ts =
      latency_.ReportDeliveryTs(exchange_ts_ns);
  OrderUpdateEvent update;
  update.client_order_id = order.client_order_id;
  update.symbol = order.symbol;
  update.status = status;
  update.leaves_qty = leaves_qty;
  update.cum_qty = cum_qty;
  update.reject_reason = reject_reason;
  update.ts_ns = delivery_ts;
  queue_.Push(delivery_ts, EventPriority::kReportDeliver, update);
}

}  // namespace backtest
