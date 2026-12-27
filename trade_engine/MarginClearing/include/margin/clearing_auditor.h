#pragma once

#include <unordered_map>
#include <vector>

#include "margin/cash_ledger.h"
#include "margin/insurance_adl.h"
#include "margin/position_ledger.h"
#include "margin/types.h"

namespace margin {

struct CashAuditResult {
  bool ok{true};
  Int128 sum_wallet_balances{0};
  Int128 sum_isolated_margins{0};
  Int128 insurance_wallet_balance{0};
  Int128 fee_pool{0};
  Int128 interest_pool{0};
  Int128 dust_pool{0};
  Int128 total_deposits{0};
  Int128 total_withdrawals{0};
  Int128 lhs{0};
  Int128 rhs{0};
  Int128 delta{0};
  bool overflow{false};
};

struct SymbolPositionAudit {
  SymbolId symbol_id{0};
  AssetClass asset_class{AssetClass::kPerpetual};
  bool skipped{false};
  bool ok{true};
  bool overflow{false};
  Int128 user_signed_qty_sum{0};
  Int128 insurance_signed_qty{0};
  Int128 delta{0};
};

struct ClearingAuditReport {
  bool ok{true};
  CashAuditResult cash;
  std::vector<SymbolPositionAudit> positions;
  std::vector<SymbolId> mismatched_symbols;

  [[nodiscard]] bool HasMismatch() const noexcept { return !ok; }
};

// Verifies the §3.1 unified conservation equations with exact Int128
// arithmetic and no floating point:
//   sum(wallet_balance) + sum(isolated_margins) + insurance_wallet_balance
//     + fee_pool + interest_pool + dust_pool
//     == total_deposits - total_withdrawals
//   sum(users.signed_qty) + insurance_fund.signed_qty == 0
// The position equation is enforced for derivatives (kPerpetual, kFutures) and
// skipped for kMarginEquity spot/margin mode.
class ClearingAuditor {
 public:
  [[nodiscard]] static CashAuditResult AuditCash(
      const AccountCashLedger& cash_ledger,
      const PositionLedger& position_ledger,
      const InsuranceFund& insurance_fund) noexcept;

  [[nodiscard]] static std::vector<SymbolPositionAudit> AuditPositions(
      const PositionLedger& position_ledger,
      const InsuranceFund& insurance_fund,
      const std::unordered_map<SymbolId, AssetClass>& asset_classes = {});

  [[nodiscard]] static ClearingAuditReport AuditAll(
      const AccountCashLedger& cash_ledger,
      const PositionLedger& position_ledger,
      const InsuranceFund& insurance_fund,
      const std::unordered_map<SymbolId, AssetClass>& asset_classes = {});
};

}  // namespace margin
