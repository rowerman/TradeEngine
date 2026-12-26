#pragma once

#include "algo/types.h"

namespace algo {

// Outbound execution gateway abstraction. Implemented by tests (mock), a
// gateway::protocol thin adapter, or any other transport.
class IOrderSender {
 public:
  virtual ~IOrderSender() = default;

  // Attempts to submit a new child order.
  // Returns true  -> order accepted for transmission (side effects may occur).
  // Returns false -> strictly guarantees the order was NOT sent and NO side
  //                  effects occurred; the caller may immediately return
  //                  leaves_qty to remaining_qty.
  virtual bool SendNewOrder(const ChildOrderRequest& req) = 0;

  // Attempts to cancel a child order. Supports client child_id and/or
  // exchange_order_id. Deferred cancel while pending-new (before the exchange
  // order_id is known) is handled by ChildOrderTracker, not the sender.
  // Returns true  -> cancel accepted for transmission (side effects may occur).
  // Returns false -> strictly guarantees the cancel was NOT sent and NO side
  //                  effects occurred; the caller may roll back the child from
  //                  kPendingCancel to kLive and retry.
  virtual bool SendCancelOrder(const CancelChildRequest& req) = 0;

  // Connection state used by RiskGuard to freeze new orders when disconnected.
  virtual bool IsConnected() const noexcept = 0;
};

// Read-only market data snapshot provider.
class IMarketDataView {
 public:
  virtual ~IMarketDataView() = default;

  // Fills `out` with the current snapshot for symbol_id. Returns false if no
  // valid snapshot is available (out.valid may be false as well).
  virtual bool GetSnapshot(SymbolId symbol_id,
                           MarketSnapshot& out) const noexcept = 0;

  // Lets the view deduct self-trades when computing cum_other_volume, so POV
  // participation targets cannot feed back on the engine's own fills.
  // Callers MUST invoke this exactly once per unique fill (after
  // (child_id, trade_id) deduplication) to avoid double-deducting
  // cum_other_volume.
  virtual void RecordOwnFill(SymbolId symbol_id, Qty fill_qty) noexcept = 0;
};

// Injected clock for deterministic scheduling and timestamps.
class IClock {
 public:
  virtual ~IClock() = default;

  // Monotonic time in milliseconds (for timers / elapsed durations),
  // independent of wall-clock trading calendar. Not wall-clock time; see
  // TimestampMs documentation.
  virtual TimestampMs NowMs() const noexcept = 0;
};

}  // namespace algo
