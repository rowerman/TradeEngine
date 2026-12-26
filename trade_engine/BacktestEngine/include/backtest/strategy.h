#pragma once

#include "backtest/events.h"
#include "trading_common/types.h"

namespace backtest {

// Strategy-facing context provided by the backtest engine during a run.
class IStrategyContext {
 public:
  virtual ~IStrategyContext() = default;

  // Submits an order and returns the engine-assigned client_order_id, or 0 on
  // immediate reject.
  //
  // The engine MUST ignore and overwrite both req.submit_ts_ns (with NowNs())
  // and req.client_order_id (with the engine-assigned order ID); callers must
  // not rely on either field being preserved, which prevents stale/zero
  // submit_ts_ns lookahead bias.
  //
  // Lookahead-bias rule: orders submitted inside OnBook/OnTrade/OnBar are
  // zero-latency and must only be scheduled by the engine with a strictly
  // greater Event::seq than the triggering event. At equal ts_ns the priority
  // levels order kOrderArrive before kMarketTick, so the scheduler must not
  // place a zero-latency order at a timestamp that precedes unprocessed
  // market events of the same instant. For Bar matching, strict
  // bar.ts_ns > order.submit_ts_ns is additionally required.
  virtual trading::OrderId SubmitOrder(const OrderRequest& req) = 0;

  // Requests cancellation of a live order. Returns false when the order is
  // unknown or no longer cancellable. Returning true means the cancel was
  // accepted for dispatch; under network latency it may still race with an
  // in-flight fill that already matched before the cancel arrived.
  virtual bool CancelOrder(trading::OrderId client_order_id) = 0;

  // Event-time clock in nanoseconds; equals the timestamp of the event
  // currently being dispatched.
  virtual TimestampNs NowNs() const noexcept = 0;
};

// Strategy callback contract. Default no-op bodies allow Bar-only or L2-only
// strategies to override only the callbacks they need.
//
// Causal ordering guarantees: callbacks receive events in total order
// (ts_ns, priority, seq). Zero-latency orders/cancels issued from OnBook,
// OnTrade or OnBar must receive a strictly greater seq than the event being
// processed, and Bar matching requires bar.ts_ns > order.submit_ts_ns; this
// prevents an order from consuming a tick or bar at the same instant that
// had already been observed by the strategy.
class IStrategy {
 public:
  virtual ~IStrategy() = default;

  virtual void OnStart(IStrategyContext& /*ctx*/) {}
  virtual void OnPreOpen(const PreOpenRollEvent& /*roll*/,
                         IStrategyContext& /*ctx*/) {}
  virtual void OnBook(const BookSnapshotEvent& /*book*/,
                      IStrategyContext& /*ctx*/) {}
  virtual void OnTrade(const TradeTickEvent& /*trade*/,
                       IStrategyContext& /*ctx*/) {}
  virtual void OnBar(const BarEvent& /*bar*/, IStrategyContext& /*ctx*/) {}
  virtual void OnOrderUpdate(const OrderUpdateEvent& /*update*/,
                             IStrategyContext& /*ctx*/) {}
  virtual void OnFill(const FillEvent& /*fill*/, IStrategyContext& /*ctx*/) {}
  virtual void OnEndOfDay(const PostCloseEodEvent& /*eod*/,
                          IStrategyContext& /*ctx*/) {}
  virtual void OnStop(IStrategyContext& /*ctx*/) {}
};

}  // namespace backtest
