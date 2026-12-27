#include "margin/clearing_auditor.h"

#include <algorithm>

namespace margin {
namespace {

// Saturating checked Int128 addition: returns false and clamps to the nearest
// representable bound instead of invoking signed-overflow UB.
[[nodiscard]] bool CheckedAdd(Int128 a, Int128 b, Int128& out) noexcept {
  if (b > 0 && a > kInt128Max - b) {
    out = kInt128Max;
    return false;
  }
  if (b < 0 && a < kInt128Min - b) {
    out = kInt128Min;
    return false;
  }
  out = a + b;
  return true;
}

// Saturating checked Int128 subtraction (a - b).
[[nodiscard]] bool CheckedSub(Int128 a, Int128 b, Int128& out) noexcept {
  if (b < 0 && a > kInt128Max + b) {
    out = kInt128Max;
    return false;
  }
  if (b > 0 && a < kInt128Min + b) {
    out = kInt128Min;
    return false;
  }
  out = a - b;
  return true;
}

void Accumulate(Int128 value, Int128& sum, bool& overflow) noexcept {
  if (!CheckedAdd(sum, value, sum)) {
    overflow = true;
  }
}

}  // namespace

CashAuditResult ClearingAuditor::AuditCash(
    const AccountCashLedger& cash_ledger, const PositionLedger& position_ledger,
    const InsuranceFund& insurance_fund) noexcept {
  CashAuditResult result;
  bool overflow = false;

  Int128 wallet_sum = 0;
  for (const auto& entry : cash_ledger.Accounts()) {
    Accumulate(static_cast<Int128>(entry.second), wallet_sum, overflow);
  }
  result.sum_wallet_balances = wallet_sum;

  Int128 isolated_sum = 0;
  for (const auto& entry : position_ledger.Positions()) {
    Accumulate(static_cast<Int128>(entry.second.isolated_margin), isolated_sum,
               overflow);
  }
  result.sum_isolated_margins = isolated_sum;

  result.insurance_wallet_balance =
      static_cast<Int128>(insurance_fund.wallet_balance());
  result.fee_pool = static_cast<Int128>(cash_ledger.fee_pool());
  result.interest_pool = static_cast<Int128>(cash_ledger.interest_pool());
  result.dust_pool = static_cast<Int128>(cash_ledger.dust_pool());
  result.total_deposits = cash_ledger.total_deposits();
  result.total_withdrawals = cash_ledger.total_withdrawals();

  Int128 lhs = 0;
  Accumulate(result.sum_wallet_balances, lhs, overflow);
  Accumulate(result.sum_isolated_margins, lhs, overflow);
  Accumulate(result.insurance_wallet_balance, lhs, overflow);
  Accumulate(result.fee_pool, lhs, overflow);
  Accumulate(result.interest_pool, lhs, overflow);
  Accumulate(result.dust_pool, lhs, overflow);
  result.lhs = lhs;

  Int128 rhs = 0;
  if (!CheckedSub(result.total_deposits, result.total_withdrawals, rhs)) {
    overflow = true;
  }
  result.rhs = rhs;

  Int128 delta = 0;
  if (!CheckedSub(result.lhs, result.rhs, delta)) {
    overflow = true;
  }
  result.delta = delta;

  result.overflow = overflow;
  result.ok = !overflow && delta == 0;
  return result;
}

std::vector<SymbolPositionAudit> ClearingAuditor::AuditPositions(
    const PositionLedger& position_ledger, const InsuranceFund& insurance_fund,
    const std::unordered_map<SymbolId, AssetClass>& asset_classes) {
  struct SymbolAgg {
    Int128 user_sum{0};
    bool overflow{false};
    bool key_mismatch{false};
  };

  std::unordered_map<SymbolId, SymbolAgg> agg;
  agg.reserve(position_ledger.Positions().size() +
              position_ledger.SymbolAccounts().size() +
              insurance_fund.positions().size());
  for (const auto& entry : position_ledger.Positions()) {
    const SymbolId key_symbol = entry.first.symbol_id;
    const SymbolId value_symbol = entry.second.symbol_id;
    SymbolAgg& bucket = agg[value_symbol];
    Accumulate(static_cast<Int128>(entry.second.signed_qty),
               bucket.user_sum, bucket.overflow);
    if (key_symbol != value_symbol) {
      agg[key_symbol].key_mismatch = true;
      bucket.key_mismatch = true;
    }
  }
  // Empty SymbolAccounts() buckets are preserved in the output and do not
  // violate §3.1 position conservation (zero users, zero insurance).
  for (const auto& entry : position_ledger.SymbolAccounts()) {
    agg.try_emplace(entry.first);
  }
  for (const auto& entry : insurance_fund.positions()) {
    agg.try_emplace(entry.first);
  }

  std::vector<SymbolId> symbols;
  symbols.reserve(agg.size());
  for (const auto& entry : agg) {
    symbols.push_back(entry.first);
  }
  std::sort(symbols.begin(), symbols.end());

  std::vector<SymbolPositionAudit> audits;
  audits.reserve(symbols.size());
  for (const SymbolId symbol_id : symbols) {
    const auto it = agg.find(symbol_id);
    SymbolPositionAudit audit;
    audit.symbol_id = symbol_id;
    const auto class_it = asset_classes.find(symbol_id);
    if (class_it != asset_classes.end()) {
      audit.asset_class = class_it->second;
    }

    audit.user_signed_qty_sum = it->second.user_sum;
    bool overflow = it->second.overflow;
    audit.insurance_signed_qty =
        static_cast<Int128>(insurance_fund.GetPositionQty(symbol_id));

    if (audit.asset_class == AssetClass::kMarginEquity) {
      audit.skipped = true;
      audit.delta = 0;
      audit.overflow = overflow;
      audit.ok = !overflow && !it->second.key_mismatch;
      audits.push_back(audit);
      continue;
    }

    Int128 delta = 0;
    if (!CheckedAdd(audit.user_signed_qty_sum, audit.insurance_signed_qty,
                    delta)) {
      overflow = true;
    }
    audit.delta = delta;
    audit.overflow = overflow;
    audit.ok = !overflow && delta == 0 && !it->second.key_mismatch;
    audits.push_back(audit);
  }
  return audits;
}

ClearingAuditReport ClearingAuditor::AuditAll(
    const AccountCashLedger& cash_ledger, const PositionLedger& position_ledger,
    const InsuranceFund& insurance_fund,
    const std::unordered_map<SymbolId, AssetClass>& asset_classes) {
  ClearingAuditReport report;
  report.cash = AuditCash(cash_ledger, position_ledger, insurance_fund);
  report.positions =
      AuditPositions(position_ledger, insurance_fund, asset_classes);
  report.ok = report.cash.ok;
  for (const SymbolPositionAudit& audit : report.positions) {
    if (!audit.ok) {
      report.ok = false;
      report.mismatched_symbols.push_back(audit.symbol_id);
    }
  }
  return report;
}

}  // namespace margin
