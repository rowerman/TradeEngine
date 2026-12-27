#include "margin/position_ledger.h"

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

// Returns |qty| in Int128 without ever negating a Qty in 64-bit arithmetic,
// so INT64_MIN is safe.
[[nodiscard]] Int128 MagnitudeAsInt128(Qty qty) noexcept {
  return qty < 0 ? -static_cast<Int128>(qty) : static_cast<Int128>(qty);
}

// Computes realized PnL for closing closed_abs (positive) units of a position
// at fill_price, flooring toward -infinity. Returns false on overflow.
[[nodiscard]] bool ComputeRealizedPnl(Qty old_qty, Int128 closed_abs,
                                      Price old_entry, Price fill_price,
                                      Amount contract_multiplier,
                                      Amount& pnl_out) noexcept {
  const Int128 price_diff =
      static_cast<Int128>(fill_price) - static_cast<Int128>(old_entry);
  const Int128 signed_closed = old_qty > 0 ? closed_abs : -closed_abs;
  Int128 scaled = 0;
  if (!CheckedMul128(signed_closed,
                     static_cast<Int128>(contract_multiplier), scaled)) {
    return false;
  }
  Int128 product = 0;
  if (!CheckedMul128(scaled, price_diff, product)) {
    return false;
  }
  const Int128 pnl = DivRoundDown(product, static_cast<Int128>(kClearingScale));
  return CheckedNarrowToInt64(pnl, pnl_out);
}

}  // namespace

