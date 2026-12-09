#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "omsledger/clearing/ledger_records.h"
#include "omsledger/clearing/settlement_engine.h"

namespace oms {

struct EodReconcilerOptions {
  std::uint32_t max_attempts{80};
  std::chrono::milliseconds retry_delay{100};
  std::chrono::milliseconds schedule_interval{
      std::chrono::hours{24}};
  std::function<std::string()> date_provider;
};

enum class EodStatus {
  kReconciled,
  kMismatch,
  kInvalidDate,
  kCorruptLedger,
  kStorageError,
  kRetryExhausted,
};

struct EodAccountSnapshot {
  std::int64_t available_cash{0};
  std::int64_t frozen_cash{0};
  std::int64_t total_cash{0};
};

struct EodAccountDifference {
  trading::AccountId account_id{0};
  std::int64_t expected_cash{0};
  std::int64_t actual_cash{0};
  std::int64_t expected_frozen_cash{0};
  std::int64_t actual_frozen_cash{0};
};

struct EodReport {
  std::string date;
  std::uint64_t trade_count{0};
  std::int64_t buyer_outflow{0};
  std::int64_t seller_inflow{0};
  std::int64_t maker_fee{0};
  std::int64_t taker_fee{0};
  std::uint64_t account_count{0};
  std::int64_t total_available_cash{0};
  std::int64_t total_frozen_cash{0};
  std::int64_t total_cash{0};
  std::vector<trading::TradeId> baseline_trade_ids;
  std::map<trading::AccountId, std::int64_t> baseline_cash;
  std::map<trading::AccountId, EodAccountSnapshot> accounts;
  std::vector<EodAccountDifference> differences;
};

struct EodResult {
  EodStatus status{EodStatus::kStorageError};
  std::uint32_t attempts{0};
  EodReport report;
  std::string archived_report;
  std::string message;

  [[nodiscard]] bool ok() const noexcept {
    return status == EodStatus::kReconciled;
  }
};

// 日终对账器；同一实例的手动与定时对账串行执行。
class EodReconciler {
 public:
  explicit EodReconciler(
      LedgerTransactionFactory& transaction_factory,
      EodReconcilerOptions options = {});
  ~EodReconciler();

  EodReconciler(const EodReconciler&) = delete;
  EodReconciler& operator=(const EodReconciler&) = delete;
  EodReconciler(EodReconciler&&) = delete;
  EodReconciler& operator=(EodReconciler&&) = delete;

  EodResult Reconcile(const std::string& date);
  void Start();
  void Stop();
  [[nodiscard]] bool IsRunning() const noexcept;

  static std::string TodayUtc();
  static std::string ReportKey(const std::string& date);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace oms
