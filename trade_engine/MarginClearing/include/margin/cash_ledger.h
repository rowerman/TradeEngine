#pragma once

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <utility>
#include <vector>

#include "margin/types.h"

namespace margin {

enum class [[nodiscard]] LedgerStatus : std::uint8_t {
  kOk = 0,
  kInvalidAmount,
  kAccountNotFound,
  kInsufficientBalance,
  kOverflow,
  kInvalidFeeRate,
  kDuplicateId,
};

// Conservative fee computation: fees always round up to the next 1e-8 unit
// so the platform never under-collects.
struct FeeCalculator {
  // Throws std::invalid_argument for notional_1e8 < 0, fee_bps < 0 or
  // fee_bps >= kBpsScale; throws std::overflow_error when the 128-bit
  // intermediate overflows or the fee does not fit in Amount.
  [[nodiscard]] static Amount CalculateFee(Int128 notional_1e8, Bps fee_bps);

  // Non-throwing variant for runtime paths. Returns kInvalidAmount for
  // notional_1e8 < 0, kInvalidFeeRate for fee_bps out of [0, kBpsScale),
  // kOverflow when the 128-bit product overflows or the fee does not fit in
  // Amount. Leaves fee_out unchanged on failure.
  [[nodiscard]] static LedgerStatus CheckedCalculateFee(
      Int128 notional_1e8, Bps fee_bps, Amount& fee_out) noexcept;
};

// Tracks cross/available wallet cash per account plus the system pools.
// Isolated margins are accounted separately and never mixed into
// wallet_balance.
//
// §3.1 conservation invariant:
//   SumWalletBalances() + fee_pool + interest_pool + dust_pool
//     == total_deposits - total_withdrawals
//
// Self-balancing operations (Deposit, Withdraw, ChargeFee,
// ChargeFeeFromNotional, CollectInterest) move value between a wallet and a
// system pool or across the ledger boundary, so they preserve §3.1
// conservation standalone.
//
// CreditFeePool, CreditInterestPool, and AdjustDustPool are paired-leg
// helpers: they credit or adjust only a system pool and do NOT preserve §3.1
// conservation standalone. Callers MUST pair each one with an offsetting
// debit/credit elsewhere (e.g. isolated margin transfer, insurance fund
// contribution, or funding settlement) so the combined legs conserve value.
class AccountCashLedger {
  friend class ClearingSnapshot;

 public:
  void EnsureAccount(AccountId account_id);
  [[nodiscard]] bool HasAccount(AccountId account_id) const noexcept;
  [[nodiscard]] Amount GetWalletBalance(AccountId account_id) const noexcept;

  LedgerStatus Deposit(AccountId account_id, Amount amount);
  LedgerStatus Withdraw(AccountId account_id, Amount amount);

  LedgerStatus ChargeFee(AccountId account_id, Amount fee_amount);
  // Non-throwing; leaves charged_fee_out unchanged on failure.
  LedgerStatus ChargeFeeFromNotional(AccountId account_id, Int128 notional_1e8,
                                     Bps fee_bps, Amount& charged_fee_out);

  LedgerStatus CollectInterest(AccountId account_id, Amount amount);

  // Paired-leg helper: credits fee_pool without an offsetting wallet debit.
  // Does NOT preserve §3.1 conservation standalone; must be paired with an
  // offsetting debit/credit (e.g. isolated margin, insurance fund, or funding
  // settlement).
  LedgerStatus CreditFeePool(Amount delta);
  // Paired-leg helper: credits interest_pool without an offsetting wallet
  // debit. Does NOT preserve §3.1 conservation standalone; must be paired
  // with an offsetting debit/credit (e.g. isolated margin, insurance fund, or
  // funding settlement).
  LedgerStatus CreditInterestPool(Amount delta);
  // Signed: rounding residuals may be positive or negative.
  // Paired-leg helper: adjusts dust_pool without an offsetting wallet
  // debit/credit. Does NOT preserve §3.1 conservation standalone; must be
  // paired with an offsetting debit/credit (e.g. isolated margin, insurance
  // fund, or funding settlement).
  LedgerStatus AdjustDustPool(Amount delta);

  // Atomically applies signed wallet deltas and the offsetting dust_pool
  // adjustment as a self-balancing batch. Rejects batches whose deltas do
  // not sum to -dust_delta with kInvalidAmount. Validates every account,
  // balance, and overflow boundary before mutating anything, so a failure
  // leaves balances and dust_pool untouched. Duplicate account entries are
  // accumulated before validation.
  LedgerStatus ApplyFundingBatch(
      const std::vector<std::pair<AccountId, Amount>>& user_deltas,
      Amount dust_delta);

  [[nodiscard]] Amount fee_pool() const noexcept { return fee_pool_; }
  [[nodiscard]] Amount interest_pool() const noexcept { return interest_pool_; }
  [[nodiscard]] Amount dust_pool() const noexcept { return dust_pool_; }
  [[nodiscard]] Int128 total_deposits() const noexcept {
    return total_deposits_;
  }
  [[nodiscard]] Int128 total_withdrawals() const noexcept {
    return total_withdrawals_;
  }
  [[nodiscard]] Int128 SumWalletBalances() const noexcept;
  [[nodiscard]] Int128 CashConservationDelta() const noexcept;
  [[nodiscard]] std::size_t account_count() const noexcept {
    return accounts_.size();
  }
  [[nodiscard]] const std::unordered_map<AccountId, Amount>& Accounts()
      const noexcept {
    return accounts_;
  }

 private:
  std::unordered_map<AccountId, Amount> accounts_;
  Amount fee_pool_{0};
  Amount interest_pool_{0};
  Amount dust_pool_{0};
  Int128 total_deposits_{0};
  Int128 total_withdrawals_{0};
};

}  // namespace margin