FillResult PositionLedger::ApplyFill(AccountId account_id, SymbolId symbol_id,
                                     Qty fill_qty, Price fill_price,
                                     Amount contract_multiplier,
                                     MarginMode margin_mode) {
  FillResult result;
  if (fill_qty == 0) {
    result.status = PositionStatus::kInvalidQty;
    return result;
  }
  if (fill_price <= 0) {
    result.status = PositionStatus::kInvalidPrice;
    return result;
  }
  if (contract_multiplier <= 0) {
    result.status = PositionStatus::kInvalidMultiplier;
    return result;
  }
  if (margin_mode != MarginMode::kIsolated &&
      margin_mode != MarginMode::kCross) {
    result.status = PositionStatus::kModeMismatch;
    return result;
  }

  const PositionKey key{account_id, symbol_id};
  const auto it = positions_.find(key);
  if (it != positions_.end() && it->second.margin_mode != margin_mode) {
    result.status = PositionStatus::kModeMismatch;
    return result;
  }

  const Int128 fill_abs = MagnitudeAsInt128(fill_qty);

  if (it == positions_.end()) {
    Qty opened_abs = 0;
    if (!CheckedNarrowToInt64(fill_abs, opened_abs)) {
      result.status = PositionStatus::kOverflow;
      return result;
    }
    Position position;
    position.account_id = account_id;
    position.symbol_id = symbol_id;
    position.margin_mode = margin_mode;
    position.signed_qty = fill_qty;
    position.entry_price = fill_price;

    auto [pos_it, inserted] = positions_.try_emplace(key, position);
    (void)inserted;
    bool created_symbol_bucket = false;
    auto symbol_bucket_it = symbol_accounts_.end();
    bool symbol_indexed = false;
    bool created_account_bucket = false;
    auto account_bucket_it = account_symbols_.end();
    try {
      symbol_bucket_it = symbol_accounts_.find(symbol_id);
      if (symbol_bucket_it == symbol_accounts_.end()) {
        symbol_bucket_it = symbol_accounts_.try_emplace(symbol_id).first;
        created_symbol_bucket = true;
      }
      symbol_bucket_it->second.insert(account_id);
      symbol_indexed = true;

      account_bucket_it = account_symbols_.find(account_id);
      if (account_bucket_it == account_symbols_.end()) {
        account_bucket_it = account_symbols_.try_emplace(account_id).first;
        created_account_bucket = true;
      }
      account_bucket_it->second.insert(symbol_id);
    } catch (...) {
      if (created_account_bucket) {
        account_symbols_.erase(account_bucket_it);
      }
      if (symbol_indexed) {
        symbol_bucket_it->second.erase(account_id);
      }
      if (created_symbol_bucket) {
        symbol_accounts_.erase(symbol_bucket_it);
      }
      positions_.erase(pos_it);
      throw;
    }
    result.opened_abs_qty = opened_abs;
    return result;
  }

  const Position& old = it->second;
  const Qty old_qty = old.signed_qty;
  const bool same_direction = (old_qty > 0) == (fill_qty > 0);

  if (same_direction) {
    Int128 new_qty_128 = 0;
    if (!CheckedAddInt128(static_cast<Int128>(old_qty),
                          static_cast<Int128>(fill_qty), new_qty_128)) {
      result.status = PositionStatus::kOverflow;
      return result;
    }
    Qty new_qty = 0;
    if (!CheckedNarrowToInt64(new_qty_128, new_qty)) {
      result.status = PositionStatus::kOverflow;
      return result;
    }

    const Int128 old_abs = MagnitudeAsInt128(old_qty);
    Int128 old_notional = 0;
    if (!CheckedMul128(old_abs, static_cast<Int128>(old.entry_price),
                       old_notional)) {
      result.status = PositionStatus::kOverflow;
      return result;
    }
    Int128 fill_notional = 0;
    if (!CheckedMul128(fill_abs, static_cast<Int128>(fill_price),
                       fill_notional)) {
      result.status = PositionStatus::kOverflow;
      return result;
    }
    Int128 numerator = 0;
    if (!CheckedAddInt128(old_notional, fill_notional, numerator)) {
      result.status = PositionStatus::kOverflow;
      return result;
    }
    Int128 denom = 0;
    if (!CheckedAddInt128(old_abs, fill_abs, denom)) {
      result.status = PositionStatus::kOverflow;
      return result;
    }

    // Longs round the average cost up, shorts round it down (lower short
    // basis), both conservative.
    const Int128 weighted =
        old_qty > 0 ? DivRoundUp(numerator, denom)
                    : DivRoundDown(numerator, denom);
    Price new_entry = 0;
    if (!CheckedNarrowToInt64(weighted, new_entry)) {
      result.status = PositionStatus::kOverflow;
      return result;
    }
    Qty opened_abs = 0;
    if (!CheckedNarrowToInt64(fill_abs, opened_abs)) {
      result.status = PositionStatus::kOverflow;
      return result;
    }

    it->second.signed_qty = new_qty;
    it->second.entry_price = new_entry;
    result.opened_abs_qty = opened_abs;
    return result;
  }

  const Int128 old_abs = MagnitudeAsInt128(old_qty);
  const bool is_reverse_split = fill_abs > old_abs;
  const Int128 closed_abs = is_reverse_split ? old_abs : fill_abs;
  Qty closed_abs_qty = 0;
  if (!CheckedNarrowToInt64(closed_abs, closed_abs_qty)) {
    result.status = PositionStatus::kOverflow;
    return result;
  }

  Amount realized_pnl = 0;
  if (!ComputeRealizedPnl(old_qty, closed_abs, old.entry_price, fill_price,
                          contract_multiplier, realized_pnl)) {
    result.status = PositionStatus::kOverflow;
    return result;
  }

  Int128 remaining_128 = 0;
  if (!CheckedAddInt128(static_cast<Int128>(old_qty),
                        static_cast<Int128>(fill_qty), remaining_128)) {
    result.status = PositionStatus::kOverflow;
    return result;
  }
  Qty remaining = 0;
  if (!CheckedNarrowToInt64(remaining_128, remaining)) {
    result.status = PositionStatus::kOverflow;
    return result;
  }

  if (!is_reverse_split && remaining == 0) {
    result.released_isolated_margin = it->second.isolated_margin;
    positions_.erase(it);
    const auto bucket_it = symbol_accounts_.find(symbol_id);
    if (bucket_it != symbol_accounts_.end()) {
      bucket_it->second.erase(account_id);
      if (bucket_it->second.empty()) {
        symbol_accounts_.erase(bucket_it);
      }
    }
    const auto account_bucket_it = account_symbols_.find(account_id);
    if (account_bucket_it != account_symbols_.end()) {
      account_bucket_it->second.erase(symbol_id);
      if (account_bucket_it->second.empty()) {
        account_symbols_.erase(account_bucket_it);
      }
    }
    result.closed_abs_qty = closed_abs_qty;
    result.realized_pnl = realized_pnl;
    result.position_closed = true;
    return result;
  }

  if (!is_reverse_split) {
    it->second.signed_qty = remaining;
    result.closed_abs_qty = closed_abs_qty;
    result.realized_pnl = realized_pnl;
    return result;
  }

  const Int128 new_abs = MagnitudeAsInt128(remaining);
  Qty opened_abs = 0;
  if (!CheckedNarrowToInt64(new_abs, opened_abs)) {
    result.status = PositionStatus::kOverflow;
    return result;
  }
  // Old leg is settled; new leg opens at fill_price. isolated_margin is
  // preserved since this ledger never moves cash.
  it->second.signed_qty = remaining;
  it->second.entry_price = fill_price;
  result.closed_abs_qty = closed_abs_qty;
  result.opened_abs_qty = opened_abs;
  result.realized_pnl = realized_pnl;
  result.reversed = true;
  return result;
}

