#include "margin/cash_ledger.h"

#include <limits>
#include <stdexcept>

#include "margin/fixed_math.h"

namespace margin {
namespace {

using Limits64 = std::numeric_limits<Amount>;

// Adds a non-negative delta to a non-negative int64 value without UB.
[[nodiscard]] bool AddNonNegative64(Amount base, Amount delta,
                                    Amount& out) noexcept {
  if (base > Limits64::max() - delta) {
    return false;
  }
  out = base + delta;
  return true;
}

// Adds a non-negative delta to a non-negative Int128 value without UB.
[[nodiscard]] bool AddNonNegative128(Int128 base, Amount delta,
                                     Int128& out) noexcept {
  if (base > kInt128Max - static_cast<Int128>(delta)) {
    return false;
  }
  out = base + static_cast<Int128>(delta);
  return true;
}

}  // namespace

Amount FeeCalculator::CalculateFee(Int128 notional_1e8, Bps fee_bps) {
  if (notional_1e8 < 0) {
    throw std::invalid_argument("notional must be non-negative");
  }
  if (fee_bps < 0 || fee_bps >= kBpsScale) {
    throw std::invalid_argument("fee rate out of range [0, kBpsScale)");
  }
  return MulDivToAmountRoundUp(notional_1e8, static_cast<Int128>(fee_bps),
                               static_cast<Int128>(kBpsScale));
}

LedgerStatus FeeCalculator::CheckedCalculateFee(Int128 notional_1e8,
                                                Bps fee_bps,
                                                Amount& fee_out) noexcept {
  if (notional_1e8 < 0) {
    return LedgerStatus::kInvalidAmount;
  }
  if (fee_bps < 0 || fee_bps >= kBpsScale) {
    return LedgerStatus::kInvalidFeeRate;
  }
  Int128 product = 0;
  if (!CheckedMul128(notional_1e8, static_cast<Int128>(fee_bps), product)) {
    return LedgerStatus::kOverflow;
  }
  Amount fee = 0;
  if (!CheckedNarrowToInt64(
          DivRoundUp(product, static_cast<Int128>(kBpsScale)), fee)) {
    return LedgerStatus::kOverflow;
  }
  fee_out = fee;
  return LedgerStatus::kOk;
}

void AccountCashLedger::EnsureAccount(AccountId account_id) {
  accounts_.try_emplace(account_id, 0);
}

bool AccountCashLedger::HasAccount(AccountId account_id) const noexcept {
  return accounts_.find(account_id) != accounts_.end();
}

Amount AccountCashLedger::GetWalletBalance(AccountId account_id) const noexcept {
  const auto it = accounts_.find(account_id);
  return it == accounts_.end() ? 0 : it->second;
}

LedgerStatus AccountCashLedger::Deposit(AccountId account_id, Amount amount) {
  if (amount <= 0) {
    return LedgerStatus::kInvalidAmount;
  }
  const auto it = accounts_.find(account_id);
  const Amount current = it == accounts_.end() ? 0 : it->second;
  Amount new_balance = 0;
  if (!AddNonNegative64(current, amount, new_balance)) {
    return LedgerStatus::kOverflow;
  }
  Int128 new_deposits = 0;
  if (!AddNonNegative128(total_deposits_, amount, new_deposits)) {
    return LedgerStatus::kOverflow;
  }
  if (it == accounts_.end()) {
    accounts_.emplace(account_id, new_balance);
  } else {
    it->second = new_balance;
  }
  total_deposits_ = new_deposits;
  return LedgerStatus::kOk;
}

LedgerStatus AccountCashLedger::Withdraw(AccountId account_id, Amount amount) {
  if (amount <= 0) {
    return LedgerStatus::kInvalidAmount;
  }
  const auto it = accounts_.find(account_id);
  if (it == accounts_.end()) {
    return LedgerStatus::kAccountNotFound;
  }
  if (it->second < amount) {
    return LedgerStatus::kInsufficientBalance;
  }
  Int128 new_withdrawals = 0;
  if (!AddNonNegative128(total_withdrawals_, amount, new_withdrawals)) {
    return LedgerStatus::kOverflow;
  }
  it->second -= amount;
  total_withdrawals_ = new_withdrawals;
  return LedgerStatus::kOk;
}

LedgerStatus AccountCashLedger::ChargeFee(AccountId account_id,
                                          Amount fee_amount) {
  if (fee_amount < 0) {
    return LedgerStatus::kInvalidAmount;
  }
  const auto it = accounts_.find(account_id);
  if (it == accounts_.end()) {
    return LedgerStatus::kAccountNotFound;
  }
  if (fee_amount == 0) {
    return LedgerStatus::kOk;
  }
  if (it->second < fee_amount) {
    return LedgerStatus::kInsufficientBalance;
  }
  Amount new_pool = 0;
  if (!AddNonNegative64(fee_pool_, fee_amount, new_pool)) {
    return LedgerStatus::kOverflow;
  }
  it->second -= fee_amount;
  fee_pool_ = new_pool;
  return LedgerStatus::kOk;
}

LedgerStatus AccountCashLedger::ChargeFeeFromNotional(
    AccountId account_id, Int128 notional_1e8, Bps fee_bps,
    Amount& charged_fee_out) {
  Amount fee = 0;
  const LedgerStatus fee_status =
      FeeCalculator::CheckedCalculateFee(notional_1e8, fee_bps, fee);
  if (fee_status != LedgerStatus::kOk) {
    return fee_status;
  }
  const auto it = accounts_.find(account_id);
  if (it == accounts_.end()) {
    return LedgerStatus::kAccountNotFound;
  }
  if (fee > 0) {
    if (it->second < fee) {
      return LedgerStatus::kInsufficientBalance;
    }
    Amount new_pool = 0;
    if (!AddNonNegative64(fee_pool_, fee, new_pool)) {
      return LedgerStatus::kOverflow;
    }
    it->second -= fee;
    fee_pool_ = new_pool;
  }
  charged_fee_out = fee;
  return LedgerStatus::kOk;
}

LedgerStatus AccountCashLedger::CollectInterest(AccountId account_id,
                                                Amount amount) {
  if (amount < 0) {
    return LedgerStatus::kInvalidAmount;
  }
  const auto it = accounts_.find(account_id);
  if (it == accounts_.end()) {
    return LedgerStatus::kAccountNotFound;
  }
  if (amount == 0) {
    return LedgerStatus::kOk;
  }
  if (it->second < amount) {
    return LedgerStatus::kInsufficientBalance;
  }
  Amount new_pool = 0;
  if (!AddNonNegative64(interest_pool_, amount, new_pool)) {
    return LedgerStatus::kOverflow;
  }
  it->second -= amount;
  interest_pool_ = new_pool;
  return LedgerStatus::kOk;
}

LedgerStatus AccountCashLedger::CreditFeePool(Amount delta) {
  if (delta < 0) {
    return LedgerStatus::kInvalidAmount;
  }
  if (delta == 0) {
    return LedgerStatus::kOk;
  }
  Amount new_pool = 0;
  if (!AddNonNegative64(fee_pool_, delta, new_pool)) {
    return LedgerStatus::kOverflow;
  }
  fee_pool_ = new_pool;
  return LedgerStatus::kOk;
}

LedgerStatus AccountCashLedger::CreditInterestPool(Amount delta) {
  if (delta < 0) {
    return LedgerStatus::kInvalidAmount;
  }
  if (delta == 0) {
    return LedgerStatus::kOk;
  }
  Amount new_pool = 0;
  if (!AddNonNegative64(interest_pool_, delta, new_pool)) {
    return LedgerStatus::kOverflow;
  }
  interest_pool_ = new_pool;
  return LedgerStatus::kOk;
}

LedgerStatus AccountCashLedger::AdjustDustPool(Amount delta) {
  if (delta == 0) {
    return LedgerStatus::kOk;
  }
  const Int128 next =
      static_cast<Int128>(dust_pool_) + static_cast<Int128>(delta);
  Amount narrowed = 0;
  if (!CheckedNarrowToInt64(next, narrowed)) {
    return LedgerStatus::kOverflow;
  }
  dust_pool_ = narrowed;
  return LedgerStatus::kOk;
}

LedgerStatus AccountCashLedger::ApplyFundingBatch(
    const std::vector<std::pair<AccountId, Amount>>& user_deltas,
    Amount dust_delta) {
  Int128 delta_sum = 0;
  for (const auto& entry : user_deltas) {
    delta_sum += static_cast<Int128>(entry.second);
  }
  if (delta_sum + static_cast<Int128>(dust_delta) != 0) {
    return LedgerStatus::kInvalidAmount;
  }

  const Int128 next_dust =
      static_cast<Int128>(dust_pool_) + static_cast<Int128>(dust_delta);
  Amount narrowed_dust = 0;
  if (!CheckedNarrowToInt64(next_dust, narrowed_dust)) {
    return LedgerStatus::kOverflow;
  }

  std::unordered_map<AccountId, std::pair<Amount*, Int128>> pending;
  pending.reserve(user_deltas.size());
  for (const auto& entry : user_deltas) {
    const auto account_it = accounts_.find(entry.first);
    if (account_it == accounts_.end()) {
      return LedgerStatus::kAccountNotFound;
    }
    auto& slot =
        pending
            .try_emplace(entry.first, &account_it->second,
                         static_cast<Int128>(account_it->second))
            .first->second;
    slot.second += static_cast<Int128>(entry.second);
  }

  for (const auto& entry : pending) {
    const Int128 next_balance = entry.second.second;
    if (next_balance < 0) {
      return LedgerStatus::kInsufficientBalance;
    }
    if (next_balance > static_cast<Int128>(Limits64::max())) {
      return LedgerStatus::kOverflow;
    }
  }

  for (const auto& entry : pending) {
    *entry.second.first = static_cast<Amount>(entry.second.second);
  }
  dust_pool_ = narrowed_dust;
  return LedgerStatus::kOk;
}

Int128 AccountCashLedger::SumWalletBalances() const noexcept {
  Int128 total = 0;
  for (const auto& entry : accounts_) {
    total += static_cast<Int128>(entry.second);
  }
  return total;
}

Int128 AccountCashLedger::CashConservationDelta() const noexcept {
  const Int128 pools = static_cast<Int128>(fee_pool_) +
                       static_cast<Int128>(interest_pool_) +
                       static_cast<Int128>(dust_pool_);
  return SumWalletBalances() + pools - (total_deposits_ - total_withdrawals_);
}

}  // namespace margin
