#pragma once

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>

#include "margin/types.h"

namespace margin {

enum class [[nodiscard]] PositionStatus : std::uint8_t {
  kOk = 0,
  kInvalidQty,
  kInvalidPrice,
  kInvalidMultiplier,
  kOverflow,
  kModeMismatch,
};

struct PositionKey {
  AccountId account_id{0};
  SymbolId symbol_id{0};
  bool operator==(const PositionKey& other) const noexcept = default;
};

struct PositionKeyHash {
  [[nodiscard]] std::size_t operator()(const PositionKey& key) const noexcept {
    // SplitMix64 finalizer on both fields, then XOR with a rotated mix of the
    // symbol so the two components occupy independent bit ranges.
    auto mix = [](std::uint64_t z) noexcept {
      z += 0x9e3779b97f4a7c15ULL;
      z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
      z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
      return z ^ (z >> 31);
    };
    const std::uint64_t account_hash = mix(key.account_id);
    std::uint64_t symbol_hash =
        mix(static_cast<std::uint64_t>(key.symbol_id) ^ 0x517cc1b727220a95ULL);
    symbol_hash = (symbol_hash << 32) | (symbol_hash >> 32);
    return static_cast<std::size_t>(account_hash ^ symbol_hash);
  }
};

struct Position {
  AccountId account_id{0};
  SymbolId symbol_id{0};
  MarginMode margin_mode{MarginMode::kCross};
  Qty signed_qty{0};          // >0 long, <0 short
  Price entry_price{0};       // 1e8 scaled weighted average entry price
  Amount isolated_margin{0};  // 1e8 scaled, strictly separate from
                              // wallet_balance
};

struct FillResult {
  PositionStatus status{PositionStatus::kOk};
  Qty closed_abs_qty{0};
  Qty opened_abs_qty{0};
  Amount realized_pnl{0};  // 1e8 scaled, conservative floor (DivRoundDown)
  Amount released_isolated_margin{0};  // populated on full close
  bool reversed{false};
  bool position_closed{false};
};

// Net-position ledger keyed by (account_id, symbol_id) with a
// symbol_id -> active account inverted index for targeted mark-to-market and
// a reverse account_id -> active symbol index for per-account scans.
//
// Fill semantics (all arithmetic uses checked Int128 math, no floating point):
// - Same direction: weighted average entry price, rounded up for longs and
//   down for shorts so cost basis is always conservative.
// - Opposite direction within existing size: linear realized PnL with
//   DivRoundDown, which floors profits down and losses further negative.
// - Opposite direction larger than existing size (reverse-split): the old leg
//   is closed at fill_price (realized PnL as above) and a new leg is opened at
//   fill_price. The existing isolated_margin is preserved because this ledger
//   does not move cash; collateral adjustments belong to the margin layer.
// - Failed calls leave positions_, symbol_accounts_, and account_symbols_
//   untouched.
class PositionLedger {
  friend class ClearingSnapshot;

 public:
  [[nodiscard]] FillResult ApplyFill(
      AccountId account_id, SymbolId symbol_id, Qty fill_qty, Price fill_price,
      Amount contract_multiplier, MarginMode margin_mode = MarginMode::kCross);

  [[nodiscard]] const Position* FindPosition(AccountId account_id,
                                             SymbolId symbol_id) const noexcept;

  // Returns the set of active accounts holding a position in symbol_id, or an
  // empty set when the symbol has no open positions.
  // The returned const reference is invalidated by mutating ApplyFill calls,
  // especially full closes that erase empty buckets.
  [[nodiscard]] const std::unordered_set<AccountId>& AffectedAccounts(
      SymbolId symbol_id) const noexcept;

  // Returns the set of active symbols held by account_id, or an empty set
  // when the account has no open positions.
  // The returned const reference is invalidated by mutating ApplyFill calls,
  // especially full closes that erase empty buckets.
  [[nodiscard]] const std::unordered_set<SymbolId>& AccountSymbols(
      AccountId account_id) const noexcept;

  [[nodiscard]] Int128 SumSignedQty(SymbolId symbol_id) const noexcept;

  [[nodiscard]] const std::unordered_map<PositionKey, Position, PositionKeyHash>&
  Positions() const noexcept {
    return positions_;
  }

  [[nodiscard]] const std::unordered_map<SymbolId, std::unordered_set<AccountId>>&
  SymbolAccounts() const noexcept {
    return symbol_accounts_;
  }

  [[nodiscard]] Int128 SumIsolatedMargins() const noexcept;

  [[nodiscard]] std::size_t position_count() const noexcept {
    return positions_.size();
  }
  [[nodiscard]] std::size_t indexed_symbol_count() const noexcept {
    return symbol_accounts_.size();
  }

  // Rejects absent positions, non-isolated positions, and negative margins.
  [[nodiscard]] bool SetIsolatedMargin(AccountId account_id,
                                       SymbolId symbol_id,
                                       Amount isolated_margin) noexcept;

  // Rejects absent positions and non-positive entry prices.
  [[nodiscard]] bool SetEntryPrice(AccountId account_id, SymbolId symbol_id,
                                   Price entry_price) noexcept;

 private:
  std::unordered_map<PositionKey, Position, PositionKeyHash> positions_;
  std::unordered_map<SymbolId, std::unordered_set<AccountId>> symbol_accounts_;
  std::unordered_map<AccountId, std::unordered_set<SymbolId>> account_symbols_;
};

}  // namespace margin
