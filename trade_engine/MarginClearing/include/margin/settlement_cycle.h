#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "margin/cash_ledger.h"
#include "margin/position_ledger.h"
#include "margin/types.h"

namespace margin {

enum class [[nodiscard]] SettlementStatus : std::uint8_t {
  kOk = 0,
  kInvalidSpec,
  kUnsupportedAssetClass,
  kMissingSettlementPrice,
  kInvalidPrice,
  kAccountNotFound,
  kInsufficientBalance,
  kOverflow,
  kInvalidTradingDay,
  kZeroSumViolation,
};

struct DailySettlementContext {
  std::uint32_t trading_day{0};  // e.g. YYYYMMDD
  const InstrumentSpec* spec{nullptr};
  Price settlement_price{0};  // 1e8 scaled; 0 missing, < 0 invalid
  AccountCashLedger* cash_ledger{nullptr};
  PositionLedger* position_ledger{nullptr};
};

struct AccountSettlementEntry {
  AccountId account_id{0};
  SymbolId symbol_id{0};
  Qty signed_qty{0};
  Amount cash_delta{0};  // T+0 mark-to-market PnL; T+1 matured net delta
                         // applied to wallet_balance (0 when nothing matured)
  Amount deferred_settlement_amount{0};  // T+1 pending net amount; 0 for T+0
  Price old_entry_price{0};
  Price new_entry_price{0};  // equal to settlement_price for T+0; unchanged T+1
};

struct SettlementResult {
  SettlementStatus status{SettlementStatus::kOk};
  SettlementCycleType cycle_type{SettlementCycleType::kTPlusZero};
  std::uint32_t trading_day{0};
  SymbolId symbol_id{0};
  std::size_t settled_positions{0};
  Int128 total_cash_settled{0};
  Int128 dust_residual{0};
  std::vector<AccountSettlementEntry> entries;
};

class ISettlementCycle {
 public:
  virtual ~ISettlementCycle() = default;

  [[nodiscard]] virtual SettlementCycleType Type() const noexcept = 0;
  [[nodiscard]] virtual bool SupportsAssetClass(
      AssetClass asset_class) const noexcept = 0;
  [[nodiscard]] virtual SettlementResult EndOfDaySettle(
      const DailySettlementContext& ctx) = 0;
};

// Debt-free daily mark-to-market for linear futures and perpetuals.
// Every active position on spec->symbol_id is marked to settlement_price:
//   cash_delta = floor(signed_qty * (settlement_price - entry_price)
//                      * contract_multiplier / kClearingScale)
// Deltas are settled against wallet_balance only; isolated_margin is never
// mutated here (isolated collateral adjustments belong to the margin and
// liquidation layer). The symbol's positions must net to zero signed qty;
// otherwise the settlement is rejected with kZeroSumViolation without
// mutating any ledger, so dust_pool strictly holds rounding residuals and
// never unhedged directional PnL. The sum of all user deltas is
// credited/debited against dust_pool so §3.1 cash conservation holds exactly.
// Settlement is atomic: on any validation or cash-ledger failure no balance,
// position, or entry price is mutated.
class TPlusZeroSettlementCycle final : public ISettlementCycle {
 public:
  [[nodiscard]] SettlementCycleType Type() const noexcept override;
  [[nodiscard]] bool SupportsAssetClass(
      AssetClass asset_class) const noexcept override;
  [[nodiscard]] SettlementResult EndOfDaySettle(
      const DailySettlementContext& ctx) override;
};

struct PendingSettlement {
  AccountId account_id{0};
  SymbolId symbol_id{0};
  Amount amount{0};
  std::uint32_t trade_day{0};
  std::uint32_t settle_day{0};
};

// T+1 settlement for margin equity. EndOfDaySettle never marks positions to
// market or changes entry prices. Pending obligations with settle_day >
// trading_day are reported as deferred amounts; matured obligations
// (settle_day <= trading_day) for spec->symbol_id are applied as a balanced
// batch with dust_delta == 0 so §3.1 cash conservation holds exactly.
// Balance is enforced per settle_day: each matured settle_day batch must net
// to zero on its own across accounts, otherwise it is rejected with
// kInvalidSpec and all state is left untouched. Entries cover the union of
// accounts with open positions, matured obligations, and deferred obligations
// for the symbol; accounts whose position was closed appear with signed_qty
// and entry prices of zero.
class TPlusOneSettlementCycle final : public ISettlementCycle {
 public:
  [[nodiscard]] SettlementCycleType Type() const noexcept override;
  [[nodiscard]] bool SupportsAssetClass(
      AssetClass asset_class) const noexcept override;

  // Records a T+1 obligation keyed by (account_id, symbol_id). Precondition:
  // symbol_id must be non-zero and match the spec symbol_id passed to
  // EndOfDaySettle; obligations are only reported or settled for that symbol.
  [[nodiscard]] SettlementStatus RecordPendingSettlement(
      std::uint32_t trade_day, std::uint32_t settle_day, AccountId account_id,
      SymbolId symbol_id, Amount amount);

  [[nodiscard]] SettlementResult EndOfDaySettle(
      const DailySettlementContext& ctx) override;

  [[nodiscard]] std::size_t pending_count() const noexcept {
    return pending_.size();
  }

  // Sums all pending obligations for (account_id, symbol_id), saturating at
  // Amount min/max if the Int128 sum does not fit in Amount. symbol_id is the
  // same non-zero symbol precondition as RecordPendingSettlement.
  [[nodiscard]] Amount PendingAmount(AccountId account_id,
                                     SymbolId symbol_id) const noexcept;

  [[nodiscard]] const std::vector<PendingSettlement>& pending() const noexcept {
    return pending_;
  }

 private:
  std::vector<PendingSettlement> pending_;
};

[[nodiscard]] std::unique_ptr<ISettlementCycle> CreateSettlementCycle(
    AssetClass asset_class);

}  // namespace margin
