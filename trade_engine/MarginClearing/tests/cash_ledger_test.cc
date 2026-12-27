#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <stdexcept>

#include "margin/cash_ledger.h"
#include "margin/fixed_math.h"
#include "margin/types.h"

namespace {

using margin::AccountCashLedger;
using margin::AccountId;
using margin::Amount;
using margin::Bps;
using margin::DivRoundUp;
using margin::FeeCalculator;
using margin::Int128;
using margin::kClearingScale;
using margin::kBpsScale;
using margin::kInt128Max;
using margin::LedgerStatus;

TEST(CashLedgerTest, DepositCreatesAndAccumulates) {
  AccountCashLedger ledger;
  EXPECT_FALSE(ledger.HasAccount(1));
  EXPECT_EQ(ledger.GetWalletBalance(1), 0);
  EXPECT_EQ(ledger.account_count(), 0u);

  EXPECT_EQ(ledger.Deposit(1, 100 * kClearingScale), LedgerStatus::kOk);
  EXPECT_TRUE(ledger.HasAccount(1));
  EXPECT_EQ(ledger.GetWalletBalance(1), 100 * kClearingScale);
  EXPECT_EQ(ledger.total_deposits(), static_cast<Int128>(100 * kClearingScale));
  EXPECT_EQ(ledger.account_count(), 1u);

  EXPECT_EQ(ledger.Deposit(1, 50 * kClearingScale), LedgerStatus::kOk);
  EXPECT_EQ(ledger.GetWalletBalance(1), 150 * kClearingScale);
  EXPECT_EQ(ledger.total_deposits(), static_cast<Int128>(150 * kClearingScale));
  EXPECT_EQ(ledger.account_count(), 1u);
  EXPECT_EQ(ledger.Accounts().at(1), 150 * kClearingScale);

  EXPECT_EQ(ledger.Deposit(2, 1), LedgerStatus::kOk);
  EXPECT_EQ(ledger.account_count(), 2u);
  EXPECT_EQ(ledger.SumWalletBalances(),
            static_cast<Int128>(150 * kClearingScale) + 1);
  EXPECT_EQ(ledger.CashConservationDelta(), 0);
}

TEST(CashLedgerTest, DepositRejectsNonPositiveAmount) {
  AccountCashLedger ledger;
  EXPECT_EQ(ledger.Deposit(1, 0), LedgerStatus::kInvalidAmount);
  EXPECT_EQ(ledger.Deposit(1, -1), LedgerStatus::kInvalidAmount);
  EXPECT_EQ(ledger.Deposit(1, std::numeric_limits<Amount>::min()),
            LedgerStatus::kInvalidAmount);
  EXPECT_FALSE(ledger.HasAccount(1));
  EXPECT_EQ(ledger.account_count(), 0u);
  EXPECT_EQ(ledger.total_deposits(), 0);
  EXPECT_EQ(ledger.CashConservationDelta(), 0);
}

TEST(CashLedgerTest, DepositRejectsWalletOverflow) {
  AccountCashLedger ledger;
  const Amount max_balance = std::numeric_limits<Amount>::max();
  ASSERT_EQ(ledger.Deposit(1, max_balance), LedgerStatus::kOk);
  EXPECT_EQ(ledger.Deposit(1, 1), LedgerStatus::kOverflow);
  EXPECT_EQ(ledger.GetWalletBalance(1), max_balance);
  EXPECT_EQ(ledger.total_deposits(), static_cast<Int128>(max_balance));
  EXPECT_EQ(ledger.CashConservationDelta(), 0);

  // A fresh account can still receive a deposit after the rejection.
  EXPECT_EQ(ledger.Deposit(2, 10), LedgerStatus::kOk);
  EXPECT_EQ(ledger.GetWalletBalance(2), 10);
}

TEST(CashLedgerTest, EnsureAccountCreatesEmptyAccount) {
  AccountCashLedger ledger;
  ledger.EnsureAccount(7);
  EXPECT_TRUE(ledger.HasAccount(7));
  EXPECT_EQ(ledger.GetWalletBalance(7), 0);
  EXPECT_EQ(ledger.account_count(), 1u);
  ledger.EnsureAccount(7);
  EXPECT_EQ(ledger.account_count(), 1u);
  EXPECT_EQ(ledger.CashConservationDelta(), 0);
}

TEST(CashLedgerTest, WithdrawSucceedsAndTracksTotals) {
  AccountCashLedger ledger;
  ASSERT_EQ(ledger.Deposit(1, 100 * kClearingScale), LedgerStatus::kOk);

  EXPECT_EQ(ledger.Withdraw(1, 30 * kClearingScale), LedgerStatus::kOk);
  EXPECT_EQ(ledger.GetWalletBalance(1), 70 * kClearingScale);
  EXPECT_EQ(ledger.total_withdrawals(),
            static_cast<Int128>(30 * kClearingScale));

  // Exact-balance withdrawal drains the wallet.
  EXPECT_EQ(ledger.Withdraw(1, 70 * kClearingScale), LedgerStatus::kOk);
  EXPECT_EQ(ledger.GetWalletBalance(1), 0);
  EXPECT_EQ(ledger.total_withdrawals(),
            static_cast<Int128>(100 * kClearingScale));
  EXPECT_EQ(ledger.CashConservationDelta(), 0);
}

TEST(CashLedgerTest, WithdrawRejections) {
  AccountCashLedger ledger;
  ASSERT_EQ(ledger.Deposit(1, 50), LedgerStatus::kOk);

  EXPECT_EQ(ledger.Withdraw(2, 10), LedgerStatus::kAccountNotFound);
  EXPECT_EQ(ledger.Withdraw(1, 0), LedgerStatus::kInvalidAmount);
  EXPECT_EQ(ledger.Withdraw(1, -5), LedgerStatus::kInvalidAmount);
  EXPECT_EQ(ledger.Withdraw(1, 51), LedgerStatus::kInsufficientBalance);
  EXPECT_EQ(ledger.GetWalletBalance(1), 50);
  EXPECT_EQ(ledger.total_withdrawals(), 0);
  EXPECT_EQ(ledger.CashConservationDelta(), 0);

  EXPECT_EQ(ledger.Withdraw(1, 50), LedgerStatus::kOk);
  EXPECT_EQ(ledger.Withdraw(1, 1), LedgerStatus::kInsufficientBalance);
  EXPECT_EQ(ledger.GetWalletBalance(1), 0);
  EXPECT_EQ(ledger.total_withdrawals(), 50);
}

TEST(FeeCalculatorTest, RoundsUpFractionalFees) {
  // 1e-8 notional at 1 bps is 0.0001 of a 1e-8 unit -> rounds up to 1.
  EXPECT_EQ(FeeCalculator::CalculateFee(1, 1), 1);
  // 10001 * 1 / 10000 = 1.0001 -> 2 (round-down would give 1).
  EXPECT_EQ(FeeCalculator::CalculateFee(10'001, 1), 2);
  // 10000 * 1 / 10000 is exact -> 1.
  EXPECT_EQ(FeeCalculator::CalculateFee(10'000, 1), 1);
  // 1 notional at 0 bps is 0.
  EXPECT_EQ(FeeCalculator::CalculateFee(1, 0), 0);
  // Zero notional is always 0.
  EXPECT_EQ(FeeCalculator::CalculateFee(0, 9999), 0);
  // Typical taker fee: 100,000 units at 5 bps = 50 units (exact).
  EXPECT_EQ(FeeCalculator::CalculateFee(
                static_cast<Int128>(100'000) * kClearingScale, 5),
            static_cast<Amount>(50 * kClearingScale));
  // One 1e-8 unit at 5 bps rounds up to 1.
  EXPECT_EQ(FeeCalculator::CalculateFee(1, 5), 1);
}

TEST(FeeCalculatorTest, RejectsInvalidInputs) {
  EXPECT_THROW(static_cast<void>(FeeCalculator::CalculateFee(-1, 1)),
               std::invalid_argument);
  EXPECT_THROW(static_cast<void>(FeeCalculator::CalculateFee(1, -1)),
               std::invalid_argument);
  EXPECT_THROW(static_cast<void>(FeeCalculator::CalculateFee(1, kBpsScale)),
               std::invalid_argument);
  EXPECT_THROW(static_cast<void>(FeeCalculator::CalculateFee(1, kBpsScale + 1)),
               std::invalid_argument);
  EXPECT_THROW(
      static_cast<void>(FeeCalculator::CalculateFee(margin::kInt128Min, 1)),
      std::invalid_argument);
  // Max allowed rate is kBpsScale - 1.
  EXPECT_NO_THROW(static_cast<void>(
      FeeCalculator::CalculateFee(10'000, kBpsScale - 1)));
}

TEST(FeeCalculatorTest, LargeNotionalUsesInt128Intermediate) {
  // (1 << 62) * 9999 overflows int64 but is exact in Int128.
  const Int128 big_notional = static_cast<Int128>(1) << 62;
  const Bps rate = 9'999;
  const Amount expected =
      static_cast<Amount>(DivRoundUp(big_notional * rate,
                                     static_cast<Int128>(kBpsScale)));
  const Amount fee = FeeCalculator::CalculateFee(big_notional, rate);
  EXPECT_EQ(fee, expected);
  EXPECT_GT(fee, static_cast<Amount>(1'000'000'000'000'000'000LL));

  // 1e9 units notional * 1 bps = 1e5 units (1e13 scaled), far above 32-bit.
  const Int128 notional = static_cast<Int128>(1'000'000'000) * kClearingScale;
  EXPECT_EQ(FeeCalculator::CalculateFee(notional, 1),
            static_cast<Amount>(100'000 * kClearingScale));
}

TEST(FeeCalculatorTest, OverflowPathsThrow) {
  // 128-bit product overflow.
  EXPECT_THROW(static_cast<void>(FeeCalculator::CalculateFee(kInt128Max, 2)),
               std::overflow_error);
  // Result does not fit in int64.
  EXPECT_THROW(static_cast<void>(FeeCalculator::CalculateFee(kInt128Max, 1)),
               std::overflow_error);
}

TEST(CashLedgerTest, ChargeFeeDeductsWalletAndCreditsFeePool) {
  AccountCashLedger ledger;
  ASSERT_EQ(ledger.Deposit(1, 10 * kClearingScale), LedgerStatus::kOk);

  EXPECT_EQ(ledger.ChargeFee(1, kClearingScale), LedgerStatus::kOk);
  EXPECT_EQ(ledger.GetWalletBalance(1), 9 * kClearingScale);
  EXPECT_EQ(ledger.fee_pool(), kClearingScale);
  EXPECT_EQ(ledger.CashConservationDelta(), 0);

  // Zero fee succeeds for an existing account without touching balances.
  EXPECT_EQ(ledger.ChargeFee(1, 0), LedgerStatus::kOk);
  EXPECT_EQ(ledger.GetWalletBalance(1), 9 * kClearingScale);
  EXPECT_EQ(ledger.fee_pool(), kClearingScale);
}

TEST(CashLedgerTest, ChargeFeeRejections) {
  AccountCashLedger ledger;
  ASSERT_EQ(ledger.Deposit(1, 100), LedgerStatus::kOk);

  EXPECT_EQ(ledger.ChargeFee(2, 0), LedgerStatus::kAccountNotFound);
  EXPECT_EQ(ledger.ChargeFee(2, 10), LedgerStatus::kAccountNotFound);
  EXPECT_EQ(ledger.ChargeFee(1, -1), LedgerStatus::kInvalidAmount);
  EXPECT_EQ(ledger.ChargeFee(1, 101), LedgerStatus::kInsufficientBalance);
  EXPECT_EQ(ledger.GetWalletBalance(1), 100);
  EXPECT_EQ(ledger.fee_pool(), 0);
  EXPECT_EQ(ledger.CashConservationDelta(), 0);

  // Exact-balance fee charge is allowed.
  EXPECT_EQ(ledger.ChargeFee(1, 100), LedgerStatus::kOk);
  EXPECT_EQ(ledger.GetWalletBalance(1), 0);
  EXPECT_EQ(ledger.fee_pool(), 100);
  EXPECT_EQ(ledger.CashConservationDelta(), 0);
}

TEST(CashLedgerTest, ChargeFeeRejectsFeePoolOverflowAtomically) {
  AccountCashLedger ledger;
  const Amount max_balance = std::numeric_limits<Amount>::max();
  ASSERT_EQ(ledger.Deposit(1, max_balance), LedgerStatus::kOk);
  ASSERT_EQ(ledger.ChargeFee(1, max_balance), LedgerStatus::kOk);
  ASSERT_EQ(ledger.fee_pool(), max_balance);
  ASSERT_EQ(ledger.GetWalletBalance(1), 0);

  ASSERT_EQ(ledger.Deposit(2, 5), LedgerStatus::kOk);
  EXPECT_EQ(ledger.ChargeFee(2, 5), LedgerStatus::kOverflow);
  EXPECT_EQ(ledger.GetWalletBalance(2), 5);
  EXPECT_EQ(ledger.fee_pool(), max_balance);
  EXPECT_EQ(ledger.CashConservationDelta(), 0);
}

TEST(CashLedgerTest, ChargeFeeFromNotionalRoundsUpAndCharges) {
  AccountCashLedger ledger;
  ASSERT_EQ(ledger.Deposit(1, kClearingScale), LedgerStatus::kOk);

  Amount charged = -1;
  // 12'345'678 * 3 / 10000 = 3703.7034 -> rounds up to 3704.
  EXPECT_EQ(
      ledger.ChargeFeeFromNotional(1, 12'345'678, 3, charged),
      LedgerStatus::kOk);
  EXPECT_EQ(charged, 3704);
  EXPECT_EQ(ledger.fee_pool(), 3704);
  EXPECT_EQ(ledger.GetWalletBalance(1), kClearingScale - 3704);

  // Zero notional yields zero fee and is a no-op.
  charged = -1;
  EXPECT_EQ(ledger.ChargeFeeFromNotional(1, 0, 100, charged),
            LedgerStatus::kOk);
  EXPECT_EQ(charged, 0);
  EXPECT_EQ(ledger.fee_pool(), 3704);
  EXPECT_EQ(ledger.CashConservationDelta(), 0);
}

TEST(CashLedgerTest, ChargeFeeFromNotionalLeavesOutputUntouchedOnFailure) {
  AccountCashLedger ledger;
  ASSERT_EQ(ledger.Deposit(1, 100), LedgerStatus::kOk);

  const Amount sentinel = 424242;
  Amount charged = sentinel;

  EXPECT_EQ(ledger.ChargeFeeFromNotional(1, -1, 5, charged),
            LedgerStatus::kInvalidAmount);
  EXPECT_EQ(charged, sentinel);

  EXPECT_EQ(ledger.ChargeFeeFromNotional(1, 100, -1, charged),
            LedgerStatus::kInvalidFeeRate);
  EXPECT_EQ(charged, sentinel);

  EXPECT_EQ(ledger.ChargeFeeFromNotional(1, 100, kBpsScale, charged),
            LedgerStatus::kInvalidFeeRate);
  EXPECT_EQ(charged, sentinel);

  EXPECT_EQ(ledger.ChargeFeeFromNotional(2, 100, 5, charged),
            LedgerStatus::kAccountNotFound);
  EXPECT_EQ(charged, sentinel);

  // 10'000 * 10000 bps not valid; use 1 bps on 2e6 -> 200 > 100 balance.
  EXPECT_EQ(ledger.ChargeFeeFromNotional(1, 2'000'000, 1, charged),
            LedgerStatus::kInsufficientBalance);
  EXPECT_EQ(charged, sentinel);

  // 128-bit product overflow.
  EXPECT_EQ(ledger.ChargeFeeFromNotional(1, kInt128Max, 2, charged),
            LedgerStatus::kOverflow);
  EXPECT_EQ(charged, sentinel);

  // Result narrowing overflow: kInt128Max / 10000 exceeds int64.
  EXPECT_EQ(ledger.ChargeFeeFromNotional(1, kInt128Max, 1, charged),
            LedgerStatus::kOverflow);
  EXPECT_EQ(charged, sentinel);

  EXPECT_EQ(ledger.GetWalletBalance(1), 100);
  EXPECT_EQ(ledger.fee_pool(), 0);
  EXPECT_EQ(ledger.CashConservationDelta(), 0);

  // Successful non-zero charge still updates the output.
  ASSERT_EQ(ledger.Deposit(1, 300), LedgerStatus::kOk);
  EXPECT_EQ(ledger.ChargeFeeFromNotional(1, 2'000'000, 1, charged),
            LedgerStatus::kOk);
  EXPECT_EQ(charged, 200);
  EXPECT_EQ(ledger.GetWalletBalance(1), 200);
  EXPECT_EQ(ledger.fee_pool(), 200);
  EXPECT_EQ(ledger.CashConservationDelta(), 0);
}

TEST(CashLedgerTest, ChargeFeeFromNotionalRejectsFeePoolOverflow) {
  AccountCashLedger ledger;
  const Amount max_balance = std::numeric_limits<Amount>::max();
  ASSERT_EQ(ledger.Deposit(1, max_balance), LedgerStatus::kOk);
  ASSERT_EQ(ledger.ChargeFee(1, max_balance), LedgerStatus::kOk);

  ASSERT_EQ(ledger.Deposit(2, 10), LedgerStatus::kOk);
  const Amount sentinel = 777;
  Amount charged = sentinel;
  // 100'000 notional at 1 bps = 10 fee, pool is already at max.
  EXPECT_EQ(ledger.ChargeFeeFromNotional(2, 100'000, 1, charged),
            LedgerStatus::kOverflow);
  EXPECT_EQ(charged, sentinel);
  EXPECT_EQ(ledger.GetWalletBalance(2), 10);
  EXPECT_EQ(ledger.CashConservationDelta(), 0);
}

TEST(CashLedgerTest, CollectInterestDebitsWalletAndCreditsPool) {
  AccountCashLedger ledger;
  ASSERT_EQ(ledger.Deposit(1, 10 * kClearingScale), LedgerStatus::kOk);

  EXPECT_EQ(ledger.CollectInterest(1, 2 * kClearingScale), LedgerStatus::kOk);
  EXPECT_EQ(ledger.GetWalletBalance(1), 8 * kClearingScale);
  EXPECT_EQ(ledger.interest_pool(), 2 * kClearingScale);
  EXPECT_EQ(ledger.CashConservationDelta(), 0);

  // Zero amount succeeds for an existing account, matching ChargeFee.
  EXPECT_EQ(ledger.CollectInterest(1, 0), LedgerStatus::kOk);
  EXPECT_EQ(ledger.GetWalletBalance(1), 8 * kClearingScale);
  EXPECT_EQ(ledger.interest_pool(), 2 * kClearingScale);
  EXPECT_EQ(ledger.CollectInterest(1, -1), LedgerStatus::kInvalidAmount);
  EXPECT_EQ(ledger.CollectInterest(2, 1), LedgerStatus::kAccountNotFound);
  EXPECT_EQ(ledger.CollectInterest(1, 8 * kClearingScale + 1),
            LedgerStatus::kInsufficientBalance);
  EXPECT_EQ(ledger.GetWalletBalance(1), 8 * kClearingScale);
  EXPECT_EQ(ledger.interest_pool(), 2 * kClearingScale);
  EXPECT_EQ(ledger.CashConservationDelta(), 0);
}

TEST(CashLedgerTest, CollectInterestRejectsPoolOverflowAtomically) {
  AccountCashLedger ledger;
  const Amount max_balance = std::numeric_limits<Amount>::max();
  ASSERT_EQ(ledger.Deposit(1, max_balance), LedgerStatus::kOk);
  ASSERT_EQ(ledger.CollectInterest(1, max_balance), LedgerStatus::kOk);

  ASSERT_EQ(ledger.Deposit(2, 5), LedgerStatus::kOk);
  EXPECT_EQ(ledger.CollectInterest(2, 5), LedgerStatus::kOverflow);
  EXPECT_EQ(ledger.GetWalletBalance(2), 5);
  EXPECT_EQ(ledger.interest_pool(), max_balance);
  EXPECT_EQ(ledger.CashConservationDelta(), 0);
}

TEST(CashLedgerTest, AdjustDustPoolHandlesSignedResiduals) {
  AccountCashLedger ledger;
  EXPECT_EQ(ledger.AdjustDustPool(0), LedgerStatus::kOk);
  EXPECT_EQ(ledger.dust_pool(), 0);

  EXPECT_EQ(ledger.AdjustDustPool(50), LedgerStatus::kOk);
  EXPECT_EQ(ledger.dust_pool(), 50);
  EXPECT_EQ(ledger.AdjustDustPool(-80), LedgerStatus::kOk);
  EXPECT_EQ(ledger.dust_pool(), -30);
  EXPECT_EQ(ledger.AdjustDustPool(30), LedgerStatus::kOk);
  EXPECT_EQ(ledger.dust_pool(), 0);
  EXPECT_EQ(ledger.CashConservationDelta(), 0);
}

TEST(CashLedgerTest, AdjustDustPoolDetectsOverflow) {
  AccountCashLedger ledger;
  const Amount max_amount = std::numeric_limits<Amount>::max();
  const Amount min_amount = std::numeric_limits<Amount>::min();

  ASSERT_EQ(ledger.AdjustDustPool(max_amount), LedgerStatus::kOk);
  EXPECT_EQ(ledger.AdjustDustPool(1), LedgerStatus::kOverflow);
  EXPECT_EQ(ledger.dust_pool(), max_amount);

  // Reset to zero via a signed adjustment, then test the negative boundary.
  ASSERT_EQ(ledger.AdjustDustPool(-max_amount), LedgerStatus::kOk);
  ASSERT_EQ(ledger.dust_pool(), 0);
  ASSERT_EQ(ledger.AdjustDustPool(min_amount), LedgerStatus::kOk);
  EXPECT_EQ(ledger.dust_pool(), min_amount);
  EXPECT_EQ(ledger.AdjustDustPool(-1), LedgerStatus::kOverflow);
  EXPECT_EQ(ledger.dust_pool(), min_amount);
  EXPECT_EQ(ledger.AdjustDustPool(max_amount), LedgerStatus::kOk);
  EXPECT_EQ(ledger.dust_pool(), -1);
  EXPECT_EQ(ledger.AdjustDustPool(-max_amount), LedgerStatus::kOk);
  EXPECT_EQ(ledger.dust_pool(), min_amount);
}

TEST(CashLedgerTest, PoolCreditHelpers) {
  AccountCashLedger ledger;
  EXPECT_EQ(ledger.CreditFeePool(0), LedgerStatus::kOk);
  EXPECT_EQ(ledger.CreditFeePool(100), LedgerStatus::kOk);
  EXPECT_EQ(ledger.fee_pool(), 100);
  EXPECT_EQ(ledger.CreditFeePool(-1), LedgerStatus::kInvalidAmount);
  EXPECT_EQ(ledger.fee_pool(), 100);

  EXPECT_EQ(ledger.CreditInterestPool(0), LedgerStatus::kOk);
  EXPECT_EQ(ledger.CreditInterestPool(250), LedgerStatus::kOk);
  EXPECT_EQ(ledger.interest_pool(), 250);
  EXPECT_EQ(ledger.CreditInterestPool(-1), LedgerStatus::kInvalidAmount);
  EXPECT_EQ(ledger.interest_pool(), 250);

  const Amount max_amount = std::numeric_limits<Amount>::max();
  ASSERT_EQ(ledger.CreditFeePool(max_amount - 100), LedgerStatus::kOk);
  EXPECT_EQ(ledger.fee_pool(), max_amount);
  EXPECT_EQ(ledger.CreditFeePool(1), LedgerStatus::kOverflow);
  EXPECT_EQ(ledger.fee_pool(), max_amount);

  ASSERT_EQ(ledger.CreditInterestPool(max_amount - 250), LedgerStatus::kOk);
  EXPECT_EQ(ledger.interest_pool(), max_amount);
  EXPECT_EQ(ledger.CreditInterestPool(1), LedgerStatus::kOverflow);
  EXPECT_EQ(ledger.interest_pool(), max_amount);
}

TEST(CashLedgerTest, ConservationAcrossMixedOperations) {
  AccountCashLedger ledger;
  const AccountId maker = 1;
  const AccountId taker = 2;
  const AccountId borrower = 3;

  ASSERT_EQ(ledger.Deposit(maker, 1'000 * kClearingScale), LedgerStatus::kOk);
  ASSERT_EQ(ledger.Deposit(taker, 500 * kClearingScale), LedgerStatus::kOk);
  ASSERT_EQ(ledger.Deposit(borrower, 200 * kClearingScale), LedgerStatus::kOk);
  ASSERT_EQ(ledger.Deposit(taker, 100 * kClearingScale), LedgerStatus::kOk);
  ASSERT_EQ(ledger.Withdraw(maker, 100 * kClearingScale), LedgerStatus::kOk);

  // Maker fee via exact amount, taker fee via notional (round-up).
  ASSERT_EQ(ledger.ChargeFee(maker, 123), LedgerStatus::kOk);
  Amount taker_fee = 0;
  ASSERT_EQ(
      ledger.ChargeFeeFromNotional(taker, 999'999'999, 5, taker_fee),
      LedgerStatus::kOk);
  EXPECT_EQ(taker_fee, 500'000);

  ASSERT_EQ(ledger.CollectInterest(borrower, 7 * kClearingScale + 13),
            LedgerStatus::kOk);
  ASSERT_EQ(ledger.AdjustDustPool(1), LedgerStatus::kOk);
  ASSERT_EQ(ledger.AdjustDustPool(-1), LedgerStatus::kOk);
  ASSERT_EQ(ledger.Withdraw(taker, 50 * kClearingScale), LedgerStatus::kOk);

  EXPECT_EQ(ledger.CashConservationDelta(), 0);
  EXPECT_EQ(ledger.SumWalletBalances() +
                static_cast<Int128>(ledger.fee_pool()) +
                static_cast<Int128>(ledger.interest_pool()) +
                static_cast<Int128>(ledger.dust_pool()),
            ledger.total_deposits() - ledger.total_withdrawals());
  EXPECT_EQ(ledger.total_deposits(),
            static_cast<Int128>(1'800 * kClearingScale));
  EXPECT_EQ(ledger.total_withdrawals(),
            static_cast<Int128>(150 * kClearingScale));
  EXPECT_EQ(ledger.fee_pool(), 123 + 500'000);
  EXPECT_EQ(ledger.interest_pool(), 7 * kClearingScale + 13);
}

TEST(CashLedgerTest, SumWalletBalancesExceedingInt64Max) {
  AccountCashLedger ledger;
  const Amount max_balance = std::numeric_limits<Amount>::max();
  ASSERT_EQ(ledger.Deposit(1, max_balance), LedgerStatus::kOk);
  ASSERT_EQ(ledger.Deposit(2, max_balance), LedgerStatus::kOk);

  const Int128 expected = static_cast<Int128>(max_balance) * 2;
  EXPECT_EQ(ledger.SumWalletBalances(), expected);
  EXPECT_EQ(ledger.CashConservationDelta(), 0);
}

TEST(CashLedgerTest, ChargeFeeFromNotionalZeroBpsAtMaxNotional) {
  AccountCashLedger ledger;
  ledger.EnsureAccount(1);

  const Amount sentinel = 123;
  Amount charged = sentinel;
  // Zero fee rate short-circuits before multiplication, so max notional is
  // safe even with a zero wallet balance.
  EXPECT_EQ(ledger.ChargeFeeFromNotional(1, kInt128Max, 0, charged),
            LedgerStatus::kOk);
  EXPECT_EQ(charged, 0);
  EXPECT_EQ(ledger.GetWalletBalance(1), 0);
  EXPECT_EQ(ledger.fee_pool(), 0);
  EXPECT_EQ(ledger.CashConservationDelta(), 0);
}

TEST(CashLedgerTest, CollectInterestZeroAmountStatus) {
  AccountCashLedger ledger;
  ASSERT_EQ(ledger.Deposit(1, 100), LedgerStatus::kOk);

  EXPECT_EQ(ledger.CollectInterest(1, 0), LedgerStatus::kOk);
  EXPECT_EQ(ledger.GetWalletBalance(1), 100);
  EXPECT_EQ(ledger.interest_pool(), 0);
  EXPECT_EQ(ledger.CollectInterest(2, 0), LedgerStatus::kAccountNotFound);
  EXPECT_EQ(ledger.CashConservationDelta(), 0);
}

TEST(CashLedgerTest, PoolHelpersShiftConservationDeltaStandalone) {
  AccountCashLedger ledger;
  ASSERT_EQ(ledger.Deposit(1, 100), LedgerStatus::kOk);
  ASSERT_EQ(ledger.CashConservationDelta(), 0);

  ASSERT_EQ(ledger.CreditFeePool(50), LedgerStatus::kOk);
  EXPECT_EQ(ledger.CashConservationDelta(), 50);

  ASSERT_EQ(ledger.CreditInterestPool(25), LedgerStatus::kOk);
  EXPECT_EQ(ledger.CashConservationDelta(), 75);

  ASSERT_EQ(ledger.AdjustDustPool(-10), LedgerStatus::kOk);
  EXPECT_EQ(ledger.CashConservationDelta(), 65);

  ASSERT_EQ(ledger.AdjustDustPool(5), LedgerStatus::kOk);
  EXPECT_EQ(ledger.CashConservationDelta(), 70);
}

}  // namespace
