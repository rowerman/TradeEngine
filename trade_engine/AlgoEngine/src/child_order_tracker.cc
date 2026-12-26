#include "algo/child_order_tracker.h"

#include <cstdint>
#include <utility>

namespace algo {
namespace {

ReportResult Mismatch(ParentOrderManager& parents,
                      const ChildOrderRecord& child,
                      ReportResult result) {
  parents.Pause(child.parent_id);
  result.outcome = ReportOutcome::kReconcileMismatch;
  result.should_pause_parent = true;
  return result;
}

bool SyncExchangeOrderId(ChildOrderRecord& child,
                         OrderId reported_id) noexcept {
  if (reported_id == 0) {
    return true;
  }
  if (child.exchange_order_id == 0) {
    child.exchange_order_id = reported_id;
    return true;
  }
  return child.exchange_order_id == reported_id;
}

bool ValidateSnapshot(const ChildOrderSnapshot& snapshot,
                      ParentOrderId parent_id,
                      const ParentOrder& parent) noexcept {
  if (snapshot.parent_id != parent_id || snapshot.child_id == 0) {
    return false;
  }
  if (snapshot.symbol_id != parent.symbol_id ||
      snapshot.side != parent.side) {
    return false;
  }
  if (snapshot.orig_qty <= 0 || snapshot.filled_qty < 0 ||
      snapshot.leaves_qty < 0) {
    return false;
  }
  if (snapshot.filled_qty > snapshot.orig_qty ||
      snapshot.leaves_qty > snapshot.orig_qty) {
    return false;
  }
  if (snapshot.cancel_pending_ack &&
      snapshot.state != ChildState::kPendingNew) {
    return false;
  }
  const std::uint64_t orig =
      static_cast<std::uint64_t>(snapshot.orig_qty);
  const std::uint64_t filled =
      static_cast<std::uint64_t>(snapshot.filled_qty);
  const std::uint64_t leaves =
      static_cast<std::uint64_t>(snapshot.leaves_qty);
  switch (snapshot.state) {
    case ChildState::kPendingNew:
    case ChildState::kLive:
    case ChildState::kPendingCancel:
      return snapshot.leaves_qty > 0 && filled + leaves == orig;
    case ChildState::kFilled:
      return snapshot.leaves_qty == 0 && filled == orig;
    case ChildState::kCancelled:
      return snapshot.leaves_qty == 0;
    case ChildState::kRejected:
      return snapshot.leaves_qty == 0 && snapshot.filled_qty == 0;
  }
  return false;
}

ChildOrderRecord RecordFromSnapshot(const ChildOrderSnapshot& snapshot) {
  ChildOrderRecord record;
  record.parent_id = snapshot.parent_id;
  record.child_id = snapshot.child_id;
  record.exchange_order_id = snapshot.exchange_order_id;
  record.symbol_id = snapshot.symbol_id;
  record.side = snapshot.side;
  record.order_type = snapshot.order_type;
  record.price = snapshot.price;
  record.orig_qty = snapshot.orig_qty;
  record.filled_qty = snapshot.filled_qty;
  record.leaves_qty = snapshot.leaves_qty;
  record.state = snapshot.state;
  record.cancel_pending_ack = snapshot.cancel_pending_ack;
  record.last_update_ts_ms = snapshot.last_update_ts_ms;
  return record;
}

}  // namespace

ChildOrderSnapshot ChildOrderRecord::ToSnapshot() const {
  ChildOrderSnapshot snapshot;
  snapshot.parent_id = parent_id;
  snapshot.child_id = child_id;
  snapshot.exchange_order_id = exchange_order_id;
  snapshot.symbol_id = symbol_id;
  snapshot.side = side;
  snapshot.order_type = order_type;
  snapshot.price = price;
  snapshot.orig_qty = orig_qty;
  snapshot.filled_qty = filled_qty;
  snapshot.leaves_qty = leaves_qty;
  snapshot.state = state;
  snapshot.cancel_pending_ack = cancel_pending_ack;
  snapshot.last_update_ts_ms = last_update_ts_ms;
  return snapshot;
}

bool ChildOrderTracker::RegisterNewChild(ParentOrderManager& parents,
                                         const ChildOrderRequest& req) {
  if (req.qty <= 0) {
    return false;
  }
  if (children_.contains(req.child_id)) {
    return false;
  }
  if (!parents.ReserveNewChild(req.parent_id, req.qty)) {
    return false;
  }
  ChildOrderRecord record;
  record.parent_id = req.parent_id;
  record.child_id = req.child_id;
  record.exchange_order_id = 0;
  record.symbol_id = req.symbol_id;
  record.side = req.side;
  record.order_type = req.order_type;
  record.price = req.price;
  record.orig_qty = req.qty;
  record.filled_qty = 0;
  record.leaves_qty = req.qty;
  record.state = ChildState::kPendingNew;
  record.cancel_pending_ack = false;
  record.last_update_ts_ms = req.submit_ts_ms;
  children_.emplace(req.child_id, std::move(record));
  return true;
}

bool ChildOrderTracker::RollbackNewChild(ParentOrderManager& parents,
                                         ChildOrderId child_id) {
  ChildOrderRecord* child = FindMutable(child_id);
  if (child == nullptr) {
    return false;
  }
  if (child->state != ChildState::kPendingNew || child->filled_qty != 0 ||
      child->leaves_qty != child->orig_qty) {
    return false;
  }
  if (!parents.RollbackNewChild(child->parent_id, child->leaves_qty)) {
    return false;
  }
  children_.erase(child_id);
  return true;
}

CancelRequestStatus ChildOrderTracker::RequestCancel(
    ParentOrderManager& parents, ChildOrderId child_id, TimestampMs now_ms,
    CancelChildRequest* out_req) {
  ChildOrderRecord* child = FindMutable(child_id);
  if (child == nullptr) {
    return CancelRequestStatus::kNotFound;
  }
  if (child->IsTerminal()) {
    return CancelRequestStatus::kAlreadyTerminal;
  }
  switch (child->state) {
    case ChildState::kPendingNew:
      child->cancel_pending_ack = true;
      child->last_update_ts_ms = now_ms;
      return CancelRequestStatus::kDeferredPendingAck;
    case ChildState::kLive:
      if (!parents.OnChildPendingCancel(child->parent_id, child->leaves_qty)) {
        parents.Pause(child->parent_id);
        return CancelRequestStatus::kReconcileMismatch;
      }
      child->state = ChildState::kPendingCancel;
      child->last_update_ts_ms = now_ms;
      if (out_req != nullptr) {
        CancelChildRequest req;
        req.parent_id = child->parent_id;
        req.child_id = child->child_id;
        req.exchange_order_id = child->exchange_order_id;
        req.symbol_id = child->symbol_id;
        req.request_ts_ms = now_ms;
        *out_req = req;
      }
      return CancelRequestStatus::kSendCancelNow;
    case ChildState::kPendingCancel:
      return CancelRequestStatus::kAlreadyPendingCancel;
    case ChildState::kFilled:
    case ChildState::kCancelled:
    case ChildState::kRejected:
      return CancelRequestStatus::kAlreadyTerminal;
  }
  return CancelRequestStatus::kNotFound;
}

bool ChildOrderTracker::RollbackPendingCancel(ParentOrderManager& parents,
                                               ChildOrderId child_id) {
  ChildOrderRecord* child = FindMutable(child_id);
  if (child == nullptr || child->state != ChildState::kPendingCancel ||
      child->leaves_qty <= 0) {
    return false;
  }
  if (!parents.OnChildCancelReject(child->parent_id, child->leaves_qty)) {
    return false;
  }
  child->state = ChildState::kLive;
  child->cancel_pending_ack = false;
  return true;
}

ReportResult ChildOrderTracker::OnReport(ParentOrderManager& parents,
                                         const ExecutionReport& report) {
  ReportResult result;
  result.child_id = report.child_id;
  ChildOrderRecord* child = FindMutable(report.child_id);
  if (child == nullptr) {
    result.outcome = ReportOutcome::kIgnoredUnknownChild;
    return result;
  }
  result.parent_id = child->parent_id;

  switch (report.kind) {
    case ReportKind::kAck: {
      if (child->state == ChildState::kPendingNew) {
        if (child->leaves_qty <= 0) {
          return Mismatch(parents, *child, result);
        }
        if (!SyncExchangeOrderId(*child, report.exchange_order_id)) {
          return Mismatch(parents, *child, result);
        }
        if (!parents.OnChildAck(child->parent_id, child->leaves_qty)) {
          return Mismatch(parents, *child, result);
        }
        child->last_update_ts_ms = report.report_ts_ms;
        if (child->cancel_pending_ack) {
          if (!parents.OnChildPendingCancel(child->parent_id,
                                            child->leaves_qty)) {
            child->state = ChildState::kLive;
            child->cancel_pending_ack = false;
            return Mismatch(parents, *child, result);
          }
          child->cancel_pending_ack = false;
          child->state = ChildState::kPendingCancel;
          result.outcome = ReportOutcome::kApplied;
          result.should_send_deferred_cancel = true;
          result.deferred_cancel_req.parent_id = child->parent_id;
          result.deferred_cancel_req.child_id = child->child_id;
          result.deferred_cancel_req.exchange_order_id =
              child->exchange_order_id;
          result.deferred_cancel_req.symbol_id = child->symbol_id;
          result.deferred_cancel_req.request_ts_ms = report.report_ts_ms;
          return result;
        }
        child->state = ChildState::kLive;
        result.outcome = ReportOutcome::kApplied;
        return result;
      }
      if (child->state == ChildState::kLive ||
          child->state == ChildState::kPendingCancel) {
        const bool had_exchange_id = child->exchange_order_id != 0;
        if (!SyncExchangeOrderId(*child, report.exchange_order_id)) {
          return Mismatch(parents, *child, result);
        }
        if (!had_exchange_id && child->exchange_order_id != 0) {
          child->last_update_ts_ms = report.report_ts_ms;
        }
        result.outcome = ReportOutcome::kDuplicateIgnored;
        return result;
      }
      // Terminal child (e.g. fill-before-ack): harmless late duplicate.
      if (!SyncExchangeOrderId(*child, report.exchange_order_id)) {
        return Mismatch(parents, *child, result);
      }
      result.outcome = ReportOutcome::kDuplicateIgnored;
      return result;
    }
    case ReportKind::kFill: {
      if (report.trade_id == 0) {
        return Mismatch(parents, *child, result);
      }
      if (child->seen_trade_ids.contains(report.trade_id)) {
        result.outcome = ReportOutcome::kDuplicateIgnored;
        return result;
      }
      if (child->IsTerminal()) {
        return Mismatch(parents, *child, result);
      }
      if (report.exec_qty <= 0 || report.exec_qty > child->leaves_qty) {
        return Mismatch(parents, *child, result);
      }
      if (report.leaves_qty != child->leaves_qty - report.exec_qty) {
        return Mismatch(parents, *child, result);
      }
      if (!SyncExchangeOrderId(*child, report.exchange_order_id)) {
        return Mismatch(parents, *child, result);
      }
      const ChildState old_state = child->state;
      if (!parents.OnChildFill(child->parent_id, report.exec_qty, old_state)) {
        return Mismatch(parents, *child, result);
      }
      child->seen_trade_ids.insert(report.trade_id);
      child->filled_qty += report.exec_qty;
      child->leaves_qty -= report.exec_qty;
      child->last_update_ts_ms = report.report_ts_ms;
      if (child->leaves_qty == 0) {
        child->state = ChildState::kFilled;
        child->cancel_pending_ack = false;
      }
      result.outcome = ReportOutcome::kApplied;
      return result;
    }
    case ReportKind::kCanceled: {
      if (child->state == ChildState::kFilled ||
          child->state == ChildState::kCancelled) {
        result.outcome = ReportOutcome::kDuplicateIgnored;
        return result;
      }
      if (child->state == ChildState::kRejected) {
        result.outcome = ReportOutcome::kInvalidTransition;
        return result;
      }
      if (child->leaves_qty <= 0) {
        return Mismatch(parents, *child, result);
      }
      if (!parents.OnChildCanceled(child->parent_id, child->leaves_qty,
                                   child->state)) {
        return Mismatch(parents, *child, result);
      }
      child->leaves_qty = 0;
      child->state = ChildState::kCancelled;
      child->cancel_pending_ack = false;
      child->last_update_ts_ms = report.report_ts_ms;
      result.outcome = ReportOutcome::kApplied;
      return result;
    }
    case ReportKind::kNewReject: {
      if (child->state == ChildState::kRejected) {
        result.outcome = ReportOutcome::kDuplicateIgnored;
        return result;
      }
      if (child->state != ChildState::kPendingNew) {
        result.outcome = ReportOutcome::kInvalidTransition;
        return result;
      }
      if (child->filled_qty != 0 || child->leaves_qty <= 0) {
        return Mismatch(parents, *child, result);
      }
      if (!parents.OnChildNewReject(child->parent_id, child->leaves_qty)) {
        return Mismatch(parents, *child, result);
      }
      child->leaves_qty = 0;
      child->state = ChildState::kRejected;
      child->cancel_pending_ack = false;
      child->last_update_ts_ms = report.report_ts_ms;
      result.outcome = ReportOutcome::kApplied;
      return result;
    }
    case ReportKind::kCancelReject: {
      if (child->state == ChildState::kFilled) {
        // Fill-before-cancel race: keep kFilled and touch no buckets.
        result.outcome = ReportOutcome::kDuplicateIgnored;
        return result;
      }
      if (child->state == ChildState::kPendingCancel) {
        if (child->leaves_qty <= 0) {
          return Mismatch(parents, *child, result);
        }
        if (!parents.OnChildCancelReject(child->parent_id,
                                         child->leaves_qty)) {
          return Mismatch(parents, *child, result);
        }
        child->state = ChildState::kLive;
        child->cancel_pending_ack = false;
        child->last_update_ts_ms = report.report_ts_ms;
        result.outcome = ReportOutcome::kApplied;
        return result;
      }
      if (child->state == ChildState::kLive) {
        result.outcome = ReportOutcome::kDuplicateIgnored;
        return result;
      }
      result.outcome = ReportOutcome::kInvalidTransition;
      return result;
    }
  }
  result.outcome = ReportOutcome::kInvalidTransition;
  return result;
}

const ChildOrderRecord* ChildOrderTracker::Find(
    ChildOrderId child_id) const noexcept {
  const auto it = children_.find(child_id);
  return it == children_.end() ? nullptr : &it->second;
}

ChildOrderRecord* ChildOrderTracker::FindMutable(
    ChildOrderId child_id) noexcept {
  auto it = children_.find(child_id);
  return it == children_.end() ? nullptr : &it->second;
}

std::optional<ChildOrderSnapshot> ChildOrderTracker::GetSnapshot(
    ChildOrderId child_id) const {
  const ChildOrderRecord* record = Find(child_id);
  if (record == nullptr) {
    return std::nullopt;
  }
  return record->ToSnapshot();
}

std::vector<ChildOrderSnapshot> ChildOrderTracker::ExportSnapshots(
    ParentOrderId parent_id) const {
  std::vector<ChildOrderSnapshot> snapshots;
  for (const auto& entry : children_) {
    if (entry.second.parent_id == parent_id) {
      snapshots.push_back(entry.second.ToSnapshot());
    }
  }
  return snapshots;
}

bool ChildOrderTracker::ImportSnapshots(
    ParentOrderManager& parents, ParentOrderId parent_id,
    const std::vector<ChildOrderSnapshot>& snapshots) {
  const ParentOrder* parent = parents.Find(parent_id);
  if (parent == nullptr) {
    return false;
  }
  for (const auto& entry : children_) {
    if (entry.second.parent_id == parent_id) {
      return false;
    }
  }
  std::unordered_set<ChildOrderId> incoming_ids;
  std::map<ChildOrderId, ChildOrderRecord> staged;
  Qty filled_total = 0;
  Qty pending_new_total = 0;
  Qty live_total = 0;
  Qty pending_cancel_total = 0;
  Qty remaining = parent->total_qty;
  auto consume = [&](Qty& bucket, Qty delta) {
    if (delta < 0 || delta > remaining) {
      return false;
    }
    bucket += delta;
    remaining -= delta;
    return true;
  };
  for (const ChildOrderSnapshot& snapshot : snapshots) {
    if (!ValidateSnapshot(snapshot, parent_id, *parent)) {
      return false;
    }
    if (!incoming_ids.insert(snapshot.child_id).second ||
        children_.contains(snapshot.child_id)) {
      return false;
    }
    if (!consume(filled_total, snapshot.filled_qty)) {
      return false;
    }
    switch (snapshot.state) {
      case ChildState::kPendingNew:
        if (!consume(pending_new_total, snapshot.leaves_qty)) {
          return false;
        }
        break;
      case ChildState::kLive:
        if (!consume(live_total, snapshot.leaves_qty)) {
          return false;
        }
        break;
      case ChildState::kPendingCancel:
        if (!consume(pending_cancel_total, snapshot.leaves_qty)) {
          return false;
        }
        break;
      case ChildState::kFilled:
      case ChildState::kCancelled:
      case ChildState::kRejected:
        break;
    }
    staged.emplace(snapshot.child_id, RecordFromSnapshot(snapshot));
  }
  if (!parents.RestoreAccounting(parent_id, filled_total, pending_new_total,
                                 live_total, pending_cancel_total)) {
    return false;
  }
  children_.merge(staged);
  return true;
}

std::vector<ChildOrderId> ChildOrderTracker::ActiveChildren(
    ParentOrderId parent_id) const {
  std::vector<ChildOrderId> ids;
  for (const auto& entry : children_) {
    if (entry.second.parent_id == parent_id && !entry.second.IsTerminal()) {
      ids.push_back(entry.second.child_id);
    }
  }
  return ids;
}

std::size_t ChildOrderTracker::Size() const noexcept { return children_.size(); }

}  // namespace algo