const Position* PositionLedger::FindPosition(
    AccountId account_id, SymbolId symbol_id) const noexcept {
  const auto it = positions_.find(PositionKey{account_id, symbol_id});
  return it == positions_.end() ? nullptr : &it->second;
}

const std::unordered_set<AccountId>& PositionLedger::AffectedAccounts(
    SymbolId symbol_id) const noexcept {
  static const std::unordered_set<AccountId> kEmpty;
  const auto it = symbol_accounts_.find(symbol_id);
  return it == symbol_accounts_.end() ? kEmpty : it->second;
}

const std::unordered_set<SymbolId>& PositionLedger::AccountSymbols(
    AccountId account_id) const noexcept {
  static const std::unordered_set<SymbolId> kEmpty;
  const auto it = account_symbols_.find(account_id);
  return it == account_symbols_.end() ? kEmpty : it->second;
}

Int128 PositionLedger::SumSignedQty(SymbolId symbol_id) const noexcept {
  Int128 total = 0;
  for (const AccountId account_id : AffectedAccounts(symbol_id)) {
    const auto it = positions_.find(PositionKey{account_id, symbol_id});
    if (it != positions_.end()) {
      total += static_cast<Int128>(it->second.signed_qty);
    }
  }
  return total;
}

Int128 PositionLedger::SumIsolatedMargins() const noexcept {
  Int128 total = 0;
  for (const auto& entry : positions_) {
    total += static_cast<Int128>(entry.second.isolated_margin);
  }
  return total;
}

bool PositionLedger::SetIsolatedMargin(AccountId account_id,
                                       SymbolId symbol_id,
                                       Amount isolated_margin) noexcept {
  if (isolated_margin < 0) {
    return false;
  }
  const auto it = positions_.find(PositionKey{account_id, symbol_id});
  if (it == positions_.end() ||
      it->second.margin_mode != MarginMode::kIsolated) {
    return false;
  }
  it->second.isolated_margin = isolated_margin;
  return true;
}

bool PositionLedger::SetEntryPrice(AccountId account_id, SymbolId symbol_id,
                                   Price entry_price) noexcept {
  if (entry_price <= 0) {
    return false;
  }
  const auto it = positions_.find(PositionKey{account_id, symbol_id});
  if (it == positions_.end()) {
    return false;
  }
  it->second.entry_price = entry_price;
  return true;
}

}  // namespace margin
