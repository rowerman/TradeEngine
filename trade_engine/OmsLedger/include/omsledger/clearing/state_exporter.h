#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "omsledger/clearing/ledger_records.h"
#include "omsledger/clearing/settlement_engine.h"
#include "riskgate/account/account_context.h"

namespace oms {

struct StateExportOptions {
  std::uint32_t max_attempts{80};
  std::chrono::milliseconds retry_delay{100};
};

enum class StateExportStatus {
  kExported,
  kCorruptLedger,
  kInconsistentLedger,
  kStorageError,
  kRetryExhausted,
};

struct StateExportResult {
  StateExportStatus status{StateExportStatus::kStorageError};
  std::uint32_t attempts{0};
  std::vector<riskgate::AccountInitialState> accounts;
  std::string message;

  [[nodiscard]] bool ok() const noexcept {
    return status == StateExportStatus::kExported;
  }
};

// 从同一 MVCC 快照导出 RiskGate 冷启动账户状态。
class StateExporter {
 public:
  explicit StateExporter(
      LedgerTransactionFactory& transaction_factory,
      StateExportOptions options = {});

  StateExportResult Export();

 private:
  struct AttemptResult {
    StateExportStatus status{StateExportStatus::kStorageError};
    bool retryable{false};
    std::vector<riskgate::AccountInitialState> accounts;
    std::string message;
  };

  AttemptResult ExportAttempt();
  static AttemptResult ScanFailure(const LedgerScanResult& scan);
  static AttemptResult BuildAccounts(
      std::map<trading::AccountId, AccountBalanceRecord> balances,
      std::map<trading::AccountId,
               std::map<trading::SymbolId, PositionRecord>> positions,
      std::map<trading::AccountId, std::vector<OrderRecord>> orders);

  LedgerTransactionFactory& transaction_factory_;
  StateExportOptions options_;
};

}  // namespace oms
