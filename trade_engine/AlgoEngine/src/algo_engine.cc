#include "algo/algo_engine.h"

#include <cmath>
#include <limits>
#include <utility>

#include "algo/price_utils.h"

namespace algo {
namespace {

bool IsValidOpenIntervalRate(double rate) noexcept {
  return std::isfinite(rate) && rate > 0.0 && rate < 1.0;
}

bool IsCancellableState(ParentState state) noexcept {
  return state == ParentState::kPending || state == ParentState::kActive ||
         state == ParentState::kPaused;
}

}  // namespace

AlgoEngine::AlgoEngine(IOrderSender& sender, IMarketDataView& market_data,
                       IClock& clock)
    : sender_(sender),
      market_data_(market_data),
      clock_(clock),
      timer_wheel_(clock) {}

void AlgoEngine::RecordRejected(ParentOrderId id, std::string reason) {
  rejected_parents_[id] = std::move(reason);
}

SubmitResult AlgoEngine::SubmitParent(const ParentSubmitRequest& req) {
  SubmitResult result;
  result.parent_id = req.parent_id;

  const bool duplicate =
      parents_.Find(req.parent_id) != nullptr ||
      rejected_parents_.find(req.parent_id) != rejected_parents_.end();
  if (duplicate) {
    result.status = SubmitStatus::kRejected;
    result.reject_reason = "duplicate parent_id";
    return result;
  }

  auto reject = [&](std::string reason) {
    RecordRejected(req.parent_id, reason);
    result.status = SubmitStatus::kRejected;
    result.reject_reason = std::move(reason);
    return result;
  };

  if (req.total_qty <= 0) {
    return reject("total_qty must be positive");
  }
  if (req.lot_size <= 0) {
    return reject("lot_size must be positive");
  }
  if (req.tick_size <= 0) {
    return reject("tick_size must be positive");
  }
  if (req.side == Side::kBuy && req.total_qty % req.lot_size != 0) {
    return reject("buy total_qty must be a multiple of lot_size");
  }
  if (req.limit_price < 0) {
    return reject("limit_price must be non-negative");
  }
  if (req.limit_price > 0 &&
      !IsTickAligned(req.limit_price, req.tick_size)) {
    return reject("limit_price must be aligned to tick_size");
  }
  if (req.end_ts_ms < req.start_ts_ms) {
    return reject("end_ts_ms must not precede start_ts_ms");
  }
  if (req.algo_type == AlgoType::kPov) {
    if (!IsValidOpenIntervalRate(req.participation_rate)) {
      return reject("participation_rate must be finite and in (0, 1)");
    }
  } else if (req.participation_rate != 0.0 &&
             !IsValidOpenIntervalRate(req.participation_rate)) {
    return reject("participation_rate must be finite and in (0, 1)");
  }

  ParentOrderParams params;
  params.parent_id = req.parent_id;
  params.symbol_id = req.symbol_id;
  params.account_id = req.account_id;
  params.algo_type = req.algo_type;
  params.side = req.side;
  params.total_qty = req.total_qty;
  params.lot_size = req.lot_size;
  params.limit_price = req.limit_price;
  params.tick_size = req.tick_size;
  params.start_ts_ms = req.start_ts_ms;
  params.end_ts_ms = req.end_ts_ms;
  if (!parents_.CreateParent(params)) {
    return reject("parent creation failed");
  }
  if (!parents_.Activate(req.parent_id)) {
    parents_.Reject(req.parent_id);
    return reject("parent activation failed");
  }

  accepted_parent_ids_.push_back(req.parent_id);
  result.status = SubmitStatus::kAccepted;
  return result;
}

bool AlgoEngine::PauseParent(ParentOrderId id) {
  return parents_.Pause(id);
}

bool AlgoEngine::ResumeParent(ParentOrderId id) {
  return parents_.Resume(id);
}

bool AlgoEngine::CancelParent(ParentOrderId id) {
  const ParentOrder* parent = parents_.Find(id);
  if (parent == nullptr) {
    return false;
  }
  const bool retrying_cancelling = parent->state == ParentState::kCancelling;
  if (!retrying_cancelling && !IsCancellableState(parent->state)) {
    return false;
  }
  if (!retrying_cancelling && !parents_.Cancel(id)) {
    return false;
  }
  const TimestampMs now_ms = clock_.NowMs();
  for (const ChildOrderId child_id : children_.ActiveChildren(id)) {
    if (retrying_cancelling) {
      const ChildOrderRecord* child = children_.Find(child_id);
      if (child == nullptr || child->state != ChildState::kLive) {
        continue;
      }
    }
    CancelChildRequest cancel_req;
    const CancelRequestStatus status =
        children_.RequestCancel(parents_, child_id, now_ms, &cancel_req);
    if (status == CancelRequestStatus::kSendCancelNow &&
        !sender_.SendCancelOrder(cancel_req)) {
      children_.RollbackPendingCancel(parents_, child_id);
    }
  }
  return true;
}

std::size_t AlgoEngine::CancelAll() {
  std::size_t count = 0;
  for (const ParentOrderId id : accepted_parent_ids_) {
    const ParentOrder* parent = parents_.Find(id);
    if (parent == nullptr) {
      continue;
    }
    const ParentState state = parent->state;
    if (CancelParent(id) && IsCancellableState(state)) {
      ++count;
    }
  }
  return count;
}

bool AlgoEngine::SubmitChildOrder(ParentOrderId parent_id, Qty qty,
                                  Price price, OrderType order_type,
                                  ChildOrderId* out_child_id) {
  if (!sender_.IsConnected()) {
    return false;
  }
  const ParentOrder* parent = parents_.Find(parent_id);
  if (parent == nullptr || parent->state != ParentState::kActive) {
    return false;
  }
  if (order_type != OrderType::kMarket) {
    if (price <= 0 || !IsTickAligned(price, parent->tick_size)) {
      return false;
    }
    if (parent->limit_price > 0) {
      if (parent->side == Side::kBuy && price > parent->limit_price) {
        return false;
      }
      if (parent->side == Side::kSell && price < parent->limit_price) {
        return false;
      }
    }
  }
  const ChildOrderId child_id = next_child_id_;
  ChildOrderRequest req;
  req.parent_id = parent_id;
  req.child_id = child_id;
  req.symbol_id = parent->symbol_id;
  req.account_id = parent->account_id;
  req.side = parent->side;
  req.order_type = order_type;
  req.price = price;
  req.qty = qty;
  req.submit_ts_ms = clock_.NowMs();
  if (!children_.RegisterNewChild(parents_, req)) {
    return false;
  }
  next_child_id_ = child_id + 1;
  if (!sender_.SendNewOrder(req)) {
    children_.RollbackNewChild(parents_, child_id);
    return false;
  }
  if (out_child_id != nullptr) {
    *out_child_id = child_id;
  }
  return true;
}

ReportResult AlgoEngine::OnOrderReport(const ExecutionReport& report) {
  ReportResult result = children_.OnReport(parents_, report);
  if (report.kind == ReportKind::kFill &&
      result.outcome == ReportOutcome::kApplied && report.exec_qty > 0) {
    const ChildOrderRecord* child = children_.Find(report.child_id);
    if (child != nullptr) {
      market_data_.RecordOwnFill(child->symbol_id, report.exec_qty);
    }
  }
  if (result.should_send_deferred_cancel) {
    if (!sender_.SendCancelOrder(result.deferred_cancel_req)) {
      children_.RollbackPendingCancel(parents_, report.child_id);
      result.should_send_deferred_cancel = false;
    }
  }
  return result;
}

bool AlgoEngine::ImportChildSnapshots(
    ParentOrderId parent_id,
    const std::vector<ChildOrderSnapshot>& snapshots) {
  for (const ChildOrderSnapshot& snapshot : snapshots) {
    if (snapshot.child_id == std::numeric_limits<ChildOrderId>::max()) {
      return false;
    }
  }
  if (!children_.ImportSnapshots(parents_, parent_id, snapshots)) {
    return false;
  }
  for (const ChildOrderSnapshot& snapshot : snapshots) {
    if (snapshot.child_id >= next_child_id_) {
      next_child_id_ = snapshot.child_id + 1;
    }
  }
  return true;
}

std::size_t AlgoEngine::OnTimerTick() { return timer_wheel_.Advance(); }

std::size_t AlgoEngine::OnTimerAdvanceTo(TimestampMs now_ms) {
  return timer_wheel_.AdvanceTo(now_ms);
}

std::optional<ParentState> AlgoEngine::GetParentState(
    ParentOrderId id) const noexcept {
  const ParentOrder* parent = parents_.Find(id);
  if (parent != nullptr) {
    return parent->state;
  }
  if (rejected_parents_.find(id) != rejected_parents_.end()) {
    return ParentState::kRejected;
  }
  return std::nullopt;
}

std::string AlgoEngine::GetRejectReason(ParentOrderId id) const {
  const auto it = rejected_parents_.find(id);
  return it == rejected_parents_.end() ? std::string{} : it->second;
}

const ParentOrder* AlgoEngine::FindParent(ParentOrderId id) const noexcept {
  return parents_.Find(id);
}

bool AlgoEngine::VerifyAllInvariants() const noexcept {
  return parents_.VerifyAllInvariants();
}

HierarchicalTimerWheel& AlgoEngine::TimerWheel() noexcept {
  return timer_wheel_;
}

const ChildOrderTracker& AlgoEngine::ChildTracker() const noexcept {
  return children_;
}

const ParentOrderManager& AlgoEngine::ParentManager() const noexcept {
  return parents_;
}

}  // namespace algo
