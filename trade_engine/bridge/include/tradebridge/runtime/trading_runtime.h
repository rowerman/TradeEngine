#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <iosfwd>
#include <memory>
#include <optional>
#include <span>
#include <string>

#include "feedhub/book/l2_order_book.h"
#include "matchcore/auction/call_auction.h"
#include "matchcore/engine/egress_router.h"
#include "matchcore/persist/kv_snapshot_store.h"
#include "omsledger/coro/order_pipeline.h"
#include "omsledger/coro/report_dispatcher.h"
#include "omsledger/state/idempotency.h"
#include "riskgate/account/account_context.h"
#include "riskgate/common/risk_config.h"
#include "riskgate/gateway/config_kv_store.h"
#include "tradebridge/audit/system_invariant_auditor.h"
#include "tradebridge/runtime/feed_bridge.h"

namespace raftpd {
class IdAllocator;
}

namespace telemetry {
class MetricsRegistry;
}

#ifndef TRADEBRIDGE_ENABLE_TELEMETRY
#define TRADEBRIDGE_ENABLE_TELEMETRY 0
#endif

namespace tradebridge {

enum class PersistenceMode {
  kStrongSync,
  kFastJournal,
};

struct FastJournalRuntimeOptions {
  std::string name;
  std::uint64_t capacity{65536};
  std::size_t batch_size{256};
  std::uint32_t max_batch_attempts{80};
  std::chrono::microseconds poll_interval{50};
  std::chrono::milliseconds retry_delay{10};
};

struct TelemetryRuntimeOptions {
  telemetry::MetricsRegistry* metrics{nullptr};
  bool enable_latency_tracking{false};
  bool use_rdtsc{false};
  bool lock_memory{false};
  bool pin_threads{false};
  int base_core_id{-1};
  int realtime_priority{0};
};

struct TradingRuntimeOptions {
  std::size_t report_queue_capacity{8192};
  FeedBridgeMode feed_transport{FeedBridgeMode::kInProcess};
  PersistenceMode persistence_mode{PersistenceMode::kStrongSync};
  FastJournalRuntimeOptions fast_journal{};
  trading::SeqNum first_order_seq_num{1};
  trading::SeqNum first_feed_seq_num{1};
  trading::SessionPhase initial_session_phase{
      trading::SessionPhase::kContinuous};
  // 同时设置后端和间隔后启用撮合 WAL 与周期快照。
  matchcore::SnapshotBackend* match_snapshot_backend{nullptr};
  std::size_t match_snapshot_interval{0};
  TelemetryRuntimeOptions telemetry{};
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
  std::uint64_t working_journal_appends{0};
  std::uint64_t working_journal_append_failures{0};
  std::uint64_t async_persistence_batches{0};
  std::uint64_t async_persisted_orders{0};
  std::uint64_t async_persistence_failures{0};
  std::uint64_t async_last_persisted_sequence{0};
  bool async_persistence_failed{false};
  std::uint64_t match_journals{0};
  std::uint64_t match_snapshots{0};
  bool match_persistence_failed{false};
  trading::SeqNum last_feed_seq_num{0};
};

struct TradingRuntimeRecoveryCursor {
  trading::SeqNum next_order_seq_num{1};
  trading::SeqNum next_feed_seq_num{1};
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

  // 启动前批量安装 OMS 导出的权威账户、持仓和冻结状态。
  bool LoadRecoveredAccounts(
      std::span<const riskgate::AccountInitialState> accounts);

  // 启动前从最新快照和 WAL 加载单标的订单簿。
  bool RecoverMatchState(trading::SymbolId symbol_id,
                         matchcore::SnapshotBackend& backend);

  // 安装全部恢复结果，并续接订单定序和行情序号。
  bool CommitRecovery();

  // 返回恢复提交后的下一订单定序号和下一行情序号。
  [[nodiscard]] TradingRuntimeRecoveryCursor RecoveryCursor() const;

  // 运行时只允许启动一次；启动成功后开始接收订单。
  bool Start();

  // 原子更新 RiskGate 内存配置及配置 KV。
  bool UpdateRiskConfig(const riskgate::RiskConfig& config);

  // 按交易日顺序切换撮合时段，失败时保持原时段。
  bool TransitionSession(trading::SessionPhase next_phase,
                         std::uint64_t timestamp_ns);

  // 在当前集合竞价时段执行指定标的竞价，并返回平衡价和成交量。
  [[nodiscard]] std::optional<matchcore::CallAuctionResult>
  ExecuteCallAuction(trading::SymbolId symbol_id,
                     trading::Price reference_price,
                     std::uint64_t timestamp_ns);

  [[nodiscard]] trading::SessionPhase session_phase() const noexcept;

  // 停止接单并等待已提交协程及所有内部队列排空。
  void Shutdown();

  // 等待调用时已进入日志的订单全部完成异步落盘。
  [[nodiscard]] bool WaitForPersistence(
      std::chrono::milliseconds timeout);

  [[nodiscard]] bool IsRunning() const noexcept;

  // 提交一个 OMS 新单或撤单请求；未来对象在流水线结束后得到结果。
  [[nodiscard]] std::future<oms::OrderPipelineResult> Submit(
      oms::OrderSubmitRequest request);

  [[nodiscard]] TradingRuntimeStats Stats() const noexcept;

  // 导出阶段延迟直方图报告；未启用延迟观测时为空操作。
  void ExportLatencyReport(std::ostream& os) const;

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
