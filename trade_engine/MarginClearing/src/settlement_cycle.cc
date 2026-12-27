#include "margin/settlement_cycle.h"

#include <algorithm>
#include <limits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "margin/fixed_math.h"

namespace margin {
namespace {

[[nodiscard]] bool CheckedAddInt128(Int128 a, Int128 b, Int128& out) noexcept {
  if (b > 0 && a > kInt128Max - b) {
    return false;
  }
  if (b < 0 && a < kInt128Min - b) {
    return false;
  }
  out = a + b;
  return true;
}

[[nodiscard]] SettlementStatus MapLedgerStatus(LedgerStatus status) noexcept {
  switch (status) {
    case LedgerStatus::kOk:
      return SettlementStatus::kOk;
    case LedgerStatus::kInvalidAmount:
      return SettlementStatus::kInvalidSpec;
    case LedgerStatus::kAccountNotFound:
      return SettlementStatus::kAccountNotFound;
    case LedgerStatus::kInsufficientBalance:
      return SettlementStatus::kInsufficientBalance;
    case LedgerStatus::kOverflow:
      return SettlementStatus::kOverflow;
    case LedgerStatus::kInvalidFeeRate:
      return SettlementStatus::kInvalidSpec;
    case LedgerStatus::kDuplicateId:
      return SettlementStatus::kOverflow;
  }
  return SettlementStatus::kOverflow;
}

[[nodiscard]] SettlementStatus ValidateSettlementContext(
    const DailySettlementContext& ctx,
    SettlementCycleType expected_cycle) noexcept {
  if (ctx.spec == nullptr) {
    return SettlementStatus::kInvalidSpec;
  }
  if (!ctx.spec->IsValid() || ctx.spec->settlement_cycle != expected_cycle) {
    return SettlementStatus::kInvalidSpec;
  }
  if (ctx.cash_ledger == nullptr || ctx.position_ledger == nullptr) {
    return SettlementStatus::kInvalidSpec;
  }
  if (ctx.trading_day == 0) {
    return SettlementStatus::kInvalidTradingDay;
  }
  if (ctx.settlement_price == 0) {
    return SettlementStatus::kMissingSettlementPrice;
  }
  if (ctx.settlement_price < 0) {
    return SettlementStatus::kInvalidPrice;
  }
  return SettlementStatus::kOk;
}

}  // namespace

SettlementCycleType TPlusZeroSettlementCycle::Type() const noexcept {
  return SettlementCycleType::kTPlusZero;
}

bool TPlusZeroSettlementCycle::SupportsAssetClass(
    AssetClass asset_class) const noexcept {
  return asset_class == AssetClass::kPerpetual ||
         asset_class == AssetClass::kFutures;
}

SettlementResult TPlusZeroSettlementCycle::EndOfDaySettle(
    const DailySettlementContext& ctx) {
  SettlementResult result;
  result.cycle_type = Type();
  result.trading_day = ctx.trading_day;
  if (ctx.spec == nullptr) {
    result.status = SettlementStatus::kInvalidSpec;
    return result;
  }
  if (!SupportsAssetClass(ctx.spec->asset_class)) {
    result.status = SettlementStatus::kUnsupportedAssetClass;
    return result;
  }
  const SettlementStatus validation = ValidateSettlementContext(
      ctx, SettlementCycleType::kTPlusZero);
  if (validation != SettlementStatus::kOk) {
    result.status = validation;
    return result;
  }

  const InstrumentSpec& spec = *ctx.spec;
  result.symbol_id = spec.symbol_id;

  const auto& affected = ctx.position_ledger->AffectedAccounts(spec.symbol_id);
  if (affected.empty()) {
    return result;
  }
  if (ctx.position_ledger->SumSignedQty(spec.symbol_id) != 0) {
    result.status = SettlementStatus::kZeroSumViolation;
    return result;
  }

  std::vector<AccountId> accounts(affected.begin(), affected.end());
  std::sort(accounts.begin(), accounts.end());

  std::vector<std::pair<AccountId, Amount>> deltas;
  deltas.reserve(accounts.size());
  std::vector<AccountSettlementEntry> entries;
  entries.reserve(accounts.size());
  const Int128 settlement_price =
      static_cast<Int128>(ctx.settlement_price);
  const Int128 multiplier = static_cast<Int128>(spec.contract_multiplier);
  Int128 total_user_delta = 0;

  for (const AccountId account_id : accounts) {
    const Position* position =
        ctx.position_ledger->FindPosition(account_id, spec.symbol_id);
    if (position == nullptr) {
      continue;
    }
    const Int128 price_diff =
        settlement_price - static_cast<Int128>(position->entry_price);
    Int128 product = 0;
    if (!CheckedMul128(static_cast<Int128>(position->signed_qty), price_diff,
                       product) ||
        !CheckedMul128(product, multiplier, product)) {
      result.status = SettlementStatus::kOverflow;
      return result;
    }
    const Int128 delta_128 =
        DivRoundDown(product, static_cast<Int128>(kClearingScale));
    Amount delta = 0;
    if (!CheckedNarrowToInt64(delta_128, delta)) {
      result.status = SettlementStatus::kOverflow;
      return result;
    }
    total_user_delta += static_cast<Int128>(delta);
    deltas.emplace_back(account_id, delta);
    entries.push_back(AccountSettlementEntry{
        account_id, spec.symbol_id, position->signed_qty, delta, 0,
        position->entry_price, ctx.settlement_price});
  }

  if (deltas.empty()) {
    return result;
  }
  if (total_user_delta == kInt128Min) {
    result.status = SettlementStatus::kOverflow;
    return result;
  }
  const Int128 dust_residual_128 = -total_user_delta;
  Amount dust_delta = 0;
  if (!CheckedNarrowToInt64(dust_residual_128, dust_delta)) {
    result.status = SettlementStatus::kOverflow;
    return result;
  }

  const LedgerStatus ledger_status =
      ctx.cash_ledger->ApplyFundingBatch(deltas, dust_delta);
  if (ledger_status != LedgerStatus::kOk) {
    result.status = MapLedgerStatus(ledger_status);
    return result;
  }

  // Unreachable failure: every entry came from FindPosition above, and
  // settlement_price > 0 was validated before any mutation.
  for (const AccountSettlementEntry& entry : entries) {
    (void)ctx.position_ledger->SetEntryPrice(entry.account_id, spec.symbol_id,
                                             ctx.settlement_price);
  }

  result.settled_positions = entries.size();
  result.total_cash_settled = total_user_delta;
  result.dust_residual = dust_residual_128;
  result.entries = std::move(entries);
  return result;
}

SettlementCycleType TPlusOneSettlementCycle::Type() const noexcept {
  return SettlementCycleType::kTPlusOne;
}

bool TPlusOneSettlementCycle::SupportsAssetClass(
    AssetClass asset_class) const noexcept {
  return asset_class == AssetClass::kMarginEquity;
}

SettlementStatus TPlusOneSettlementCycle::RecordPendingSettlement(
    std::uint32_t trade_day, std::uint32_t settle_day, AccountId account_id,
    SymbolId symbol_id, Amount amount) {
  if (trade_day == 0 || settle_day <= trade_day) {
    return SettlementStatus::kInvalidTradingDay;
  }
  pending_.push_back(
      PendingSettlement{account_id, symbol_id, amount, trade_day, settle_day});
  return SettlementStatus::kOk;
}

Amount TPlusOneSettlementCycle::PendingAmount(
    AccountId account_id, SymbolId symbol_id) const noexcept {
  Int128 total = 0;
  for (const PendingSettlement& pending : pending_) {
    if (pending.account_id == account_id &&
        pending.symbol_id == symbol_id) {
      total += static_cast<Int128>(pending.amount);
    }
  }
  Amount narrowed = 0;
  if (!CheckedNarrowToInt64(total, narrowed)) {
    return total < 0 ? std::numeric_limits<Amount>::min()
                     : std::numeric_limits<Amount>::max();
  }
  return narrowed;
}

SettlementResult TPlusOneSettlementCycle::EndOfDaySettle(
    const DailySettlementContext& ctx) {
  SettlementResult result;
  result.cycle_type = Type();
  result.trading_day = ctx.trading_day;
  if (ctx.spec == nullptr) {
    result.status = SettlementStatus::kInvalidSpec;
    return result;
  }
  if (!SupportsAssetClass(ctx.spec->asset_class)) {
    result.status = SettlementStatus::kUnsupportedAssetClass;
    return result;
  }
  const SettlementStatus validation = ValidateSettlementContext(
      ctx, SettlementCycleType::kTPlusOne);
  if (validation != SettlementStatus::kOk) {
    result.status = validation;
    return result;
  }

  const InstrumentSpec& spec = *ctx.spec;
  result.symbol_id = spec.symbol_id;

  std::unordered_map<std::uint32_t, Int128> matured_by_day;
  std::unordered_map<AccountId, Int128> matured_by_account;
  std::unordered_map<AccountId, Int128> deferred_by_account;
  for (const PendingSettlement& pending : pending_) {
    if (pending.symbol_id != spec.symbol_id) {
      continue;
    }
    if (pending.settle_day <= ctx.trading_day) {
      Int128& day_total = matured_by_day[pending.settle_day];
      if (!CheckedAddInt128(day_total, pending.amount, day_total)) {
        result.status = SettlementStatus::kOverflow;
        return result;
      }
      Int128& account_total = matured_by_account[pending.account_id];
      if (!CheckedAddInt128(account_total, pending.amount, account_total)) {
        result.status = SettlementStatus::kOverflow;
        return result;
      }
    } else {
      Int128& account_total = deferred_by_account[pending.account_id];
      if (!CheckedAddInt128(account_total, pending.amount, account_total)) {
        result.status = SettlementStatus::kOverflow;
        return result;
      }
    }
  }
  for (const auto& [settle_day, day_total] : matured_by_day) {
    (void)settle_day;
    if (day_total != 0) {
      result.status = SettlementStatus::kInvalidSpec;
      return result;
    }
  }

  const auto& affected = ctx.position_ledger->AffectedAccounts(spec.symbol_id);
  std::vector<AccountId> accounts;
  accounts.reserve(affected.size() + deferred_by_account.size() +
                   matured_by_account.size());
  accounts.insert(accounts.end(), affected.begin(), affected.end());
  for (const auto& [account_id, amount] : deferred_by_account) {
    (void)amount;
    accounts.push_back(account_id);
  }
  for (const auto& [account_id, amount] : matured_by_account) {
    (void)amount;
    accounts.push_back(account_id);
  }
  std::sort(accounts.begin(), accounts.end());
  accounts.erase(std::unique(accounts.begin(), accounts.end()),
                 accounts.end());

  std::vector<std::pair<AccountId, Amount>> matured_deltas;
  matured_deltas.reserve(matured_by_account.size());
  std::vector<AccountSettlementEntry> entries;
  entries.reserve(accounts.size());
  for (const AccountId account_id : accounts) {
    Int128 matured = 0;
    if (const auto it = matured_by_account.find(account_id);
        it != matured_by_account.end()) {
      matured = it->second;
    }
    Amount cash_delta = 0;
    if (!CheckedNarrowToInt64(matured, cash_delta)) {
      result.status = SettlementStatus::kOverflow;
      return result;
    }
    Int128 deferred = 0;
    if (const auto it = deferred_by_account.find(account_id);
        it != deferred_by_account.end()) {
      deferred = it->second;
    }
    Amount deferred_amount = 0;
    if (!CheckedNarrowToInt64(deferred, deferred_amount)) {
      result.status = SettlementStatus::kOverflow;
      return result;
    }
    if (matured != 0) {
      matured_deltas.emplace_back(account_id, cash_delta);
    }

    const Position* position =
        ctx.position_ledger->FindPosition(account_id, spec.symbol_id);
    const Qty signed_qty = position != nullptr ? position->signed_qty : 0;
    const Price entry_price =
        position != nullptr ? position->entry_price : 0;
    entries.push_back(AccountSettlementEntry{
        account_id, spec.symbol_id, signed_qty, cash_delta, deferred_amount,
        entry_price, entry_price});
  }

  if (!matured_deltas.empty()) {
    const LedgerStatus ledger_status =
        ctx.cash_ledger->ApplyFundingBatch(matured_deltas, 0);
    if (ledger_status != LedgerStatus::kOk) {
      result.status = MapLedgerStatus(ledger_status);
      return result;
    }
  }
  if (!matured_by_day.empty()) {
    pending_.erase(
        std::remove_if(pending_.begin(), pending_.end(),
                       [&spec, &ctx](const PendingSettlement& pending) {
                         return pending.symbol_id == spec.symbol_id &&
                                pending.settle_day <= ctx.trading_day;
                       }),
        pending_.end());
  }

  result.settled_positions = entries.size();
  result.total_cash_settled = 0;
  result.dust_residual = 0;
  result.entries = std::move(entries);
  return result;
}

std::unique_ptr<ISettlementCycle> CreateSettlementCycle(
    AssetClass asset_class) {
  switch (asset_class) {
    case AssetClass::kPerpetual:
    case AssetClass::kFutures:
      return std::make_unique<TPlusZeroSettlementCycle>();
    case AssetClass::kMarginEquity:
      return std::make_unique<TPlusOneSettlementCycle>();
  }
  return nullptr;
}

}  // namespace margin
