#pragma once

#include <cstddef>
#include <cstdint>
#include <future>
#include <memory>
#include <optional>

#include "feedhub/book/l2_order_book.h"
#include "matchcore/engine/egress_router.h"
#include "omsledger/coro/order_pipeline.h"
#include "omsledger/coro/report_dispatcher.h"
#include "omsledger/state/idempotency.h"
#include "riskgate/common/risk_config.h"
#include "riskgate/gateway/config_kv_store.h"
#include "tradebridge/audit/system_invariant_auditor.h"
#include "tradebridge/runtime/feed_bridge.h"

namespace raftpd {
class IdAllocator;
}

namespace tradebridge {

struct TradingRuntimeOptions {
  std::size_t report_queue_capacity{8192};
  FeedBridgeMode feed_transport{FeedBridgeMode::kInProcess};
};

struct TradingRuntimeStats {
  std::uint64_t risk_decisions{0};
  std::uint64_t risk_completions{0};
  std::uint64_t risk_completion_failures{0};
  std::uint64_t oms_reports{0};
  std::uint64_t oms_dispatch_failures{0};
  std::uint64_t feed_frames{0};
  std::uint64_t feed_trades{0};
  std::uint64_t feed_gaps{0};
  std::uint64_t feed_overruns{0};
  trading::SeqNum last_feed_seq_num{0};
};

// 进程内全链路运行时，负责模块接线、线程启停和队列排空。
class TradingRuntime {
 public:
  TradingRuntime(
      riskgate::RiskConfigKvClient& config_client,
      const riskgate::RiskConfig& initial_config,
      oms::IdempotencyStore& idempotency_store,
      raftpd::IdAllocator& order_id_allocator,
      oms::OrderFeeTermsProvider& fee_terms,
      oms::OrderWorkingStore& working_store,
      oms::ReportTransactionSink& report_transaction,
      matchcore::TradeIdRangeAllocator& trade_id_allocator,
      TradingRuntimeOptions options = {});
  ~TradingRuntime();

  TradingRuntime(const TradingRuntime&) = delete;
  TradingRuntime& operator=(const TradingRuntime&) = delete;
  TradingRuntime(TradingRuntime&&) = delete;
  TradingRuntime& operator=(TradingRuntime&&) = delete;

  // 账户状态只能在启动前注册。
  bool RegisterAccount(trading::AccountId account_id,
                       std::int64_t available_cash);
  bool SetAvailablePosition(trading::AccountId account_id,
                            trading::SymbolId symbol_id,
                            trading::Qty available_qty);

  // 运行时只允许启动一次；启动成功后开始接收订单。
  bool Start();

  // 原子更新 RiskGate 内存配置及配置 KV。
  bool UpdateRiskConfig(const riskgate::RiskConfig& config);

  // 停止接单并等待已提交协程及所有内部队列排空。
  void Shutdown();

  [[nodiscard]] bool IsRunning() const noexcept;

  // 提交一个 OMS 新单或撤单请求；未来对象在流水线结束后得到结果。
  [[nodiscard]] std::future<oms::OrderPipelineResult> Submit(
      oms::OrderSubmitRequest request);

  [[nodiscard]] TradingRuntimeStats Stats() const noexcept;

  // 返回 FeedHub 当前 Top-N 盘口副本；标的不存在时返回空。
  [[nodiscard]] std::optional<feedhub::L2Snapshot> GetL2Snapshot(
      trading::SymbolId symbol_id,
      std::size_t depth = feedhub::kMaxL2Depth) const;

  // 仅停机后调用；返回四项不变量审计所需的终态快照。
  [[nodiscard]] std::optional<TradingRuntimeAuditSnapshot>
  CaptureAuditSnapshot(
      std::size_t depth = feedhub::kMaxL2Depth) const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace tradebridge
