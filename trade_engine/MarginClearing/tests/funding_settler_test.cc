#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <random>

#include "margin/cash_ledger.h"
#include "margin/fixed_math.h"
#include "margin/funding_settler.h"
#include "margin/position_ledger.h"
#include "margin/types.h"

namespace {

using margin::AccountCashLedger;
using margin::AccountId;
using margin::Amount;
using margin::FundingAndInterestSettler;
using margin::FundingStatus;
using margin::Int128;
using margin::kClearingScale;
using margin::kInt128Max;
using margin::LedgerStatus;
using margin::PositionLedger;
using margin::PositionStatus;
using margin::Price;
using margin::SymbolId;

constexpr SymbolId kSymbol = 7;
constexpr std::size_t kRandomPairs = 500;

void OpenMatchedPair(PositionLedger& positions, SymbolId symbol_id,
                     AccountId long_id, AccountId short_id, margin::Qty qty,
                     Price fill_price, Amount contract_multiplier) {
  ASSERT_EQ(positions
                .ApplyFill(long_id, symbol_id, qty, fill_price,
                           contract_multiplier)
                .status,
            PositionStatus::kOk);
  ASSERT_EQ(positions
                .ApplyFill(short_id, symbol_id, -qty, fill_price,
                           contract_multiplier)
                .status,
            PositionStatus::kOk);
}

TEST(FundingSettlerTest, PositiveRateLongPaysShortReceivesWithDust) {
  // Mark price chosen so each side's exact funding is 1'000'000.0001 units:
  // long floors to -1'000'001 (pays up), short floors to +1'000'000 (receives
  // down), leaving a 1-unit residual for dust_pool.
  const Price mark_price = 100 * kClearingScale + 1;
  const Amount multiplier = kClearingScale;
  const std::int64_t rate = 10'000;  // +1 bp

  PositionLedger positions;
  OpenMatchedPair(positions, kSymbol, 1, 2, 1, mark_price, multiplier);
  ASSERT_EQ(positions.SumSignedQty(kSymbol), 0);

  AccountCashLedger cash;
  ASSERT_EQ(cash.Deposit(1, kClearingScale), LedgerStatus::kOk);
  ASSERT_EQ(cash.Deposit(2, kClearingScale), LedgerStatus::kOk);

  const auto result = FundingAndInterestSettler::SettleFunding(
      kSymbol, mark_price, multiplier, rate, positions, cash);
  EXPECT_EQ(result.status, FundingStatus::kOk);
  EXPECT_EQ(result.accounts_settled, 2u);
  EXPECT_EQ(result.total_paid, static_cast<Int128>(1'000'001));
  EXPECT_EQ(result.total_received, static_cast<Int128>(1'000'000));
  EXPECT_EQ(result.total_user_delta, static_cast<Int128>(-1));
  EXPECT_EQ(result.dust_delta, 1);
  EXPECT_EQ(result.total_user_delta + static_cast<Int128>(result.dust_delta), 0);

  EXPECT_EQ(cash.GetWalletBalance(1),
            static_cast<Amount>(kClearingScale - 1'000'001));
  EXPECT_EQ(cash.GetWalletBalance(2),
            static_cast<Amount>(kClearingScale + 1'000'000));
  EXPECT_EQ(cash.dust_pool(), 1);
  EXPECT_EQ(cash.interest_pool(), 0);
  EXPECT_EQ(cash.fee_pool(), 0);
  EXPECT_EQ(cash.CashConservationDelta(), 0);
}

TEST(FundingSettlerTest, NegativeRateShortPaysLongReceivesWithDust) {
  const Price mark_price = 100 * kClearingScale + 1;
  const Amount multiplier = kClearingScale;
  const std::int64_t rate = -10'000;  // -1 bp

  PositionLedger positions;
  OpenMatchedPair(positions, kSymbol, 1, 2, 1, mark_price, multiplier);

  AccountCashLedger cash;
  ASSERT_EQ(cash.Deposit(1, kClearingScale), LedgerStatus::kOk);
  ASSERT_EQ(cash.Deposit(2, kClearingScale), LedgerStatus::kOk);

  const auto result = FundingAndInterestSettler::SettleFunding(
      kSymbol, mark_price, multiplier, rate, positions, cash);
  EXPECT_EQ(result.status, FundingStatus::kOk);
  EXPECT_EQ(result.accounts_settled, 2u);
  EXPECT_EQ(result.total_paid, static_cast<Int128>(1'000'001));
  EXPECT_EQ(result.total_received, static_cast<Int128>(1'000'000));
  EXPECT_EQ(result.total_user_delta, static_cast<Int128>(-1));
  EXPECT_EQ(result.dust_delta, 1);
  EXPECT_EQ(result.total_user_delta + static_cast<Int128>(result.dust_delta), 0);

  // Long receives, short pays.
  EXPECT_EQ(cash.GetWalletBalance(1),
            static_cast<Amount>(kClearingScale + 1'000'000));
  EXPECT_EQ(cash.GetWalletBalance(2),
            static_cast<Amount>(kClearingScale - 1'000'001));
  EXPECT_EQ(cash.dust_pool(), 1);
  EXPECT_EQ(cash.CashConservationDelta(), 0);
}

TEST(FundingSettlerTest, ThousandRandomAccountsConserveExactly) {
  const Amount multiplier = 3 * kClearingScale / 2;  // 1.5x
  std::mt19937_64 rng(0x5EED1234ULL);
  std::uniform_int_distribution<Price> price_dist(50 * kClearingScale,
                                                  500 * kClearingScale);
  std::uniform_int_distribution<margin::Qty> qty_dist(1, 100'000);
  std::uniform_int_distribution<std::int64_t> rate_dist(-100'000, 100'000);

  const Price mark_price = price_dist(rng);
  std::int64_t rate = 0;
  do {
    rate = rate_dist(rng);
  } while (rate == 0);

  PositionLedger positions;
  AccountCashLedger cash;
  const Amount initial_balance = 1'000'000LL * kClearingScale;

  for (std::size_t i = 0; i < kRandomPairs; ++i) {
    const AccountId long_id = static_cast<AccountId>(i * 2 + 1);
    const AccountId short_id = static_cast<AccountId>(i * 2 + 2);
    const margin::Qty qty = qty_dist(rng);
    OpenMatchedPair(positions, kSymbol, long_id, short_id, qty, mark_price,
                    multiplier);
  }
  ASSERT_EQ(positions.position_count(), 2 * kRandomPairs);
  ASSERT_EQ(positions.SumSignedQty(kSymbol), 0);

  for (AccountId account = 1; account <= 2 * kRandomPairs; ++account) {
    ASSERT_EQ(cash.Deposit(account, initial_balance), LedgerStatus::kOk);
  }

  const auto result = FundingAndInterestSettler::SettleFunding(
      kSymbol, mark_price, multiplier, rate, positions, cash);
  ASSERT_EQ(result.status, FundingStatus::kOk);
  EXPECT_EQ(result.accounts_settled, 2 * kRandomPairs);
  EXPECT_GE(result.dust_delta, 0);
  EXPECT_EQ(result.total_user_delta + static_cast<Int128>(result.dust_delta), 0);
  EXPECT_EQ(static_cast<Int128>(result.dust_delta),
            result.total_paid - result.total_received);

  Int128 sum_user_delta = 0;
  for (AccountId account = 1; account <= 2 * kRandomPairs; ++account) {
    sum_user_delta += static_cast<Int128>(cash.GetWalletBalance(account)) -
                      static_cast<Int128>(initial_balance);
  }
  EXPECT_EQ(sum_user_delta, result.total_user_delta);
  EXPECT_EQ(sum_user_delta + static_cast<Int128>(cash.dust_pool()), 0);
  EXPECT_EQ(cash.CashConservationDelta(), 0);

  // Longs pay and shorts receive for a positive rate, and vice versa.
  for (std::size_t i = 0; i < kRandomPairs; ++i) {
    const AccountId long_id = static_cast<AccountId>(i * 2 + 1);
    const AccountId short_id = static_cast<AccountId>(i * 2 + 2);
    const Int128 long_delta =
        static_cast<Int128>(cash.GetWalletBalance(long_id)) - initial_balance;
    const Int128 short_delta =
        static_cast<Int128>(cash.GetWalletBalance(short_id)) - initial_balance;
    if (rate > 0) {
      EXPECT_LE(long_delta, 0);
      EXPECT_GE(short_delta, 0);
    } else {
      EXPECT_GE(long_delta, 0);
      EXPECT_LE(short_delta, 0);
    }
  }
}

TEST(FundingSettlerTest, ZeroRateAndEmptySymbolAreNoOps) {
  const Price mark_price = 100 * kClearingScale;
  const Amount multiplier = kClearingScale;

  PositionLedger positions;
  OpenMatchedPair(positions, kSymbol, 1, 2, 5, mark_price, multiplier);
  AccountCashLedger cash;
  ASSERT_EQ(cash.Deposit(1, 10 * kClearingScale), LedgerStatus::kOk);
  ASSERT_EQ(cash.Deposit(2, 10 * kClearingScale), LedgerStatus::kOk);

  const auto zero_rate = FundingAndInterestSettler::SettleFunding(
      kSymbol, mark_price, multiplier, 0, positions, cash);
  EXPECT_EQ(zero_rate.status, FundingStatus::kOk);
  EXPECT_EQ(zero_rate.accounts_settled, 0u);
  EXPECT_EQ(zero_rate.total_user_delta, 0);
  EXPECT_EQ(zero_rate.dust_delta, 0);
  EXPECT_EQ(zero_rate.total_paid, 0);
  EXPECT_EQ(zero_rate.total_received, 0);
  EXPECT_EQ(cash.GetWalletBalance(1), 10 * kClearingScale);
  EXPECT_EQ(cash.GetWalletBalance(2), 10 * kClearingScale);
  EXPECT_EQ(cash.dust_pool(), 0);
  EXPECT_EQ(cash.CashConservationDelta(), 0);

  const auto empty_symbol = FundingAndInterestSettler::SettleFunding(
      999, mark_price, multiplier, 10'000, positions, cash);
  EXPECT_EQ(empty_symbol.status, FundingStatus::kOk);
  EXPECT_EQ(empty_symbol.accounts_settled, 0u);
  EXPECT_EQ(empty_symbol.total_user_delta, 0);
  EXPECT_EQ(empty_symbol.dust_delta, 0);
  EXPECT_EQ(empty_symbol.total_paid, 0);
  EXPECT_EQ(empty_symbol.total_received, 0);
  EXPECT_EQ(cash.GetWalletBalance(1), 10 * kClearingScale);
  EXPECT_EQ(cash.GetWalletBalance(2), 10 * kClearingScale);
  EXPECT_EQ(cash.dust_pool(), 0);
  EXPECT_EQ(cash.CashConservationDelta(), 0);
}

TEST(FundingSettlerTest, NonZeroSumPositionsRejectedWithoutMutation) {
  const Price mark_price = 100 * kClearingScale + 1;
  const Amount multiplier = kClearingScale;

  PositionLedger positions;
  ASSERT_EQ(positions.ApplyFill(1, kSymbol, 10, mark_price, multiplier).status,
            PositionStatus::kOk);
  ASSERT_EQ(positions.ApplyFill(2, kSymbol, -8, mark_price, multiplier).status,
            PositionStatus::kOk);
  ASSERT_EQ(positions.SumSignedQty(kSymbol), 2);

  AccountCashLedger cash;
  ASSERT_EQ(cash.Deposit(1, kClearingScale), LedgerStatus::kOk);
  ASSERT_EQ(cash.Deposit(2, kClearingScale), LedgerStatus::kOk);

  const auto result = FundingAndInterestSettler::SettleFunding(
      kSymbol, mark_price, multiplier, 10'000, positions, cash);
  EXPECT_EQ(result.status, FundingStatus::kZeroSumViolation);
  EXPECT_EQ(result.accounts_settled, 0u);
  EXPECT_EQ(result.total_user_delta, 0);
  EXPECT_EQ(result.dust_delta, 0);
  EXPECT_EQ(result.total_paid, 0);
  EXPECT_EQ(result.total_received, 0);
  EXPECT_EQ(cash.GetWalletBalance(1), kClearingScale);
  EXPECT_EQ(cash.GetWalletBalance(2), kClearingScale);
  EXPECT_EQ(cash.dust_pool(), 0);
  EXPECT_EQ(cash.CashConservationDelta(), 0);
}

TEST(FundingSettlerTest, InsufficientBalanceMutatesNothing) {
  const Price mark_price = 100 * kClearingScale + 1;
  const Amount multiplier = kClearingScale;

  PositionLedger positions;
  OpenMatchedPair(positions, kSymbol, 1, 2, 1, mark_price, multiplier);

  AccountCashLedger cash;
  // Long owes 1'000'001 but only has 1'000'000.
  ASSERT_EQ(cash.Deposit(1, 1'000'000), LedgerStatus::kOk);
  ASSERT_EQ(cash.Deposit(2, kClearingScale), LedgerStatus::kOk);

  const auto result = FundingAndInterestSettler::SettleFunding(
      kSymbol, mark_price, multiplier, 10'000, positions, cash);
  EXPECT_EQ(result.status, FundingStatus::kInsufficientBalance);
  EXPECT_EQ(result.accounts_settled, 0u);
  EXPECT_EQ(result.total_user_delta, 0);
  EXPECT_EQ(result.dust_delta, 0);
  EXPECT_EQ(result.total_paid, 0);
  EXPECT_EQ(result.total_received, 0);
  EXPECT_EQ(cash.GetWalletBalance(1), 1'000'000);
  EXPECT_EQ(cash.GetWalletBalance(2), kClearingScale);
  EXPECT_EQ(cash.dust_pool(), 0);
  EXPECT_EQ(cash.CashConservationDelta(), 0);
}

TEST(FundingSettlerTest, MissingCashAccountRejectedWithoutMutation) {
  const Price mark_price = 100 * kClearingScale + 1;
  const Amount multiplier = kClearingScale;

  PositionLedger positions;
  OpenMatchedPair(positions, kSymbol, 1, 2, 1, mark_price, multiplier);

  AccountCashLedger cash;
  ASSERT_EQ(cash.Deposit(1, kClearingScale), LedgerStatus::kOk);

  const auto result = FundingAndInterestSettler::SettleFunding(
      kSymbol, mark_price, multiplier, 10'000, positions, cash);
  EXPECT_EQ(result.status, FundingStatus::kAccountNotFound);
  EXPECT_EQ(result.accounts_settled, 0u);
  EXPECT_EQ(cash.GetWalletBalance(1), kClearingScale);
  EXPECT_EQ(cash.dust_pool(), 0);
  EXPECT_EQ(cash.CashConservationDelta(), 0);
}

TEST(FundingSettlerTest, RejectsInvalidParameters) {
  const Price mark_price = 100 * kClearingScale;
  const Amount multiplier = kClearingScale;

  PositionLedger positions;
  OpenMatchedPair(positions, kSymbol, 1, 2, 1, mark_price, multiplier);

  AccountCashLedger cash;
  ASSERT_EQ(cash.Deposit(1, kClearingScale), LedgerStatus::kOk);
  ASSERT_EQ(cash.Deposit(2, kClearingScale), LedgerStatus::kOk);

  const auto expect_status = [&](Price price, Amount mult,
                                 std::int64_t rate, FundingStatus expected) {
    const auto result = FundingAndInterestSettler::SettleFunding(
        kSymbol, price, mult, rate, positions, cash);
    EXPECT_EQ(result.status, expected);
    EXPECT_EQ(result.accounts_settled, 0u);
    EXPECT_EQ(cash.GetWalletBalance(1), kClearingScale);
    EXPECT_EQ(cash.GetWalletBalance(2), kClearingScale);
    EXPECT_EQ(cash.dust_pool(), 0);
    EXPECT_EQ(cash.CashConservationDelta(), 0);
  };

  expect_status(0, multiplier, 10'000, FundingStatus::kInvalidPrice);
  expect_status(-1, multiplier, 10'000, FundingStatus::kInvalidPrice);
  expect_status(mark_price, 0, 10'000, FundingStatus::kInvalidMultiplier);
  expect_status(mark_price, -1, 10'000, FundingStatus::kInvalidMultiplier);
  expect_status(mark_price, multiplier, kClearingScale,
                FundingStatus::kInvalidRate);
  expect_status(mark_price, multiplier, -kClearingScale,
                FundingStatus::kInvalidRate);
  expect_status(mark_price, multiplier,
                std::numeric_limits<std::int64_t>::max(),
                FundingStatus::kInvalidRate);
  expect_status(mark_price, multiplier,
                std::numeric_limits<std::int64_t>::min(),
                FundingStatus::kInvalidRate);
}

TEST(FundingSettlerTest, OverflowRejectedWithoutMutation) {
  const Price fill_price = kClearingScale;
  const Amount multiplier = kClearingScale;

  PositionLedger positions;
  OpenMatchedPair(positions, kSymbol, 1, 2, 1, fill_price, multiplier);

  AccountCashLedger cash;
  ASSERT_EQ(cash.Deposit(1, kClearingScale), LedgerStatus::kOk);
  ASSERT_EQ(cash.Deposit(2, kClearingScale), LedgerStatus::kOk);

  const Price huge_price = std::numeric_limits<Price>::max();
  const Amount huge_mult = std::numeric_limits<Amount>::max();
  const auto result = FundingAndInterestSettler::SettleFunding(
      kSymbol, huge_price, huge_mult, 1'000'000, positions, cash);
  EXPECT_EQ(result.status, FundingStatus::kOverflow);
  EXPECT_EQ(result.accounts_settled, 0u);
  EXPECT_EQ(cash.GetWalletBalance(1), kClearingScale);
  EXPECT_EQ(cash.GetWalletBalance(2), kClearingScale);
  EXPECT_EQ(cash.dust_pool(), 0);
  EXPECT_EQ(cash.CashConservationDelta(), 0);
}

TEST(FundingSettlerTest, MarginInterestRoundsUpIntoInterestPool) {
  AccountCashLedger cash;
  ASSERT_EQ(cash.Deposit(1, kClearingScale), LedgerStatus::kOk);

  // (100 * 1e8 + 1) * 10'000 / 1e8 = 1'000'000.0001 -> rounds up to 1'000'001.
  const Int128 principal = static_cast<Int128>(100) * kClearingScale + 1;
  const auto result = FundingAndInterestSettler::SettleMarginInterest(
      1, principal, 10'000, cash);
  EXPECT_EQ(result.status, FundingStatus::kOk);
  EXPECT_EQ(result.interest_charged, 1'000'001);
  EXPECT_EQ(cash.GetWalletBalance(1),
            static_cast<Amount>(kClearingScale - 1'000'001));
  EXPECT_EQ(cash.interest_pool(), 1'000'001);
  EXPECT_EQ(cash.dust_pool(), 0);
  EXPECT_EQ(cash.fee_pool(), 0);
  EXPECT_EQ(cash.CashConservationDelta(), 0);

  // Exact product does not round up.
  ASSERT_EQ(cash.Deposit(2, kClearingScale), LedgerStatus::kOk);
  const auto exact = FundingAndInterestSettler::SettleMarginInterest(
      2, static_cast<Int128>(100) * kClearingScale, 10'000, cash);
  EXPECT_EQ(exact.status, FundingStatus::kOk);
  EXPECT_EQ(exact.interest_charged, 1'000'000);
  EXPECT_EQ(cash.GetWalletBalance(2),
            static_cast<Amount>(kClearingScale - 1'000'000));
  EXPECT_EQ(cash.interest_pool(), 2'000'001);
  EXPECT_EQ(cash.CashConservationDelta(), 0);
}

TEST(FundingSettlerTest, MarginInterestZeroAmountsAreNoOps) {
  AccountCashLedger cash;
  ASSERT_EQ(cash.Deposit(1, 100), LedgerStatus::kOk);

  const auto zero_principal = FundingAndInterestSettler::SettleMarginInterest(
      1, 0, 5'000, cash);
  EXPECT_EQ(zero_principal.status, FundingStatus::kOk);
  EXPECT_EQ(zero_principal.interest_charged, 0);

  const auto zero_rate = FundingAndInterestSettler::SettleMarginInterest(
      1, 12'345, 0, cash);
  EXPECT_EQ(zero_rate.status, FundingStatus::kOk);
  EXPECT_EQ(zero_rate.interest_charged, 0);

  EXPECT_EQ(cash.GetWalletBalance(1), 100);
  EXPECT_EQ(cash.interest_pool(), 0);
  EXPECT_EQ(cash.CashConservationDelta(), 0);
}

TEST(FundingSettlerTest, MarginInterestRejectsInvalidInputs) {
  AccountCashLedger cash;
  ASSERT_EQ(cash.Deposit(1, 100), LedgerStatus::kOk);

  const auto negative_principal =
      FundingAndInterestSettler::SettleMarginInterest(1, -1, 10'000, cash);
  EXPECT_EQ(negative_principal.status, FundingStatus::kInvalidAmount);
  EXPECT_EQ(negative_principal.interest_charged, 0);

  const auto negative_rate =
      FundingAndInterestSettler::SettleMarginInterest(1, 100, -1, cash);
  EXPECT_EQ(negative_rate.status, FundingStatus::kInvalidRate);
  EXPECT_EQ(negative_rate.interest_charged, 0);

  const auto out_of_range_rate =
      FundingAndInterestSettler::SettleMarginInterest(1, 100, kClearingScale,
                                                      cash);
  EXPECT_EQ(out_of_range_rate.status, FundingStatus::kInvalidRate);
  EXPECT_EQ(out_of_range_rate.interest_charged, 0);

  const auto unknown_account =
      FundingAndInterestSettler::SettleMarginInterest(2, 100, 10'000, cash);
  EXPECT_EQ(unknown_account.status, FundingStatus::kAccountNotFound);
  EXPECT_EQ(unknown_account.interest_charged, 0);

  // Interest 1'000'001 exceeds the 100-unit wallet balance.
  const auto insufficient = FundingAndInterestSettler::SettleMarginInterest(
      1, static_cast<Int128>(100) * kClearingScale + 1, 10'000, cash);
  EXPECT_EQ(insufficient.status, FundingStatus::kInsufficientBalance);
  EXPECT_EQ(insufficient.interest_charged, 0);

  const auto product_overflow =
      FundingAndInterestSettler::SettleMarginInterest(1, kInt128Max, 2, cash);
  EXPECT_EQ(product_overflow.status, FundingStatus::kOverflow);
  EXPECT_EQ(product_overflow.interest_charged, 0);

  const auto narrow_overflow =
      FundingAndInterestSettler::SettleMarginInterest(1, kInt128Max, 1, cash);
  EXPECT_EQ(narrow_overflow.status, FundingStatus::kOverflow);
  EXPECT_EQ(narrow_overflow.interest_charged, 0);

  EXPECT_EQ(cash.GetWalletBalance(1), 100);
  EXPECT_EQ(cash.interest_pool(), 0);
  EXPECT_EQ(cash.CashConservationDelta(), 0);
}

TEST(ApplyFundingBatchTest, AppliesBalancedBatchAndPreservesConservation) {
  AccountCashLedger cash;
  ASSERT_EQ(cash.Deposit(1, 1000), LedgerStatus::kOk);
  ASSERT_EQ(cash.Deposit(2, 500), LedgerStatus::kOk);

  EXPECT_EQ(cash.ApplyFundingBatch({{1, -300}, {2, 299}}, 1),
            LedgerStatus::kOk);
  EXPECT_EQ(cash.GetWalletBalance(1), 700);
  EXPECT_EQ(cash.GetWalletBalance(2), 799);
  EXPECT_EQ(cash.dust_pool(), 1);
  EXPECT_EQ(cash.CashConservationDelta(), 0);

  EXPECT_EQ(cash.ApplyFundingBatch({}, 0), LedgerStatus::kOk);
  EXPECT_EQ(cash.CashConservationDelta(), 0);
}

TEST(ApplyFundingBatchTest, RejectsUnbalancedBatchWithoutMutation) {
  AccountCashLedger cash;
  ASSERT_EQ(cash.Deposit(1, 1000), LedgerStatus::kOk);
  ASSERT_EQ(cash.Deposit(2, 500), LedgerStatus::kOk);

  EXPECT_EQ(cash.ApplyFundingBatch({{1, -300}, {2, 299}}, 0),
            LedgerStatus::kInvalidAmount);
  EXPECT_EQ(cash.ApplyFundingBatch({{1, -300}, {2, 299}}, 2),
            LedgerStatus::kInvalidAmount);
  EXPECT_EQ(cash.ApplyFundingBatch({}, 1), LedgerStatus::kInvalidAmount);
  EXPECT_EQ(cash.GetWalletBalance(1), 1000);
  EXPECT_EQ(cash.GetWalletBalance(2), 500);
  EXPECT_EQ(cash.dust_pool(), 0);
  EXPECT_EQ(cash.CashConservationDelta(), 0);
}

TEST(ApplyFundingBatchTest, RejectsUnknownAccountAtomically) {
  AccountCashLedger cash;
  ASSERT_EQ(cash.Deposit(1, 1000), LedgerStatus::kOk);

  EXPECT_EQ(cash.ApplyFundingBatch({{1, -100}, {3, 99}}, 1),
            LedgerStatus::kAccountNotFound);
  EXPECT_EQ(cash.GetWalletBalance(1), 1000);
  EXPECT_EQ(cash.dust_pool(), 0);
  EXPECT_EQ(cash.CashConservationDelta(), 0);
}

TEST(ApplyFundingBatchTest, RejectsInsufficientBalanceAtomically) {
  AccountCashLedger cash;
  ASSERT_EQ(cash.Deposit(1, 100), LedgerStatus::kOk);
  ASSERT_EQ(cash.Deposit(2, 100), LedgerStatus::kOk);

  // Account 1's payment exceeds its balance; account 2 must not be credited.
  EXPECT_EQ(cash.ApplyFundingBatch({{2, 100}, {1, -101}}, 1),
            LedgerStatus::kInsufficientBalance);
  EXPECT_EQ(cash.GetWalletBalance(1), 100);
  EXPECT_EQ(cash.GetWalletBalance(2), 100);
  EXPECT_EQ(cash.dust_pool(), 0);
  EXPECT_EQ(cash.CashConservationDelta(), 0);
}

TEST(ApplyFundingBatchTest, AccumulatesDuplicateAccountsBeforeValidation) {
  AccountCashLedger cash;
  ASSERT_EQ(cash.Deposit(1, 200), LedgerStatus::kOk);
  ASSERT_EQ(cash.Deposit(2, 100), LedgerStatus::kOk);

  EXPECT_EQ(cash.ApplyFundingBatch({{1, -60}, {1, -50}, {2, 100}}, 10),
            LedgerStatus::kOk);
  EXPECT_EQ(cash.GetWalletBalance(1), 90);
  EXPECT_EQ(cash.GetWalletBalance(2), 200);
  EXPECT_EQ(cash.dust_pool(), 10);
  EXPECT_EQ(cash.CashConservationDelta(), 0);

  // Combined deductions (-60 + -50 = -110) exceed the 90 balance.
  EXPECT_EQ(cash.ApplyFundingBatch({{1, -60}, {1, -50}, {2, 109}}, 1),
            LedgerStatus::kInsufficientBalance);
  EXPECT_EQ(cash.GetWalletBalance(1), 90);
  EXPECT_EQ(cash.GetWalletBalance(2), 200);
  EXPECT_EQ(cash.dust_pool(), 10);
  EXPECT_EQ(cash.CashConservationDelta(), 0);
}

TEST(ApplyFundingBatchTest, OppositeSignDuplicatesNetCleanly) {
  AccountCashLedger cash;
  ASSERT_EQ(cash.Deposit(1, 100), LedgerStatus::kOk);

  EXPECT_EQ(cash.ApplyFundingBatch({{1, -150}, {1, 150}}, 0),
            LedgerStatus::kOk);
  EXPECT_EQ(cash.GetWalletBalance(1), 100);
  EXPECT_EQ(cash.dust_pool(), 0);
  EXPECT_EQ(cash.CashConservationDelta(), 0);
}

TEST(ApplyFundingBatchTest, RejectsWalletAndDustOverflowAtomically) {
  AccountCashLedger cash;
  const Amount max_amount = std::numeric_limits<Amount>::max();
  ASSERT_EQ(cash.Deposit(1, 1000), LedgerStatus::kOk);
  ASSERT_EQ(cash.Deposit(2, max_amount), LedgerStatus::kOk);

  EXPECT_EQ(cash.ApplyFundingBatch({{1, -1}, {2, 1}}, 0),
            LedgerStatus::kOverflow);
  EXPECT_EQ(cash.GetWalletBalance(1), 1000);
  EXPECT_EQ(cash.GetWalletBalance(2), max_amount);
  EXPECT_EQ(cash.dust_pool(), 0);
  EXPECT_EQ(cash.CashConservationDelta(), 0);

  AccountCashLedger dust_cash;
  ASSERT_EQ(dust_cash.Deposit(1, 100), LedgerStatus::kOk);
  ASSERT_EQ(dust_cash.AdjustDustPool(max_amount), LedgerStatus::kOk);
  EXPECT_EQ(dust_cash.ApplyFundingBatch({{1, -1}}, 1),
            LedgerStatus::kOverflow);
  EXPECT_EQ(dust_cash.GetWalletBalance(1), 100);
  EXPECT_EQ(dust_cash.dust_pool(), max_amount);
}

}  // namespace
