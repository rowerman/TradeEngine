#include "algo/parent_order_manager.h"

#include <algorithm>
#include <limits>

namespace algo {
namespace {

bool IsOpenForChildReports(ParentState state) noexcept {
  return state == ParentState::kActive || state == ParentState::kPaused ||
         state == ParentState::kCancelling;
}

void ApplyCancelTransition(ParentOrder& order) noexcept {
  if (order.ActiveLeaves() == 0) {
    if (order.filled_qty == order.total_qty) {
      order.state = ParentState::kCompleted;
      order.residue_reason = ResidueReason::kNone;
    } else {
      order.state = ParentState::kCancelled;
    }
  } else {
    order.state = ParentState::kCancelling;
  }
}

}  // namespace

bool ParentOrder::CheckInvariant() const noexcept {
  if (total_qty < 0 || filled_qty < 0 || pending_new_leaves < 0 ||
      live_leaves < 0 || pending_cancel_leaves < 0 || remaining_qty < 0) {
    return false;
  }
  const Qty buckets[] = {filled_qty, pending_new_leaves, live_leaves,
                         pending_cancel_leaves, remaining_qty};
  std::uint64_t sum = 0;
  for (const Qty bucket : buckets) {
    const std::uint64_t value = static_cast<std::uint64_t>(bucket);
    if (sum > std::numeric_limits<std::uint64_t>::max() - value) {
      return false;
    }
    sum += value;
  }
  return sum == static_cast<std::uint64_t>(total_qty);
}

ParentOrderManager::ParentOrderManager(bool verify_invariants) noexcept
    : verify_invariants_(verify_invariants) {}

bool ParentOrderManager::CreateParent(const ParentOrderParams& params) {
  if (orders_.find(params.parent_id) != orders_.end()) {
    return false;
  }
  if (params.total_qty <= 0 || params.lot_size <= 0 || params.limit_price < 0) {
    return false;
  }
  if (params.end_ts_ms < params.start_ts_ms) {
    return false;
  }
  if (params.side == Side::kBuy && params.total_qty % params.lot_size != 0) {
    return false;
  }
  ParentOrder order;
  order.parent_id = params.parent_id;
  order.symbol_id = params.symbol_id;
  order.account_id = params.account_id;
  order.algo_type = params.algo_type;
  order.side = params.side;
  order.total_qty = params.total_qty;
  order.lot_size = params.lot_size;
  order.limit_price = params.limit_price;
  order.tick_size = params.tick_size;
  order.start_ts_ms = params.start_ts_ms;
  order.end_ts_ms = params.end_ts_ms;
  order.state = ParentState::kPending;
  order.remaining_qty = params.total_qty;
  if (verify_invariants_ && !order.CheckInvariant()) {
    return false;
  }
  orders_.emplace(params.parent_id, order);
  return true;
}

const ParentOrder* ParentOrderManager::Find(ParentOrderId id) const noexcept {
  const auto it = orders_.find(id);
  return it == orders_.end() ? nullptr : &it->second;
}

ParentOrder* ParentOrderManager::FindMutable(ParentOrderId id) noexcept {
  auto it = orders_.find(id);
  return it == orders_.end() ? nullptr : &it->second;
}

std::size_t ParentOrderManager::Size() const noexcept { return orders_.size(); }

bool ParentOrderManager::CommitState(ParentOrder* order,
                                     const ParentOrder& next) noexcept {
  if (verify_invariants_ && !next.CheckInvariant()) {
    return false;
  }
  *order = next;
  return true;
}

bool ParentOrderManager::CommitAccounting(ParentOrder* order,
                                          const ParentOrder& next_value) noexcept {
  ParentOrder next = next_value;
  if (verify_invariants_ && !next.CheckInvariant()) {
    return false;
  }
  TryFinalizeLocked(next);
  if (verify_invariants_ && !next.CheckInvariant()) {
    return false;
  }
  *order = next;
  return true;
}

bool ParentOrderManager::TryFinalizeLocked(ParentOrder& order) noexcept {
  if (order.filled_qty == order.total_qty && order.ActiveLeaves() == 0) {
    order.state = ParentState::kCompleted;
    order.residue_reason = ResidueReason::kNone;
    return true;
  }
  if (order.state == ParentState::kCancelling && order.ActiveLeaves() == 0) {
    order.state = ParentState::kCancelled;
    return true;
  }
  if (order.side == Side::kBuy && order.remaining_qty > 0 &&
      order.remaining_qty < order.lot_size && order.ActiveLeaves() == 0 &&
      (order.state == ParentState::kActive ||
       order.state == ParentState::kPaused)) {
    order.state = ParentState::kCompletedWithResidue;
    order.residue_reason = ResidueReason::kBuyOddLot;
    return true;
  }
  return false;
}

bool ParentOrderManager::Activate(ParentOrderId id) noexcept {
  ParentOrder* order = FindMutable(id);
  if (order == nullptr || order->state != ParentState::kPending) {
    return false;
  }
  ParentOrder next = *order;
  next.state = ParentState::kActive;
  return CommitState(order, next);
}

bool ParentOrderManager::Reject(ParentOrderId id) noexcept {
  ParentOrder* order = FindMutable(id);
  if (order == nullptr || order->state != ParentState::kPending) {
    return false;
  }
  ParentOrder next = *order;
  next.state = ParentState::kRejected;
  return CommitState(order, next);
}

bool ParentOrderManager::Pause(ParentOrderId id) noexcept {
  ParentOrder* order = FindMutable(id);
  if (order == nullptr || order->state != ParentState::kActive) {
    return false;
  }
  ParentOrder next = *order;
  next.state = ParentState::kPaused;
  return CommitState(order, next);
}

bool ParentOrderManager::Resume(ParentOrderId id) noexcept {
  ParentOrder* order = FindMutable(id);
  if (order == nullptr || order->state != ParentState::kPaused) {
    return false;
  }
  ParentOrder next = *order;
  next.state = ParentState::kActive;
  return CommitState(order, next);
}

bool ParentOrderManager::BeginCancel(ParentOrderId id) noexcept {
  ParentOrder* order = FindMutable(id);
  if (order == nullptr) {
    return false;
  }
  if (order->state != ParentState::kActive &&
      order->state != ParentState::kPaused) {
    return false;
  }
  ParentOrder next = *order;
  ApplyCancelTransition(next);
  return CommitState(order, next);
}

bool ParentOrderManager::Cancel(ParentOrderId id) noexcept {
  ParentOrder* order = FindMutable(id);
  if (order == nullptr) {
    return false;
  }
  ParentOrder next = *order;
  if (next.state == ParentState::kPending) {
    next.state = ParentState::kCancelled;
  } else if (next.state == ParentState::kActive ||
             next.state == ParentState::kPaused) {
    ApplyCancelTransition(next);
  } else {
    return false;
  }
  return CommitState(order, next);
}

bool ParentOrderManager::CompleteWithResidue(ParentOrderId id) noexcept {
  ParentOrder* order = FindMutable(id);
  if (order == nullptr) {
    return false;
  }
  if (order->state != ParentState::kActive &&
      order->state != ParentState::kPaused) {
    return false;
  }
  if (order->remaining_qty <= 0 || order->ActiveLeaves() != 0) {
    return false;
  }
  ParentOrder next = *order;
  next.state = ParentState::kCompletedWithResidue;
  next.residue_reason =
      next.side == Side::kBuy && next.remaining_qty < next.lot_size
          ? ResidueReason::kBuyOddLot
          : ResidueReason::kPriceLimit;
  return CommitState(order, next);
}

bool ParentOrderManager::TryFinalizeBuyOddLotResidue(ParentOrderId id) noexcept {
  if (!HasBuyOddLotResidue(id)) {
    return false;
  }
  ParentOrder* order = FindMutable(id);
  if (order == nullptr) {
    return false;
  }
  if (order->state != ParentState::kActive &&
      order->state != ParentState::kPaused) {
    return false;
  }
  ParentOrder next = *order;
  next.state = ParentState::kCompletedWithResidue;
  next.residue_reason = ResidueReason::kBuyOddLot;
  return CommitState(order, next);
}

Qty ParentOrderManager::ComputeOrderableSlice(ParentOrderId id,
                                             Qty requested_qty) const noexcept {
  const ParentOrder* order = Find(id);
  if (order == nullptr || order->state != ParentState::kActive ||
      requested_qty <= 0 || order->remaining_qty <= 0) {
    return 0;
  }
  const Qty remaining = order->remaining_qty;
  const Qty lot = order->lot_size;
  if (order->side == Side::kBuy) {
    const Qty capped = std::min(requested_qty, remaining);
    return (capped / lot) * lot;
  }
  if (remaining < lot) {
    return remaining;
  }
  if (requested_qty >= remaining) {
    return remaining;
  }
  return (requested_qty / lot) * lot;
}

bool ParentOrderManager::HasBuyOddLotResidue(ParentOrderId id) const noexcept {
  const ParentOrder* order = Find(id);
  return order != nullptr && order->side == Side::kBuy &&
         order->remaining_qty > 0 && order->remaining_qty < order->lot_size &&
         order->ActiveLeaves() == 0;
}

bool ParentOrderManager::RestoreAccounting(ParentOrderId id, Qty filled_qty,
                                           Qty pending_new_leaves,
                                           Qty live_leaves,
                                           Qty pending_cancel_leaves) noexcept {
  ParentOrder* order = FindMutable(id);
  if (order == nullptr || !IsOpenForChildReports(order->state)) {
    return false;
  }
  if (order->filled_qty != 0 || order->ActiveLeaves() != 0 ||
      order->remaining_qty != order->total_qty) {
    return false;
  }
  Qty remaining = order->total_qty;
  for (const Qty bucket : {filled_qty, pending_new_leaves, live_leaves,
                           pending_cancel_leaves}) {
    if (bucket < 0 || bucket > remaining) {
      return false;
    }
    remaining -= bucket;
  }
  ParentOrder next = *order;
  next.filled_qty = filled_qty;
  next.pending_new_leaves = pending_new_leaves;
  next.live_leaves = live_leaves;
  next.pending_cancel_leaves = pending_cancel_leaves;
  next.remaining_qty = remaining;
  return CommitAccounting(order, next);
}

bool ParentOrderManager::ReserveNewChild(ParentOrderId id, Qty qty) noexcept {
  ParentOrder* order = FindMutable(id);
  if (order == nullptr) {
    return false;
  }
  ParentOrder next = *order;
  if (next.state != ParentState::kActive || qty <= 0 ||
      qty > next.remaining_qty) {
    return false;
  }
  if (next.side == Side::kBuy && qty % next.lot_size != 0) {
    return false;
  }
  next.remaining_qty -= qty;
  next.pending_new_leaves += qty;
  return CommitAccounting(order, next);
}

bool ParentOrderManager::RollbackNewChild(ParentOrderId id, Qty qty) noexcept {
  ParentOrder* order = FindMutable(id);
  if (order == nullptr || !IsOpenForChildReports(order->state)) {
    return false;
  }
  ParentOrder next = *order;
  if (qty <= 0 || qty > next.pending_new_leaves) {
    return false;
  }
  next.pending_new_leaves -= qty;
  next.remaining_qty += qty;
  return CommitAccounting(order, next);
}

bool ParentOrderManager::OnChildAck(ParentOrderId id, Qty leaves_qty) noexcept {
  ParentOrder* order = FindMutable(id);
  if (order == nullptr || !IsOpenForChildReports(order->state)) {
    return false;
  }
  ParentOrder next = *order;
  if (leaves_qty <= 0 || leaves_qty > next.pending_new_leaves) {
    return false;
  }
  next.pending_new_leaves -= leaves_qty;
  next.live_leaves += leaves_qty;
  return CommitAccounting(order, next);
}

bool ParentOrderManager::OnChildNewReject(ParentOrderId id,
                                          Qty leaves_qty) noexcept {
  ParentOrder* order = FindMutable(id);
  if (order == nullptr || !IsOpenForChildReports(order->state)) {
    return false;
  }
  ParentOrder next = *order;
  if (leaves_qty <= 0 || leaves_qty > next.pending_new_leaves) {
    return false;
  }
  next.pending_new_leaves -= leaves_qty;
  next.remaining_qty += leaves_qty;
  return CommitAccounting(order, next);
}

bool ParentOrderManager::OnChildPendingCancel(ParentOrderId id,
                                              Qty leaves_qty) noexcept {
  ParentOrder* order = FindMutable(id);
  if (order == nullptr || !IsOpenForChildReports(order->state)) {
    return false;
  }
  ParentOrder next = *order;
  if (leaves_qty <= 0 || leaves_qty > next.live_leaves) {
    return false;
  }
  next.live_leaves -= leaves_qty;
  next.pending_cancel_leaves += leaves_qty;
  return CommitAccounting(order, next);
}

bool ParentOrderManager::OnChildCancelReject(ParentOrderId id,
                                             Qty leaves_qty) noexcept {
  ParentOrder* order = FindMutable(id);
  if (order == nullptr || !IsOpenForChildReports(order->state)) {
    return false;
  }
  ParentOrder next = *order;
  if (leaves_qty <= 0 || leaves_qty > next.pending_cancel_leaves) {
    return false;
  }
  next.pending_cancel_leaves -= leaves_qty;
  next.live_leaves += leaves_qty;
  return CommitAccounting(order, next);
}

bool ParentOrderManager::OnChildCanceled(ParentOrderId id, Qty leaves_qty,
                                        ChildState from_state) noexcept {
  ParentOrder* order = FindMutable(id);
  if (order == nullptr || !IsOpenForChildReports(order->state)) {
    return false;
  }
  ParentOrder next = *order;
  if (leaves_qty <= 0) {
    return false;
  }
  switch (from_state) {
    case ChildState::kPendingNew:
      if (leaves_qty > next.pending_new_leaves) {
        return false;
      }
      next.pending_new_leaves -= leaves_qty;
      break;
    case ChildState::kLive:
      if (leaves_qty > next.live_leaves) {
        return false;
      }
      next.live_leaves -= leaves_qty;
      break;
    case ChildState::kPendingCancel:
      if (leaves_qty > next.pending_cancel_leaves) {
        return false;
      }
      next.pending_cancel_leaves -= leaves_qty;
      break;
    default:
      return false;
  }
  next.remaining_qty += leaves_qty;
  return CommitAccounting(order, next);
}

bool ParentOrderManager::OnChildFill(ParentOrderId id, Qty exec_qty,
                                     ChildState from_state) noexcept {
  ParentOrder* order = FindMutable(id);
  if (order == nullptr || !IsOpenForChildReports(order->state)) {
    return false;
  }
  ParentOrder next = *order;
  if (exec_qty <= 0) {
    return false;
  }
  switch (from_state) {
    case ChildState::kPendingNew:
      if (exec_qty > next.pending_new_leaves) {
        return false;
      }
      next.pending_new_leaves -= exec_qty;
      break;
    case ChildState::kLive:
      if (exec_qty > next.live_leaves) {
        return false;
      }
      next.live_leaves -= exec_qty;
      break;
    case ChildState::kPendingCancel:
      if (exec_qty > next.pending_cancel_leaves) {
        return false;
      }
      next.pending_cancel_leaves -= exec_qty;
      break;
    default:
      return false;
  }
  next.filled_qty += exec_qty;
  return CommitAccounting(order, next);
}

bool ParentOrderManager::VerifyAllInvariants() const noexcept {
  for (const auto& entry : orders_) {
    if (!entry.second.CheckInvariant()) {
      return false;
    }
  }
  return true;
}

}  // namespace algo
