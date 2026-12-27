#pragma once

#include <cstdint>
#include <unordered_map>
#include <vector>

#include "margin/position_ledger.h"
#include "margin/types.h"

namespace margin {

// Insurance fund backing bankrupt takeovers.
//
// Tracks the cash wallet (>= 0), cumulative injections/surplus, cumulative
// payouts, and the signed positions taken over from bankrupt accounts so the
// §3.1 position conservation equation
//   sum(users.signed_qty) + insurance_fund.signed_qty == 0
// can be checked. All arithmetic is exact Int128 with no floating point.
class InsuranceFund {
  friend class ClearingSnapshot;

 public:
  // Adds a positive injection to both wallet_balance_ and total_injected_.
  // Rejects amount <= 0 and any overflow, leaving state untouched.
  [[nodiscard]] bool Inject(Amount amount) noexcept;

  // Records liquidation surplus into the fund. Rejects amount <= 0 and any
  // overflow, leaving state untouched.
  [[nodiscard]] bool AbsorbSurplus(Amount amount) noexcept;

  // Covers up to deficit from the wallet.
  // - deficit < 0: returns false, leaves state and outputs unchanged.
  // - deficit == 0: sets both outputs to 0 and returns true.
  // - deficit > 0: covered_out = min(deficit, wallet_balance_),
  //   uncovered_out = deficit - covered_out, wallet is debited and
  //   total_payout_ is credited.
  [[nodiscard]] bool CoverDeficit(Amount deficit, Amount& covered_out,
                                  Amount& uncovered_out) noexcept;

  // Adds delta_qty to the per-symbol taken-over position with checked int64
  // overflow. Erases the bucket when the resulting quantity is zero.
  [[nodiscard]] bool ApplyPositionDelta(SymbolId symbol_id, Qty delta_qty);

  [[nodiscard]] Qty GetPositionQty(SymbolId symbol_id) const noexcept;

  [[nodiscard]] Amount wallet_balance() const noexcept { return wallet_balance_; }
  [[nodiscard]] Int128 total_injected() const noexcept { return total_injected_; }
  [[nodiscard]] Int128 total_payout() const noexcept { return total_payout_; }
  [[nodiscard]] const std::unordered_map<SymbolId, Qty>& positions()
      const noexcept {
    return positions_;
  }
  [[nodiscard]] bool is_depleted() const noexcept { return wallet_balance_ == 0; }

 private:
  Amount wallet_balance_{0};
  Int128 total_injected_{0};
  Int128 total_payout_{0};
  std::unordered_map<SymbolId, Qty> positions_;
};

struct AdlCandidateInput {
  AccountId account_id{0};
  SymbolId symbol_id{0};
  Qty signed_qty{0};         // non-zero, opposite sign to bankrupt position
  Amount unrealized_pnl{0};  // at mark_price; only > 0 eligible for ADL
  Amount equity{0};          // denominator for pnl_pct * effective_leverage
};

struct AdlMatch {
  AccountId account_id{0};
  SymbolId symbol_id{0};
  Qty close_qty{0};           // signed fill applied to counterparty
  Qty close_abs_qty{0};       // positive units reduced
  Price settlement_price{0};  // strictly bankruptcy_price, never mark_price
  Amount score_pnl{0};
  Amount score_equity{0};
};

enum class [[nodiscard]] AdlStatus : std::uint8_t {
  kOk = 0,
  kInvalidInput,
  kInsufficientCounterparties,
  kOverflow,
};

struct AdlPlan {
  AdlStatus status{AdlStatus::kOk};
  std::vector<AdlMatch> matches;
  Qty total_matched_abs_qty{0};
  Qty remaining_abs_qty{0};
  Price settlement_price{0};  // bankruptcy_price
};

// On-demand ADL counterparty selector.
//
// Holds no persistent state or heap: candidates are filtered and sorted with
// std::sort only when the insurance fund is depleted and ADL is triggered.
// Ranking score is pnl_pct * effective_leverage == uPnL / equity, compared
// with exact Int128 cross-multiplication (no floating point), with account_id
// ascending as the deterministic tie-break. Every match settles strictly at
// the bankrupt position's bankruptcy_price, never at mark_price.
class AdlSelector {
 public:
  [[nodiscard]] static AdlPlan BuildPlan(
      SymbolId symbol_id, Qty bankrupt_signed_qty, Price bankruptcy_price,
      const std::vector<AdlCandidateInput>& candidates);

  // Pulls candidates from positions.AffectedAccounts(symbol_id), skipping
  // bankrupt_account_id and computes uPnL at mark_price with DivRoundDown.
  // Missing account_equities entries are treated as zero equity and filtered.
  // account_equities is keyed by AccountId (cross-margin account-level equity);
  // callers with multiple isolated positions on one symbol/account should
  // supply position-level equity via BuildPlan directly.
  [[nodiscard]] static AdlPlan BuildPlanFromLedger(
      SymbolId symbol_id, AccountId bankrupt_account_id,
      Qty bankrupt_signed_qty, Price bankruptcy_price, Price mark_price,
      Amount contract_multiplier, const PositionLedger& positions,
      const std::unordered_map<AccountId, Amount>& account_equities);
};

}  // namespace margin
