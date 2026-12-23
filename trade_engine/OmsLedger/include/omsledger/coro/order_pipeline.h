#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>

#include "omsledger/coro/risk_awaiter.h"
#include "omsledger/state/idempotency.h"
#include "raftproxy/coro/task.h"
#include "trading_common/events.h"

namespace oms {

// 客户端接单请求；撤单不使用 client_order_id。
struct OrderSubmitRequest {
  std::string client_order_id;
  trading::OrderCommand command;
};

enum class OrderPipelineStatus {
  kAccepted,
  kRiskRejected,
  kInvalidRequest,
  kIdempotencyError,
  kFeeTermsUnavailable,
  kInvalidRiskDecision,
  kStoreError,
  kPublishError,
};

struct OrderPipelineResult {
  OrderPipelineStatus status{OrderPipelineStatus::kAccepted};
  trading::OrderId order_id{0};
  trading::RiskDecision risk_decision{};
  bool idempotency_reused{false};
  trading::TraceAndOrderMeta meta{};

  [[nodiscard]] bool ok() const noexcept {
    return status == OrderPipelineStatus::kAccepted;
  }
};

// 返回新单固化的 maker/taker 费率快照；没有匹配规则时返回空。
class OrderFeeTermsProvider {
 public:
  virtual ~OrderFeeTermsProvider() = default;
  virtual std::optional<trading::OrderFeeTerms> Resolve(
      const trading::OrderCommand& command) = 0;
};

// 新单 Working 状态与资金冻结的事务写入。
struct WorkingOrderCommit {
  trading::OrderCommand command;
  trading::OrderFeeTerms fee_terms;
  trading::Price orig_freeze_price{0};
  std::int64_t frozen_cash{0};
};

enum class OrderCommitStatus {
  kCommitted,
  kError,
};

// 由 Phase 3 的 RaftProxy 客户端实现单事务持久化。
class OrderWorkingStore {
 public:
  virtual ~OrderWorkingStore() = default;
  virtual raftproxy::Task<OrderCommitStatus> CommitWorking(
      const WorkingOrderCommit& commit) = 0;

  // 默认逐条提交；需要单事务批量落盘的实现应覆盖此入口。
  virtual raftproxy::Task<OrderCommitStatus> CommitWorkingBatch(
      std::span<const WorkingOrderCommit> commits) {
    for (const WorkingOrderCommit& commit : commits) {
      if (co_await CommitWorking(commit) !=
          OrderCommitStatus::kCommitted) {
        co_return OrderCommitStatus::kError;
      }
    }
    co_return OrderCommitStatus::kCommitted;
  }
};

class MatchCoreCommandSink {
 public:
  virtual ~MatchCoreCommandSink() = default;
  virtual bool Publish(const trading::OrderCommand& command) = 0;
};

// 新单与撤单协程入口。
class OrderCoroPipeline {
 public:
  OrderCoroPipeline(IdempotencyGuard& idempotency,
                    PendingRiskTable& pending_risk,
                    RiskAwaiter::Submit risk_submit,
                    OrderFeeTermsProvider& fee_terms,
                    OrderWorkingStore& working_store,
                    MatchCoreCommandSink& matchcore);

  raftproxy::Task<OrderPipelineResult> Submit(
      OrderSubmitRequest request);

 private:
  IdempotencyGuard& idempotency_;
  PendingRiskTable& pending_risk_;
  RiskAwaiter::Submit risk_submit_;
  OrderFeeTermsProvider& fee_terms_;
  OrderWorkingStore& working_store_;
  MatchCoreCommandSink& matchcore_;
};

}  // namespace oms
