#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <span>
#include <string>

#include "omsledger/clearing/state_exporter.h"
#include "tradebridge/runtime/trading_runtime.h"

namespace raftpd {
class IdAllocator;
}

namespace tradebridge {

enum class RecoveryStage : std::uint8_t {
  kNone,
  kStorageHealth,
  kIdAllocation,
  kOmsState,
  kMatchState,
  kGateOpen,
  kReady,
};

enum class RecoveryStatus : std::uint8_t {
  kReady,
  kInvalidState,
  kStorageHealthFailed,
  kIdAllocationFailed,
  kOmsStateFailed,
  kMatchStateFailed,
  kGateOpenFailed,
};

struct RecoveryHealthChecks {
  std::function<bool()> raft_pd;
  std::function<bool()> kv_store;
  std::function<bool()> raft_proxy;
};

struct RecoveryResult {
  RecoveryStatus status{RecoveryStatus::kInvalidState};
  RecoveryStage failed_stage{RecoveryStage::kNone};
  std::size_t accounts_loaded{0};
  std::size_t symbols_recovered{0};
  TradingRuntimeRecoveryCursor cursor;
  std::string message;

  [[nodiscard]] bool ok() const noexcept {
    return status == RecoveryStatus::kReady;
  }
};

// 在接单闸门打开前执行存储探活、OMS 恢复、撮合恢复和启动。
class RecoveryOrchestrator {
 public:
  RecoveryOrchestrator(
      TradingRuntime& runtime,
      raftpd::IdAllocator& order_id_allocator,
      matchcore::TradeIdRangeAllocator& trade_id_allocator,
      oms::LedgerTransactionFactory& ledger_transaction_factory,
      matchcore::SnapshotBackend& match_snapshot_backend,
      RecoveryHealthChecks health_checks,
      oms::StateExportOptions state_export_options = {});

  RecoveryOrchestrator(const RecoveryOrchestrator&) = delete;
  RecoveryOrchestrator& operator=(const RecoveryOrchestrator&) = delete;

  // 只执行一次；任一阶段失败后不会打开运行时接单闸门。
  [[nodiscard]] RecoveryResult Recover(
      std::span<const trading::SymbolId> symbols);

 private:
  TradingRuntime& runtime_;
  raftpd::IdAllocator& order_id_allocator_;
  matchcore::TradeIdRangeAllocator& trade_id_allocator_;
  oms::LedgerTransactionFactory& ledger_transaction_factory_;
  matchcore::SnapshotBackend& match_snapshot_backend_;
  RecoveryHealthChecks health_checks_;
  oms::StateExportOptions state_export_options_;
  std::mutex mutex_;
  bool attempted_{false};
};

}  // namespace tradebridge
