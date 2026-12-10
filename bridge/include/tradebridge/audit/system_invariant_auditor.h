#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "feedhub/book/l2_order_book.h"
#include "omsledger/clearing/settlement_engine.h"
#include "trading_common/types.h"

namespace tradebridge {

struct AuditPositionSnapshot {
  trading::Qty available_qty{0};
  trading::Qty frozen_qty{0};
};

struct AuditAccountSnapshot {
  trading::AccountId account_id{0};
  std::int64_t available_cash{0};
  std::int64_t frozen_cash{0};
  std::map<trading::SymbolId, AuditPositionSnapshot> positions;
};

struct TradingRuntimeAuditSnapshot {
  std::vector<AuditAccountSnapshot> risk_accounts;
  std::map<trading::SymbolId, feedhub::L2Snapshot> feedhub_l2;
  std::map<trading::SymbolId, feedhub::L2Snapshot> matchcore_l2;
  std::map<trading::SymbolId, trading::Qty> feedhub_trade_qty;
  std::map<trading::SymbolId, trading::Qty> matchcore_trade_qty;
};

struct OmsLedgerAuditSnapshot {
  std::vector<AuditAccountSnapshot> accounts;
  std::map<trading::SymbolId, trading::Qty> trade_qty;
  std::int64_t total_fees{0};
};

struct SystemAuditInput {
  std::vector<AuditAccountSnapshot> initial_accounts;
  TradingRuntimeAuditSnapshot runtime;
  OmsLedgerAuditSnapshot ledger;
};

struct InvariantResult {
  bool passed{false};
  std::string detail;
};

struct SystemAuditReport {
  InvariantResult cash_conservation;
  InvariantResult position_conservation;
  InvariantResult l2_mirror;
  InvariantResult trade_volume;

  [[nodiscard]] bool ok() const noexcept {
    return cash_conservation.passed &&
           position_conservation.passed && l2_mirror.passed &&
           trade_volume.passed;
  }
};

// 校验资金、持仓、L2 镜像和三方成交量不变量。
class SystemInvariantAuditor {
 public:
  // 只读扫描 OMS 账户、持仓和成交记录。
  [[nodiscard]] static std::optional<OmsLedgerAuditSnapshot>
  CaptureLedger(oms::LedgerTransactionFactory& transaction_factory,
                std::string* error = nullptr);

  [[nodiscard]] static SystemAuditReport Audit(
      const SystemAuditInput& input);
};

}  // namespace tradebridge
