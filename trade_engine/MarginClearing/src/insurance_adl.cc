#include "margin/insurance_adl.h"

#include <algorithm>

#include "margin/fixed_math.h"

namespace margin {
namespace {

// Returns |qty| in Int128 without negating a Qty in 64-bit arithmetic, so
// INT64_MIN is safe.
[[nodiscard]] Int128 MagnitudeAsInt128(Qty qty) noexcept {
  return qty < 0 ? -static_cast<Int128>(qty) : static_cast<Int128>(qty);
}

[[nodiscard]] AdlPlan OverflowPlan(Price bankruptcy_price) {
  AdlPlan plan;
  plan.status = AdlStatus::kOverflow;
  plan.settlement_price = bankruptcy_price;
  return plan;
}

}  // namespace

bool InsuranceFund::Inject(Amount amount) noexcept {
  if (amount <= 0) {
    return false;
  }
  const Int128 amount_128 = static_cast<Int128>(amount);
  if (total_injected_ > kInt128Max - amount_128) {
    return false;
  }
  const Int128 new_wallet = static_cast<Int128>(wallet_balance_) + amount_128;
  Amount narrowed = 0;
  if (!CheckedNarrowToInt64(new_wallet, narrowed)) {
    return false;
  }
  wallet_balance_ = narrowed;
  total_injected_ += amount_128;
  return true;
}

bool InsuranceFund::AbsorbSurplus(Amount amount) noexcept {
  if (amount <= 0) {
    return false;
  }
  const Int128 amount_128 = static_cast<Int128>(amount);
  if (total_injected_ > kInt128Max - amount_128) {
    return false;
  }
  const Int128 new_wallet = static_cast<Int128>(wallet_balance_) + amount_128;
  Amount narrowed = 0;
  if (!CheckedNarrowToInt64(new_wallet, narrowed)) {
    return false;
  }
  wallet_balance_ = narrowed;
  total_injected_ += amount_128;
  return true;
}

bool InsuranceFund::CoverDeficit(Amount deficit, Amount& covered_out,
                                 Amount& uncovered_out) noexcept {
  if (deficit < 0) {
    return false;
  }
  if (deficit == 0) {
    covered_out = 0;
    uncovered_out = 0;
    return true;
  }
  const Amount covered = deficit < wallet_balance_ ? deficit : wallet_balance_;
  const Int128 covered_128 = static_cast<Int128>(covered);
  if (total_payout_ > kInt128Max - covered_128) {
    return false;
  }
  const Amount uncovered = deficit - covered;
  wallet_balance_ -= covered;
  total_payout_ += covered_128;
  covered_out = covered;
  uncovered_out = uncovered;
  return true;
}

bool InsuranceFund::ApplyPositionDelta(SymbolId symbol_id, Qty delta_qty) {
  const auto it = positions_.find(symbol_id);
  const Qty current = it == positions_.end() ? 0 : it->second;
  const Int128 result =
      static_cast<Int128>(current) + static_cast<Int128>(delta_qty);
  Qty new_qty = 0;
  if (!CheckedNarrowToInt64(result, new_qty)) {
    return false;
  }
  if (new_qty == 0) {
    if (it != positions_.end()) {
      positions_.erase(it);
    }
    return true;
  }
  if (it == positions_.end()) {
    positions_.emplace(symbol_id, new_qty);
  } else {
    it->second = new_qty;
  }
  return true;
}

Qty InsuranceFund::GetPositionQty(SymbolId symbol_id) const noexcept {
  const auto it = positions_.find(symbol_id);
  return it == positions_.end() ? 0 : it->second;
}

AdlPlan AdlSelector::BuildPlan(
    SymbolId symbol_id, Qty bankrupt_signed_qty, Price bankruptcy_price,
    const std::vector<AdlCandidateInput>& candidates) {
  AdlPlan plan;
  if (bankrupt_signed_qty == 0 || bankruptcy_price <= 0) {
    plan.status = AdlStatus::kInvalidInput;
    return plan;
  }
  plan.settlement_price = bankruptcy_price;

  const bool bankrupt_is_long = bankrupt_signed_qty > 0;
  const Int128 bankrupt_abs = MagnitudeAsInt128(bankrupt_signed_qty);

  std::vector<AdlCandidateInput> eligible;
  eligible.reserve(candidates.size());
  for (const AdlCandidateInput& candidate : candidates) {
    if (candidate.symbol_id != symbol_id) {
      continue;
    }
    if (candidate.signed_qty == 0) {
      continue;
    }
    if ((candidate.signed_qty > 0) == bankrupt_is_long) {
      continue;
    }
    if (candidate.unrealized_pnl <= 0 || candidate.equity <= 0) {
      continue;
    }
    eligible.push_back(candidate);
  }

  // Exact descending comparison of uPnL / equity without floating point.
  // Both operands are positive int64, so the Int128 cross-products cannot
  // overflow (max magnitude (2^63 - 1)^2 < 2^126).
  std::sort(eligible.begin(), eligible.end(),
            [](const AdlCandidateInput& a, const AdlCandidateInput& b) noexcept {
              const Int128 left = static_cast<Int128>(a.unrealized_pnl) *
                                  static_cast<Int128>(b.equity);
              const Int128 right = static_cast<Int128>(b.unrealized_pnl) *
                                   static_cast<Int128>(a.equity);
              if (left != right) {
                return left > right;
              }
              if (a.account_id != b.account_id) {
                return a.account_id < b.account_id;
              }
              if (a.symbol_id != b.symbol_id) {
                return a.symbol_id < b.symbol_id;
              }
              if (a.signed_qty != b.signed_qty) {
                return a.signed_qty < b.signed_qty;
              }
              if (a.unrealized_pnl != b.unrealized_pnl) {
                return a.unrealized_pnl > b.unrealized_pnl;
              }
              return a.equity > b.equity;
            });

  plan.matches.reserve(eligible.size());
  Int128 remaining = bankrupt_abs;
  Int128 matched = 0;
  for (const AdlCandidateInput& candidate : eligible) {
    if (remaining == 0) {
      break;
    }
    const Int128 candidate_abs = MagnitudeAsInt128(candidate.signed_qty);
    const Int128 close_abs =
        candidate_abs < remaining ? candidate_abs : remaining;
    Qty close_abs_qty = 0;
    if (!CheckedNarrowToInt64(close_abs, close_abs_qty)) {
      return OverflowPlan(bankruptcy_price);
    }
    // close_qty is opposite to the counterparty and same sign as the bankrupt
    // position. close_abs_qty <= int64 max, so negation is safe.
    const Qty close_qty =
        bankrupt_is_long ? close_abs_qty : -close_abs_qty;

    AdlMatch match;
    match.account_id = candidate.account_id;
    match.symbol_id = candidate.symbol_id;
    match.close_qty = close_qty;
    match.close_abs_qty = close_abs_qty;
    match.settlement_price = bankruptcy_price;
    match.score_pnl = candidate.unrealized_pnl;
    match.score_equity = candidate.equity;
    plan.matches.push_back(match);

    remaining -= close_abs;
    matched += close_abs;
    Qty matched_qty = 0;
    if (!CheckedNarrowToInt64(matched, matched_qty)) {
      return OverflowPlan(bankruptcy_price);
    }
  }

  Qty matched_qty = 0;
  if (!CheckedNarrowToInt64(matched, matched_qty)) {
    return OverflowPlan(bankruptcy_price);
  }
  Qty remaining_qty = 0;
  if (!CheckedNarrowToInt64(remaining, remaining_qty)) {
    return OverflowPlan(bankruptcy_price);
  }
  plan.total_matched_abs_qty = matched_qty;
  plan.remaining_abs_qty = remaining_qty;
  plan.status = remaining > 0 ? AdlStatus::kInsufficientCounterparties
                              : AdlStatus::kOk;
  return plan;
}

AdlPlan AdlSelector::BuildPlanFromLedger(
    SymbolId symbol_id, AccountId bankrupt_account_id, Qty bankrupt_signed_qty,
    Price bankruptcy_price, Price mark_price, Amount contract_multiplier,
    const PositionLedger& positions,
    const std::unordered_map<AccountId, Amount>& account_equities) {
  if (bankrupt_signed_qty == 0 || bankruptcy_price <= 0 || mark_price <= 0 ||
      contract_multiplier <= 0) {
    AdlPlan plan;
    plan.status = AdlStatus::kInvalidInput;
    return plan;
  }

  std::vector<AdlCandidateInput> candidates;
  const auto& affected = positions.AffectedAccounts(symbol_id);
  candidates.reserve(affected.size());
  for (const AccountId account_id : affected) {
    if (account_id == bankrupt_account_id) {
      continue;
    }
    const Position* position = positions.FindPosition(account_id, symbol_id);
    if (position == nullptr || position->signed_qty == 0) {
      continue;
    }
    if ((position->signed_qty > 0) == (bankrupt_signed_qty > 0)) {
      continue;
    }
    const auto equity_it = account_equities.find(account_id);
    if (equity_it == account_equities.end() || equity_it->second <= 0) {
      continue;
    }

    const Int128 price_diff =
        static_cast<Int128>(mark_price) -
        static_cast<Int128>(position->entry_price);
    Int128 scaled_qty = 0;
    if (!CheckedMul128(static_cast<Int128>(position->signed_qty),
                       static_cast<Int128>(contract_multiplier),
                       scaled_qty)) {
      return OverflowPlan(bankruptcy_price);
    }
    Int128 product = 0;
    if (!CheckedMul128(scaled_qty, price_diff, product)) {
      return OverflowPlan(bankruptcy_price);
    }
    const Int128 pnl =
        DivRoundDown(product, static_cast<Int128>(kClearingScale));
    Amount unrealized_pnl = 0;
    if (!CheckedNarrowToInt64(pnl, unrealized_pnl)) {
      return OverflowPlan(bankruptcy_price);
    }

    AdlCandidateInput candidate;
    candidate.account_id = account_id;
    candidate.symbol_id = symbol_id;
    candidate.signed_qty = position->signed_qty;
    candidate.unrealized_pnl = unrealized_pnl;
    candidate.equity = equity_it->second;
    candidates.push_back(candidate);
  }

  return BuildPlan(symbol_id, bankrupt_signed_qty, bankruptcy_price,
                   candidates);
}

}  // namespace margin
