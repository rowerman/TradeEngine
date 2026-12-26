#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <unordered_set>
#include <vector>

#include "algo/parent_order_manager.h"
#include "algo/types.h"

namespace algo {

enum class ReportOutcome : std::uint8_t {
  kApplied,             // State / buckets updated cleanly
  kDuplicateIgnored,    // Duplicate (child_id, trade_id) fill or harmless
                        // redundant terminal report
  kIgnoredUnknownChild, // Unknown child_id
  kInvalidTransition,   // Illegal report for current state
  kReconcileMismatch,   // leaves_qty mismatch or invalid exec_qty -> pause
                        // parent
};

struct ReportResult {
  ReportOutcome outcome{ReportOutcome::kApplied};
  ParentOrderId parent_id{0};
  ChildOrderId child_id{0};
  bool should_pause_parent{false};
  bool should_send_deferred_cancel{false};
  CancelChildRequest deferred_cancel_req{};
};

enum class CancelRequestStatus : std::uint8_t {
  kNotFound,
  kAlreadyTerminal,
  kDeferredPendingAck,    // kPendingNew: cancel deferred until kAck
  kAlreadyPendingCancel,  // kPendingCancel: idempotent
  kSendCancelNow,         // kLive: child transitioned to kPendingCancel
  kReconcileMismatch,     // kLive: bucket transition failed -> parent paused
};

// Internal per-child state. Kept public for read-only inspection; ToSnapshot()
// projects into the frozen Phase 0 ChildOrderSnapshot contract.
struct ChildOrderRecord {
  ParentOrderId parent_id{};
  ChildOrderId child_id{};
  OrderId exchange_order_id{};  // 0 until kAck backfills it.
  SymbolId symbol_id{};
  Side side{Side::kBuy};
  OrderType order_type{OrderType::kLimit};
  Price price{};
  Qty orig_qty{0};
  Qty filled_qty{0};
  Qty leaves_qty{0};
  ChildState state{ChildState::kPendingNew};
  bool cancel_pending_ack{false};
  TimestampMs last_update_ts_ms{0};
  std::unordered_set<TradeId> seen_trade_ids;

  bool IsTerminal() const noexcept {
    return state == ChildState::kFilled || state == ChildState::kCancelled ||
           state == ChildState::kRejected;
  }

  ChildOrderSnapshot ToSnapshot() const;
};

// Tracks child order lifecycle against a ParentOrderManager. Every accounting
// effect is applied to the parent manager passed to the method, keeping the
// parent's five-bucket invariant as the single source of truth.
class ChildOrderTracker {
 public:
  // Reserves req.qty in the parent's pending_new_leaves and records the child.
  // Rejects duplicate child_id, req.qty <= 0, or parent reservation failure.
  bool RegisterNewChild(ParentOrderManager& parents,
                        const ChildOrderRequest& req);

  // Rolls back a child whose SendNewOrder call returned false. That contract
  // strictly guarantees the order was never sent and no exchange report will
  // ever arrive, so the unsent record is removed completely and its leaves
  // return to the parent's remaining_qty.
  bool RollbackNewChild(ParentOrderManager& parents, ChildOrderId child_id);

  // Requests cancellation of a child. In kLive the child moves to
  // kPendingCancel and *out_req (if non-null) is populated for immediate
  // sending. In kPendingNew cancellation is deferred until kAck supplies the
  // exchange_order_id.
  CancelRequestStatus RequestCancel(ParentOrderManager& parents,
                                    ChildOrderId child_id, TimestampMs now_ms,
                                    CancelChildRequest* out_req = nullptr);

  // Rolls back a child whose SendCancelOrder call returned false. That contract
  // strictly guarantees the cancel was never sent and no exchange report will
  // arrive, so the child returns from kPendingCancel to kLive and its leaves
  // move from pending_cancel_leaves back to live_leaves (never remaining_qty).
  bool RollbackPendingCancel(ParentOrderManager& parents,
                             ChildOrderId child_id);

  // Processes one exchange execution report with (child_id, trade_id) fill
  // idempotency and leaves_qty cross-checks. A kFill report must carry a
  // non-zero trade_id; trade_id == 0 is treated as a reconcile mismatch. Any
  // accounting inconsistency pauses the parent and sets should_pause_parent
  // without mutating buckets.
  ReportResult OnReport(ParentOrderManager& parents,
                        const ExecutionReport& report);

  const ChildOrderRecord* Find(ChildOrderId child_id) const noexcept;
  std::optional<ChildOrderSnapshot> GetSnapshot(ChildOrderId child_id) const;
  std::vector<ChildOrderSnapshot> ExportSnapshots(
      ParentOrderId parent_id) const;

  // Reconstructs child records and the parent's five buckets from snapshots
  // exported by another tracker. Requires the parent to be open and to have no
  // children yet. Atomic: rejects malformed, duplicate, or inconsistently
  // accounting snapshots without mutating state.
  bool ImportSnapshots(ParentOrderManager& parents, ParentOrderId parent_id,
                       const std::vector<ChildOrderSnapshot>& snapshots);
  std::vector<ChildOrderId> ActiveChildren(ParentOrderId parent_id) const;
  std::size_t Size() const noexcept;

 private:
  ChildOrderRecord* FindMutable(ChildOrderId child_id) noexcept;

  std::map<ChildOrderId, ChildOrderRecord> children_;
};

}  // namespace algo
