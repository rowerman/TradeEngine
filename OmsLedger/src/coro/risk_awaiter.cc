#include "omsledger/coro/risk_awaiter.h"

#include <stdexcept>
#include <utility>

namespace oms {

struct PendingRiskTable::PendingEntry {
  std::uint64_t req_id{0};
  std::coroutine_handle<> handle;
  trading::RiskDecision decision{};
  bool suspended{false};
  bool completed{false};
};

namespace {

trading::RiskDecision MakeReject(const trading::OrderCommand& command,
                                 trading::RejectReason reason) {
  return trading::RiskDecision{
      .req_id = command.req_id,
      .order_id = command.order_id,
      .account_id = command.account_id,
      .risk_price = command.price,
      .approved_qty = 0,
      .frozen_amount = 0,
      .cmd_type = command.cmd_type,
      .approved = false,
      .reject_reason = reason,
  };
}

}  // namespace

RiskCompletionStatus PendingRiskTable::Complete(
    const trading::RiskDecision& decision) {
  std::coroutine_handle<> handle;
  {
    std::lock_guard lock(mutex_);
    const auto iterator = pending_.find(decision.req_id);
    if (iterator == pending_.end()) {
      return RiskCompletionStatus::kNotFound;
    }

    const std::shared_ptr<PendingEntry>& entry = iterator->second;
    entry->decision = decision;
    entry->completed = true;
    if (!entry->suspended) {
      return RiskCompletionStatus::kStored;
    }

    handle = entry->handle;
    pending_.erase(iterator);
  }

  if (handle && !handle.done()) {
    handle.resume();
  }
  return RiskCompletionStatus::kResumed;
}

std::size_t PendingRiskTable::size() const {
  std::lock_guard lock(mutex_);
  return pending_.size();
}

PendingRiskTable::RegistrationStatus PendingRiskTable::Register(
    std::uint64_t req_id,
    const std::shared_ptr<PendingEntry>& entry) {
  if (req_id == 0 || !entry) {
    return RegistrationStatus::kInvalidRequest;
  }

  std::lock_guard lock(mutex_);
  if (!pending_.emplace(req_id, entry).second) {
    return RegistrationStatus::kDuplicate;
  }
  return RegistrationStatus::kRegistered;
}

bool PendingRiskTable::MarkSuspended(
    const std::shared_ptr<PendingEntry>& entry) {
  if (!entry) {
    return false;
  }

  std::lock_guard lock(mutex_);
  if (!entry->completed) {
    entry->suspended = true;
    return true;
  }

  pending_.erase(entry->req_id);
  return false;
}

void PendingRiskTable::Cancel(
    const std::shared_ptr<PendingEntry>& entry) {
  if (!entry) {
    return;
  }

  std::lock_guard lock(mutex_);
  const auto iterator = pending_.find(entry->req_id);
  if (iterator != pending_.end() && iterator->second == entry) {
    pending_.erase(iterator);
  }
}

RiskAwaiter::RiskAwaiter(PendingRiskTable& table,
                         trading::RiskOrderRequest request,
                         Submit submit)
    : table_(&table),
      request_(std::move(request)),
      submit_(std::move(submit)) {}

RiskAwaiter::~RiskAwaiter() {
  if (entry_) {
    table_->Cancel(entry_);
  }
}

bool RiskAwaiter::await_suspend(std::coroutine_handle<> awaiting) {
  if (request_.command.req_id == 0) {
    immediate_result_ = MakeReject(
        request_.command, trading::RejectReason::kInvalidOrder);
    return false;
  }

  entry_ = std::make_shared<PendingRiskTable::PendingEntry>();
  entry_->req_id = request_.command.req_id;
  entry_->handle = awaiting;
  if (table_->Register(request_.command.req_id, entry_) !=
      PendingRiskTable::RegistrationStatus::kRegistered) {
    entry_.reset();
    failure_ = std::make_exception_ptr(
        std::logic_error("duplicate risk req_id"));
    return false;
  }

  if (!submit_ || !submit_(request_)) {
    table_->Cancel(entry_);
    entry_.reset();
    immediate_result_ = MakeReject(
        request_.command, trading::RejectReason::kSystemUnavailable);
    return false;
  }

  return table_->MarkSuspended(entry_);
}

trading::RiskDecision RiskAwaiter::await_resume() {
  if (failure_) {
    std::rethrow_exception(failure_);
  }
  if (immediate_result_.has_value()) {
    return std::move(*immediate_result_);
  }
  if (entry_ && entry_->completed) {
    return entry_->decision;
  }
  throw std::logic_error("risk awaiter completed without a decision");
}

}  // namespace oms
