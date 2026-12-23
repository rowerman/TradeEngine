#include "omsledger/coro/order_pipeline.h"

#include <utility>

namespace oms {
namespace {

bool IsValidSide(trading::Side side) noexcept {
  return side == trading::Side::kBuy || side == trading::Side::kSell;
}

bool IsValidOrderType(trading::OrderType type) noexcept {
  return type == trading::OrderType::kLimit ||
         type == trading::OrderType::kMarket ||
         type == trading::OrderType::kIOC ||
         type == trading::OrderType::kFOK;
}

bool IsValidNewOrder(const OrderSubmitRequest& request) noexcept {
  const trading::OrderCommand& command = request.command;
  return !request.client_order_id.empty() &&
         command.cmd_type == trading::CmdType::kNewOrder &&
         command.req_id != 0 && command.order_id == 0 &&
         command.account_id != 0 && command.symbol_id != 0 &&
         command.qty > 0 && command.price >= 0 &&
         IsValidSide(command.side) &&
         IsValidOrderType(command.order_type);
}

bool IsValidCancelOrder(const trading::OrderCommand& command) noexcept {
  return command.cmd_type == trading::CmdType::kCancelOrder &&
         command.req_id != 0 && command.order_id != 0 &&
         command.account_id != 0 && command.symbol_id != 0 &&
         command.qty > 0 && IsValidSide(command.side);
}

bool MatchesRiskDecision(const trading::OrderCommand& command,
                         const trading::RiskDecision& decision) noexcept {
  return decision.req_id == command.req_id &&
         decision.order_id == command.order_id &&
         decision.account_id == command.account_id &&
         decision.cmd_type == command.cmd_type &&
         decision.risk_price >= 0 && decision.approved_qty > 0 &&
         decision.approved_qty <= command.qty &&
         decision.frozen_amount >= 0;
}

OrderPipelineResult Rejected(OrderPipelineStatus status,
                             const trading::OrderCommand& command,
                             trading::RiskDecision decision = {}) {
  return {
      .status = status,
      .order_id = command.order_id,
      .risk_decision = decision,
      .meta = command.meta,
  };
}

}  // namespace

OrderCoroPipeline::OrderCoroPipeline(
    IdempotencyGuard& idempotency, PendingRiskTable& pending_risk,
    RiskAwaiter::Submit risk_submit,
    OrderFeeTermsProvider& fee_terms,
    OrderWorkingStore& working_store,
    MatchCoreCommandSink& matchcore)
    : idempotency_(idempotency),
      pending_risk_(pending_risk),
      risk_submit_(std::move(risk_submit)),
      fee_terms_(fee_terms),
      working_store_(working_store),
      matchcore_(matchcore) {}

raftproxy::Task<OrderPipelineResult> OrderCoroPipeline::Submit(
    OrderSubmitRequest request) {
  trading::OrderCommand& command = request.command;
  const bool is_new_order =
      command.cmd_type == trading::CmdType::kNewOrder;
  if ((is_new_order && !IsValidNewOrder(request)) ||
      (!is_new_order && !IsValidCancelOrder(command))) {
    co_return Rejected(OrderPipelineStatus::kInvalidRequest, command);
  }

  OrderPipelineResult result;
  result.order_id = command.order_id;

  trading::OrderFeeTerms fee_terms{};
  if (is_new_order) {
    const IdempotencyResult idempotency =
        idempotency_.Resolve(command.account_id,
                             request.client_order_id);
    if (!idempotency.ok()) {
      co_return Rejected(OrderPipelineStatus::kIdempotencyError,
                         command);
    }
    command.order_id = idempotency.order_id;
    result.order_id = idempotency.order_id;
    result.idempotency_reused = idempotency.reused;

    const std::optional<trading::OrderFeeTerms> resolved =
        fee_terms_.Resolve(command);
    if (!resolved.has_value() || !resolved->IsValid()) {
      co_return Rejected(OrderPipelineStatus::kFeeTermsUnavailable,
                         command);
    }
    fee_terms = *resolved;
  }

  const trading::RiskOrderRequest risk_request{
      .command = command,
      .fee_terms = fee_terms,
  };
  trading::RiskDecision decision = co_await RiskAwaiter(
      pending_risk_, risk_request, risk_submit_);
  if (!decision.approved) {
    co_return Rejected(OrderPipelineStatus::kRiskRejected, command,
                       decision);
  }
  if (!MatchesRiskDecision(command, decision)) {
    co_return Rejected(OrderPipelineStatus::kInvalidRiskDecision,
                       command, decision);
  }

  command.qty = decision.approved_qty;
  if (is_new_order) {
    const OrderCommitStatus commit_status =
        co_await working_store_.CommitWorking(WorkingOrderCommit{
            .command = command,
            .fee_terms = fee_terms,
            .orig_freeze_price = decision.risk_price,
            .frozen_cash = decision.frozen_amount,
        });
    if (commit_status != OrderCommitStatus::kCommitted) {
      co_return Rejected(OrderPipelineStatus::kStoreError, command,
                         decision);
    }
  }

  if (!matchcore_.Publish(command)) {
    co_return Rejected(OrderPipelineStatus::kPublishError, command,
                       decision);
  }

  result.status = OrderPipelineStatus::kAccepted;
  result.risk_decision = decision;
  result.meta = command.meta;
  co_return result;
}

}  // namespace oms
