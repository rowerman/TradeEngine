#include "tradebridge/runtime/recovery_orchestrator.h"

#include <array>
#include <exception>
#include <latch>
#include <thread>
#include <utility>
#include <vector>

#include "raftpd/metadata/id_allocator.h"

namespace tradebridge {
namespace {

RecoveryResult Failure(RecoveryStatus status, RecoveryStage stage,
                       std::string message) {
  return {
      .status = status,
      .failed_stage = stage,
      .cursor = {},
      .message = std::move(message),
  };
}

}  // namespace

RecoveryOrchestrator::RecoveryOrchestrator(
    TradingRuntime& runtime,
    raftpd::IdAllocator& order_id_allocator,
    matchcore::TradeIdRangeAllocator& trade_id_allocator,
    oms::LedgerTransactionFactory& ledger_transaction_factory,
    matchcore::SnapshotBackend& match_snapshot_backend,
    RecoveryHealthChecks health_checks,
    oms::StateExportOptions state_export_options)
    : runtime_(runtime),
      order_id_allocator_(order_id_allocator),
      trade_id_allocator_(trade_id_allocator),
      ledger_transaction_factory_(ledger_transaction_factory),
      match_snapshot_backend_(match_snapshot_backend),
      health_checks_(std::move(health_checks)),
      state_export_options_(state_export_options) {}

RecoveryResult RecoveryOrchestrator::Recover(
    std::span<const trading::SymbolId> symbols) {
  std::lock_guard lock(mutex_);
  if (attempted_) {
    return Failure(RecoveryStatus::kInvalidState,
                   RecoveryStage::kNone, "恢复流程已执行");
  }
  attempted_ = true;
  if (symbols.empty()) {
    return Failure(RecoveryStatus::kInvalidState,
                   RecoveryStage::kNone, "恢复标的列表为空");
  }

  // 三个存储服务并行探活，全部完成后才允许进入状态恢复。
  std::array<bool, 3> healthy{false, false, false};
  std::array<std::jthread, 3> probes;
  std::latch probe_barrier(3);
  const auto run_probe =
      [&](std::size_t index, const std::function<bool()>& probe) {
        try {
          healthy[index] = probe && probe();
        } catch (...) {
          healthy[index] = false;
        }
        probe_barrier.arrive_and_wait();
      };
  probes[0] = std::jthread([&] {
    run_probe(0, health_checks_.raft_pd);
  });
  probes[1] = std::jthread([&] {
    run_probe(1, health_checks_.kv_store);
  });
  probes[2] = std::jthread([&] {
    run_probe(2, health_checks_.raft_proxy);
  });
  probe_barrier.wait();
  for (std::jthread& probe : probes) {
    probe.join();
  }
  if (!healthy[0] || !healthy[1] || !healthy[2]) {
    return Failure(
        RecoveryStatus::kStorageHealthFailed,
        RecoveryStage::kStorageHealth,
        !healthy[0] ? "RaftPD 探活失败"
                    : (!healthy[1] ? "KV-store 探活失败"
                                   : "RaftProxy 探活失败"));
  }

  std::uint64_t first_order_id = 0;
  std::uint64_t last_order_id = 0;
  // 恢复前确认号段可用；只消耗一个探测号，允许全局序号出现空洞。
  const raftkv::Status order_status = order_id_allocator_.AllocateRange(
      1, &first_order_id, &last_order_id);
  if (!order_status.ok() || first_order_id == 0 ||
      last_order_id < first_order_id) {
    return Failure(
        RecoveryStatus::kIdAllocationFailed,
        RecoveryStage::kIdAllocation,
        "订单号续接失败: " + order_status.ToString());
  }
  matchcore::TradeIdRange trade_range;
  if (!trade_id_allocator_.Acquire(1, trade_range) ||
      trade_range.first == 0 ||
      trade_range.last < trade_range.first) {
    return Failure(RecoveryStatus::kIdAllocationFailed,
                   RecoveryStage::kIdAllocation,
                   "成交号续接失败");
  }

  oms::StateExporter exporter(ledger_transaction_factory_,
                              state_export_options_);
  oms::StateExportResult exported = exporter.Export();
  if (!exported.ok()) {
    return Failure(RecoveryStatus::kOmsStateFailed,
                   RecoveryStage::kOmsState,
                   "OMS 状态导出失败: " + exported.message);
  }
  if (!runtime_.LoadRecoveredAccounts(exported.accounts)) {
    return Failure(RecoveryStatus::kOmsStateFailed,
                   RecoveryStage::kOmsState,
                   "RiskGate 状态灌入失败");
  }

  for (const trading::SymbolId symbol_id : symbols) {
    if (!runtime_.RecoverMatchState(symbol_id,
                                    match_snapshot_backend_)) {
      return Failure(RecoveryStatus::kMatchStateFailed,
                     RecoveryStage::kMatchState,
                     "MatchCore 恢复失败: symbol=" +
                         std::to_string(symbol_id));
    }
  }
  if (!runtime_.CommitRecovery()) {
    return Failure(RecoveryStatus::kMatchStateFailed,
                   RecoveryStage::kMatchState,
                   "MatchCore 恢复状态安装失败");
  }

  bool start_status = false;
  try {
    start_status = runtime_.Start();
  } catch (const std::exception& error) {
    runtime_.Shutdown();
    return Failure(RecoveryStatus::kGateOpenFailed,
                   RecoveryStage::kGateOpen, error.what());
  } catch (...) {
    runtime_.Shutdown();
    return Failure(RecoveryStatus::kGateOpenFailed,
                   RecoveryStage::kGateOpen, "运行时启动异常");
  }
  if (!start_status) {
    runtime_.Shutdown();
    return Failure(RecoveryStatus::kGateOpenFailed,
                   RecoveryStage::kGateOpen, "运行时启动失败");
  }

  return {
      .status = RecoveryStatus::kReady,
      .failed_stage = RecoveryStage::kReady,
      .accounts_loaded = exported.accounts.size(),
      .symbols_recovered = symbols.size(),
      .cursor = runtime_.RecoveryCursor(),
      .message = {},
  };
}

}  // namespace tradebridge
