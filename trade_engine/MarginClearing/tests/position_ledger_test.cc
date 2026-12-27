#include <gtest/gtest.h>

#include <cstdint>
#include <limits>

#include "margin/position_ledger.h"
#include "margin/types.h"

namespace {

using margin::AccountId;
using margin::Amount;
using margin::FillResult;
using margin::Int128;
using margin::kClearingScale;
using margin::MarginMode;
using margin::Position;
using margin::PositionKey;
using margin::PositionLedger;
using margin::PositionStatus;
using margin::Price;
using margin::Qty;
using margin::SymbolId;

constexpr Qty kMaxQty = std::numeric_limits<Qty>::max();
constexpr Qty kMinQty = std::numeric_limits<Qty>::min();

TEST(PositionLedgerTest, OpenLongAndShortPositions) {
  PositionLedger ledger;
  const Price price_long = 100 * kClearingScale;
  const Price price_short = 50 * kClearingScale;

  const FillResult long_result =
      ledger.ApplyFill(1, 42, 10, price_long, kClearingScale);
  EXPECT_EQ(long_result.status, PositionStatus::kOk);
  EXPECT_EQ(long_result.closed_abs_qty, 0);
  EXPECT_EQ(long_result.opened_abs_qty, 10);
  EXPECT_EQ(long_result.realized_pnl, 0);
  EXPECT_FALSE(long_result.reversed);
  EXPECT_FALSE(long_result.position_closed);

  const Position* long_pos = ledger.FindPosition(1, 42);
  ASSERT_NE(long_pos, nullptr);
  EXPECT_EQ(long_pos->account_id, 1u);
  EXPECT_EQ(long_pos->symbol_id, 42u);
  EXPECT_EQ(long_pos->margin_mode, MarginMode::kCross);
  EXPECT_EQ(long_pos->signed_qty, 10);
  EXPECT_EQ(long_pos->entry_price, price_long);
  EXPECT_EQ(long_pos->isolated_margin, 0);

  const Amount mult = 2 * kClearingScale;
  const FillResult short_result =
      ledger.ApplyFill(2, 42, -6, price_short, mult, MarginMode::kIsolated);
  EXPECT_EQ(short_result.status, PositionStatus::kOk);
  EXPECT_EQ(short_result.closed_abs_qty, 0);
  EXPECT_EQ(short_result.opened_abs_qty, 6);
  EXPECT_EQ(short_result.realized_pnl, 0);

  const Position* short_pos = ledger.FindPosition(2, 42);
  ASSERT_NE(short_pos, nullptr);
  EXPECT_EQ(short_pos->margin_mode, MarginMode::kIsolated);
  EXPECT_EQ(short_pos->signed_qty, -6);
  EXPECT_EQ(short_pos->entry_price, price_short);
  EXPECT_EQ(short_pos->isolated_margin, 0);

  EXPECT_EQ(ledger.position_count(), 2u);
  EXPECT_EQ(ledger.indexed_symbol_count(), 1u);
  EXPECT_EQ(ledger.AffectedAccounts(42).size(), 2u);
  EXPECT_TRUE(ledger.AffectedAccounts(42).contains(1));
  EXPECT_TRUE(ledger.AffectedAccounts(42).contains(2));
  EXPECT_EQ(ledger.SumSignedQty(42), Int128{4});
  EXPECT_EQ(ledger.FindPosition(1, 99), nullptr);
}

TEST(PositionLedgerTest, AddLongWeightedAverageRoundsUp) {
  PositionLedger ledger;
  ASSERT_EQ(ledger
                .ApplyFill(1, 1, 2, 100 * kClearingScale, kClearingScale)
                .status,
            PositionStatus::kOk);

  // (2 * 100e8 + 1 * 101e8) / 3 = 10,033,333,333.33... -> long rounds up.
  const FillResult result =
      ledger.ApplyFill(1, 1, 1, 101 * kClearingScale, kClearingScale);
  ASSERT_EQ(result.status, PositionStatus::kOk);
  EXPECT_EQ(result.opened_abs_qty, 1);
  EXPECT_EQ(result.closed_abs_qty, 0);
  EXPECT_EQ(result.realized_pnl, 0);
  EXPECT_FALSE(result.reversed);
  EXPECT_FALSE(result.position_closed);

  const Position* pos = ledger.FindPosition(1, 1);
  ASSERT_NE(pos, nullptr);
  EXPECT_EQ(pos->signed_qty, 3);
  EXPECT_EQ(pos->entry_price, 10'033'333'334);
  EXPECT_EQ(ledger.position_count(), 1u);
  EXPECT_EQ(ledger.indexed_symbol_count(), 1u);
  EXPECT_EQ(ledger.AffectedAccounts(1).size(), 1u);
}

TEST(PositionLedgerTest, AddShortWeightedAverageRoundsDown) {
  PositionLedger ledger;
  ASSERT_EQ(ledger
                .ApplyFill(1, 1, -2, 100 * kClearingScale, kClearingScale)
                .status,
            PositionStatus::kOk);

  // (2 * 100e8 + 1 * 101e8) / 3 = 10,033,333,333.33... -> short rounds down.
  const FillResult result =
      ledger.ApplyFill(1, 1, -1, 101 * kClearingScale, kClearingScale);
  ASSERT_EQ(result.status, PositionStatus::kOk);
  EXPECT_EQ(result.opened_abs_qty, 1);
  EXPECT_EQ(result.closed_abs_qty, 0);
  EXPECT_EQ(result.realized_pnl, 0);

  const Position* pos = ledger.FindPosition(1, 1);
  ASSERT_NE(pos, nullptr);
  EXPECT_EQ(pos->signed_qty, -3);
  EXPECT_EQ(pos->entry_price, 10'033'333'333);
  EXPECT_EQ(ledger.AffectedAccounts(1).size(), 1u);
}

TEST(PositionLedgerTest, PartialCloseLongProfitAndLoss) {
  PositionLedger ledger;
  ASSERT_EQ(ledger
                .ApplyFill(1, 1, 10, 100 * kClearingScale, kClearingScale)
                .status,
            PositionStatus::kOk);

  // Profit: 4 * (110 - 100) * 1e8 / 1e8 = 4e9.
  const FillResult profit =
      ledger.ApplyFill(1, 1, -4, 110 * kClearingScale, kClearingScale);
  ASSERT_EQ(profit.status, PositionStatus::kOk);
  EXPECT_EQ(profit.closed_abs_qty, 4);
  EXPECT_EQ(profit.opened_abs_qty, 0);
  EXPECT_EQ(profit.realized_pnl, 4'000'000'000);
  EXPECT_FALSE(profit.reversed);
  EXPECT_FALSE(profit.position_closed);

  const Position* pos = ledger.FindPosition(1, 1);
  ASSERT_NE(pos, nullptr);
  EXPECT_EQ(pos->signed_qty, 6);
  EXPECT_EQ(pos->entry_price, 100 * kClearingScale);
  EXPECT_EQ(ledger.AffectedAccounts(1).size(), 1u);
  EXPECT_TRUE(ledger.AffectedAccounts(1).contains(1));
  EXPECT_EQ(ledger.position_count(), 1u);
  EXPECT_EQ(ledger.indexed_symbol_count(), 1u);
  EXPECT_EQ(ledger.SumSignedQty(1), Int128{6});

  // Loss: -2 * (90 - 100) * 1e8 / 1e8 = -2e9.
  const FillResult loss =
      ledger.ApplyFill(1, 1, -2, 90 * kClearingScale, kClearingScale);
  ASSERT_EQ(loss.status, PositionStatus::kOk);
  EXPECT_EQ(loss.closed_abs_qty, 2);
  EXPECT_EQ(loss.opened_abs_qty, 0);
  EXPECT_EQ(loss.realized_pnl, -2'000'000'000);
  EXPECT_FALSE(loss.position_closed);

  pos = ledger.FindPosition(1, 1);
  ASSERT_NE(pos, nullptr);
  EXPECT_EQ(pos->signed_qty, 4);
  EXPECT_EQ(pos->entry_price, 100 * kClearingScale);
}

TEST(PositionLedgerTest, PartialCloseRespectsContractMultiplier) {
  PositionLedger ledger;
  const Amount mult = 10 * kClearingScale;
  ASSERT_EQ(
      ledger.ApplyFill(1, 1, 2, 100 * kClearingScale, mult).status,
      PositionStatus::kOk);

  // 1 * 10e8 * (105 - 100)e8 / 1e8 = 5e9.
  const FillResult result =
      ledger.ApplyFill(1, 1, -1, 105 * kClearingScale, mult);
  ASSERT_EQ(result.status, PositionStatus::kOk);
  EXPECT_EQ(result.closed_abs_qty, 1);
  EXPECT_EQ(result.realized_pnl, 5'000'000'000);
  const Position* pos = ledger.FindPosition(1, 1);
  ASSERT_NE(pos, nullptr);
  EXPECT_EQ(pos->signed_qty, 1);
  EXPECT_EQ(pos->entry_price, 100 * kClearingScale);
}

TEST(PositionLedgerTest, PartialCloseShortProfitAndLoss) {
  PositionLedger ledger;
  ASSERT_EQ(ledger
                .ApplyFill(1, 1, -5, 100 * kClearingScale, kClearingScale)
                .status,
            PositionStatus::kOk);

  // Short profits when price falls: (-1) * 2 * (90 - 100)e8 = +2e9.
  const FillResult profit =
      ledger.ApplyFill(1, 1, 2, 90 * kClearingScale, kClearingScale);
  ASSERT_EQ(profit.status, PositionStatus::kOk);
  EXPECT_EQ(profit.closed_abs_qty, 2);
  EXPECT_EQ(profit.opened_abs_qty, 0);
  EXPECT_EQ(profit.realized_pnl, 2'000'000'000);
  EXPECT_FALSE(profit.reversed);
  EXPECT_FALSE(profit.position_closed);

  const Position* pos = ledger.FindPosition(1, 1);
  ASSERT_NE(pos, nullptr);
  EXPECT_EQ(pos->signed_qty, -3);
  EXPECT_EQ(pos->entry_price, 100 * kClearingScale);

  // Short loses when price rises: (-1) * 1 * (105 - 100)e8 = -5e8.
  const FillResult loss =
      ledger.ApplyFill(1, 1, 1, 105 * kClearingScale, kClearingScale);
  ASSERT_EQ(loss.status, PositionStatus::kOk);
  EXPECT_EQ(loss.closed_abs_qty, 1);
  EXPECT_EQ(loss.realized_pnl, -500'000'000);
  EXPECT_FALSE(loss.position_closed);

  pos = ledger.FindPosition(1, 1);
  ASSERT_NE(pos, nullptr);
  EXPECT_EQ(pos->signed_qty, -2);
  EXPECT_EQ(pos->entry_price, 100 * kClearingScale);
  EXPECT_EQ(ledger.SumSignedQty(1), Int128{-2});
  EXPECT_TRUE(ledger.AffectedAccounts(1).contains(1));
}

TEST(PositionLedgerTest, FullCloseRemovesPositionAndIndexEntry) {
  PositionLedger ledger;
  ASSERT_EQ(ledger
                .ApplyFill(1, 1, 10, 100 * kClearingScale, kClearingScale)
                .status,
            PositionStatus::kOk);
  ASSERT_EQ(ledger
                .ApplyFill(2, 1, 5, 100 * kClearingScale, kClearingScale)
                .status,
            PositionStatus::kOk);
  ASSERT_EQ(ledger
                .ApplyFill(1, 2, 7, 50 * kClearingScale, kClearingScale)
                .status,
            PositionStatus::kOk);
  ASSERT_EQ(ledger.position_count(), 3u);
  ASSERT_EQ(ledger.indexed_symbol_count(), 2u);

  // Close account 1's symbol 1 position: symbol bucket remains for account 2.
  const FillResult close_one =
      ledger.ApplyFill(1, 1, -10, 105 * kClearingScale, kClearingScale);
  ASSERT_EQ(close_one.status, PositionStatus::kOk);
  EXPECT_EQ(close_one.closed_abs_qty, 10);
  EXPECT_EQ(close_one.opened_abs_qty, 0);
  EXPECT_EQ(close_one.realized_pnl, 5'000'000'000);
  EXPECT_FALSE(close_one.reversed);
  EXPECT_TRUE(close_one.position_closed);

  EXPECT_EQ(ledger.FindPosition(1, 1), nullptr);
  EXPECT_EQ(ledger.position_count(), 2u);
  EXPECT_EQ(ledger.indexed_symbol_count(), 2u);
  EXPECT_EQ(ledger.AffectedAccounts(1).size(), 1u);
  EXPECT_FALSE(ledger.AffectedAccounts(1).contains(1));
  EXPECT_TRUE(ledger.AffectedAccounts(1).contains(2));
  EXPECT_EQ(ledger.SumSignedQty(1), Int128{5});
  ASSERT_NE(ledger.FindPosition(1, 2), nullptr);
  EXPECT_EQ(ledger.FindPosition(1, 2)->signed_qty, 7);

  // Closing the last position for symbol 1 removes the empty symbol bucket.
  const FillResult close_two =
      ledger.ApplyFill(2, 1, -5, 90 * kClearingScale, kClearingScale);
  ASSERT_EQ(close_two.status, PositionStatus::kOk);
  EXPECT_EQ(close_two.realized_pnl, -5'000'000'000);
  EXPECT_TRUE(close_two.position_closed);

  EXPECT_EQ(ledger.FindPosition(2, 1), nullptr);
  EXPECT_EQ(ledger.position_count(), 1u);
  EXPECT_EQ(ledger.indexed_symbol_count(), 1u);
  EXPECT_TRUE(ledger.AffectedAccounts(1).empty());
  EXPECT_EQ(ledger.SumSignedQty(1), Int128{0});
  EXPECT_TRUE(ledger.AffectedAccounts(12345).empty());

  // Close the remaining position on symbol 2.
  ASSERT_EQ(ledger
                .ApplyFill(1, 2, -7, 60 * kClearingScale, kClearingScale)
                .realized_pnl,
            7'000'000'000);
  EXPECT_EQ(ledger.position_count(), 0u);
  EXPECT_EQ(ledger.indexed_symbol_count(), 0u);
  EXPECT_TRUE(ledger.AffectedAccounts(2).empty());
}

TEST(PositionLedgerTest, ReverseSplitLongToShortTwoStep) {
  PositionLedger ledger;
  ASSERT_EQ(ledger
                .ApplyFill(1, 1, 4, 100 * kClearingScale, kClearingScale)
                .status,
            PositionStatus::kOk);

  // Step A closes 4 long at 120 -> 4 * 20e8 = 80e8. Step B opens -6 at 120.
  const FillResult result =
      ledger.ApplyFill(1, 1, -10, 120 * kClearingScale, kClearingScale);
  ASSERT_EQ(result.status, PositionStatus::kOk);
  EXPECT_EQ(result.closed_abs_qty, 4);
  EXPECT_EQ(result.opened_abs_qty, 6);
  EXPECT_EQ(result.realized_pnl, 8'000'000'000);
  EXPECT_TRUE(result.reversed);
  EXPECT_FALSE(result.position_closed);

  const Position* pos = ledger.FindPosition(1, 1);
  ASSERT_NE(pos, nullptr);
  EXPECT_EQ(pos->signed_qty, -6);
  EXPECT_EQ(pos->entry_price, 120 * kClearingScale);
  EXPECT_EQ(pos->margin_mode, MarginMode::kCross);
  EXPECT_EQ(pos->isolated_margin, 0);
  EXPECT_EQ(ledger.position_count(), 1u);
  EXPECT_EQ(ledger.indexed_symbol_count(), 1u);
  EXPECT_EQ(ledger.AffectedAccounts(1).size(), 1u);
  EXPECT_TRUE(ledger.AffectedAccounts(1).contains(1));
  EXPECT_EQ(ledger.SumSignedQty(1), Int128{-6});

  // The new short leg closes independently at its 120 entry.
  const FillResult close_new =
      ledger.ApplyFill(1, 1, 6, 110 * kClearingScale, kClearingScale);
  ASSERT_EQ(close_new.status, PositionStatus::kOk);
  EXPECT_EQ(close_new.closed_abs_qty, 6);
  EXPECT_EQ(close_new.realized_pnl, 6'000'000'000);
  EXPECT_TRUE(close_new.position_closed);
  EXPECT_FALSE(close_new.reversed);
  EXPECT_EQ(ledger.FindPosition(1, 1), nullptr);
  EXPECT_EQ(ledger.position_count(), 0u);
  EXPECT_EQ(ledger.indexed_symbol_count(), 0u);
  EXPECT_TRUE(ledger.AffectedAccounts(1).empty());
  EXPECT_EQ(ledger.SumSignedQty(1), Int128{0});
}

TEST(PositionLedgerTest, ReverseSplitShortToLongTwoStep) {
  PositionLedger ledger;
  ASSERT_EQ(ledger
                .ApplyFill(2, 3, -3, 200 * kClearingScale, kClearingScale)
                .status,
            PositionStatus::kOk);

  // Step A closes 3 short at 180 -> (-1) * 3 * (-20e8) = +60e8.
  // Step B opens +4 at 180.
  const FillResult result =
      ledger.ApplyFill(2, 3, 7, 180 * kClearingScale, kClearingScale);
  ASSERT_EQ(result.status, PositionStatus::kOk);
  EXPECT_EQ(result.closed_abs_qty, 3);
  EXPECT_EQ(result.opened_abs_qty, 4);
  EXPECT_EQ(result.realized_pnl, 6'000'000'000);
  EXPECT_TRUE(result.reversed);
  EXPECT_FALSE(result.position_closed);

  const Position* pos = ledger.FindPosition(2, 3);
  ASSERT_NE(pos, nullptr);
  EXPECT_EQ(pos->signed_qty, 4);
  EXPECT_EQ(pos->entry_price, 180 * kClearingScale);
  EXPECT_EQ(pos->margin_mode, MarginMode::kCross);
  EXPECT_EQ(ledger.position_count(), 1u);
  EXPECT_EQ(ledger.indexed_symbol_count(), 1u);
  EXPECT_EQ(ledger.AffectedAccounts(3).size(), 1u);
  EXPECT_TRUE(ledger.AffectedAccounts(3).contains(2));
  EXPECT_EQ(ledger.SumSignedQty(3), Int128{4});
}

TEST(PositionLedgerTest, ReverseSplitPreservesIsolatedMarginAndMode) {
  PositionLedger ledger;
  ASSERT_EQ(ledger
                .ApplyFill(1, 1, 4, 100 * kClearingScale, kClearingScale,
                           MarginMode::kIsolated)
                .status,
            PositionStatus::kOk);
  ASSERT_TRUE(ledger.SetIsolatedMargin(1, 1, 50 * kClearingScale));

  const FillResult result =
      ledger.ApplyFill(1, 1, -10, 120 * kClearingScale, kClearingScale,
                       MarginMode::kIsolated);
  ASSERT_EQ(result.status, PositionStatus::kOk);
  EXPECT_TRUE(result.reversed);
  EXPECT_EQ(result.realized_pnl, 8'000'000'000);

  const Position* pos = ledger.FindPosition(1, 1);
  ASSERT_NE(pos, nullptr);
  EXPECT_EQ(pos->signed_qty, -6);
  EXPECT_EQ(pos->entry_price, 120 * kClearingScale);
  EXPECT_EQ(pos->margin_mode, MarginMode::kIsolated);
  EXPECT_EQ(pos->isolated_margin, 50 * kClearingScale);

  // Mode mismatch against the new leg is still rejected atomically.
  const FillResult mismatch =
      ledger.ApplyFill(1, 1, 1, 120 * kClearingScale, kClearingScale,
                       MarginMode::kCross);
  EXPECT_EQ(mismatch.status, PositionStatus::kModeMismatch);
  EXPECT_EQ(ledger.FindPosition(1, 1)->signed_qty, -6);
  EXPECT_EQ(ledger.FindPosition(1, 1)->isolated_margin, 50 * kClearingScale);
  EXPECT_TRUE(ledger.SetIsolatedMargin(1, 1, 25 * kClearingScale));
  EXPECT_EQ(ledger.FindPosition(1, 1)->isolated_margin, 25 * kClearingScale);
}

TEST(PositionLedgerTest, RealizedPnlRoundsDownConservatively) {
  // Profit: 99,999,999 / 1e8 floors to 0.
  {
    PositionLedger ledger;
    ASSERT_EQ(ledger.ApplyFill(1, 1, 1, kClearingScale, 1).status,
              PositionStatus::kOk);
    const FillResult result =
        ledger.ApplyFill(1, 1, -1, kClearingScale + 99'999'999, 1);
    ASSERT_EQ(result.status, PositionStatus::kOk);
    EXPECT_EQ(result.realized_pnl, 0);
    EXPECT_TRUE(result.position_closed);
  }
  // Loss: -99,999,999 / 1e8 floors to -1 (more negative than truncation).
  {
    PositionLedger ledger;
    ASSERT_EQ(ledger.ApplyFill(1, 1, 1, kClearingScale + 99'999'999, 1).status,
              PositionStatus::kOk);
    const FillResult result =
        ledger.ApplyFill(1, 1, -1, kClearingScale, 1);
    ASSERT_EQ(result.status, PositionStatus::kOk);
    EXPECT_EQ(result.realized_pnl, -1);
    EXPECT_TRUE(result.position_closed);
  }
  // Profit: 1.5 floors to 1.
  {
    PositionLedger ledger;
    ASSERT_EQ(ledger.ApplyFill(1, 1, 1, kClearingScale, 1).status,
              PositionStatus::kOk);
    const FillResult result =
        ledger.ApplyFill(1, 1, -1, kClearingScale + 150'000'000, 1);
    ASSERT_EQ(result.status, PositionStatus::kOk);
    EXPECT_EQ(result.realized_pnl, 1);
  }
  // Loss: -1.5 floors to -2.
  {
    PositionLedger ledger;
    ASSERT_EQ(ledger.ApplyFill(1, 1, 1, kClearingScale + 150'000'000, 1).status,
              PositionStatus::kOk);
    const FillResult result =
        ledger.ApplyFill(1, 1, -1, kClearingScale, 1);
    ASSERT_EQ(result.status, PositionStatus::kOk);
    EXPECT_EQ(result.realized_pnl, -2);
  }
}

TEST(PositionLedgerTest, RejectsInvalidInputsAtomically) {
  PositionLedger ledger;
  const Price price = 100 * kClearingScale;

  EXPECT_EQ(ledger.ApplyFill(1, 1, 0, price, kClearingScale).status,
            PositionStatus::kInvalidQty);
  EXPECT_EQ(ledger.ApplyFill(1, 1, 1, 0, kClearingScale).status,
            PositionStatus::kInvalidPrice);
  EXPECT_EQ(ledger.ApplyFill(1, 1, 1, -1, kClearingScale).status,
            PositionStatus::kInvalidPrice);
  EXPECT_EQ(ledger.ApplyFill(1, 1, 1, price, 0).status,
            PositionStatus::kInvalidMultiplier);
  EXPECT_EQ(ledger.ApplyFill(1, 1, 1, price, -5).status,
            PositionStatus::kInvalidMultiplier);
  EXPECT_EQ(ledger.ApplyFill(1, 1, 1, price, kClearingScale,
                             static_cast<MarginMode>(2))
                .status,
            PositionStatus::kModeMismatch);
  EXPECT_EQ(ledger.ApplyFill(1, 1, 1, price, kClearingScale,
                             static_cast<MarginMode>(255))
                .status,
            PositionStatus::kModeMismatch);
  EXPECT_EQ(ledger.position_count(), 0u);
  EXPECT_EQ(ledger.indexed_symbol_count(), 0u);
  EXPECT_TRUE(ledger.AffectedAccounts(1).empty());
  EXPECT_EQ(ledger.FindPosition(1, 1), nullptr);

  // Mode mismatch against an existing position leaves it untouched.
  ASSERT_EQ(
      ledger.ApplyFill(1, 1, 3, price, kClearingScale, MarginMode::kCross)
          .status,
      PositionStatus::kOk);
  EXPECT_EQ(ledger.ApplyFill(1, 1, -1, 101 * kClearingScale, kClearingScale,
                             MarginMode::kIsolated)
                .status,
            PositionStatus::kModeMismatch);
  EXPECT_EQ(ledger.ApplyFill(1, 1, -1, 101 * kClearingScale, kClearingScale,
                             static_cast<MarginMode>(7))
                .status,
            PositionStatus::kModeMismatch);
  const Position* pos = ledger.FindPosition(1, 1);
  ASSERT_NE(pos, nullptr);
  EXPECT_EQ(pos->signed_qty, 3);
  EXPECT_EQ(pos->entry_price, price);
  EXPECT_EQ(pos->margin_mode, MarginMode::kCross);
  EXPECT_EQ(ledger.position_count(), 1u);
  EXPECT_EQ(ledger.indexed_symbol_count(), 1u);
  EXPECT_EQ(ledger.SumSignedQty(1), Int128{3});

  // Fresh isolated position rejects cross fills.
  ASSERT_EQ(ledger
                .ApplyFill(2, 2, -2, price, kClearingScale,
                           MarginMode::kIsolated)
                .status,
            PositionStatus::kOk);
  EXPECT_EQ(ledger.ApplyFill(2, 2, 1, price, kClearingScale,
                             MarginMode::kCross)
                .status,
            PositionStatus::kModeMismatch);
  ASSERT_NE(ledger.FindPosition(2, 2), nullptr);
  EXPECT_EQ(ledger.FindPosition(2, 2)->signed_qty, -2);
}

TEST(PositionLedgerTest, RejectsQtyOverflowAtomically) {
  PositionLedger long_ledger;
  ASSERT_EQ(
      long_ledger.ApplyFill(1, 1, kMaxQty, 100 * kClearingScale, kClearingScale)
          .status,
      PositionStatus::kOk);
  EXPECT_EQ(
      long_ledger.ApplyFill(1, 1, 1, 100 * kClearingScale, kClearingScale)
          .status,
      PositionStatus::kOverflow);
  const Position* long_pos = long_ledger.FindPosition(1, 1);
  ASSERT_NE(long_pos, nullptr);
  EXPECT_EQ(long_pos->signed_qty, kMaxQty);
  EXPECT_EQ(long_pos->entry_price, 100 * kClearingScale);
  EXPECT_EQ(long_ledger.position_count(), 1u);
  EXPECT_EQ(long_ledger.SumSignedQty(1), static_cast<Int128>(kMaxQty));

  PositionLedger short_ledger;
  ASSERT_EQ(
      short_ledger.ApplyFill(1, 1, -1, 100 * kClearingScale, kClearingScale)
          .status,
      PositionStatus::kOk);
  EXPECT_EQ(
      short_ledger.ApplyFill(1, 1, kMinQty, 100 * kClearingScale, kClearingScale)
          .status,
      PositionStatus::kOverflow);
  const Position* short_pos = short_ledger.FindPosition(1, 1);
  ASSERT_NE(short_pos, nullptr);
  EXPECT_EQ(short_pos->signed_qty, -1);
  EXPECT_EQ(short_pos->entry_price, 100 * kClearingScale);
  EXPECT_EQ(short_ledger.position_count(), 1u);
  EXPECT_EQ(short_ledger.indexed_symbol_count(), 1u);
  EXPECT_EQ(short_ledger.SumSignedQty(1), Int128{-1});
}

TEST(PositionLedgerTest, Int64MinQtySafety) {
  // Opening with INT64_MIN cannot represent |qty| as Qty -> overflow, no state.
  {
    PositionLedger ledger;
    const FillResult result =
        ledger.ApplyFill(1, 1, kMinQty, 100 * kClearingScale, kClearingScale);
    EXPECT_EQ(result.status, PositionStatus::kOverflow);
    EXPECT_EQ(ledger.position_count(), 0u);
    EXPECT_EQ(ledger.indexed_symbol_count(), 0u);
    EXPECT_EQ(ledger.FindPosition(1, 1), nullptr);
    EXPECT_EQ(ledger.SumSignedQty(1), Int128{0});
  }

  // A position may legitimately reach INT64_MIN via a same-direction add;
  // subsequent opposite-direction fills must not negate it in 64-bit math.
  {
    PositionLedger ledger;
    constexpr Qty kMinPlusOne = kMinQty + 1;
    ASSERT_EQ(
        ledger.ApplyFill(1, 1, -1, 100 * kClearingScale, kClearingScale).status,
        PositionStatus::kOk);

    const FillResult add =
        ledger.ApplyFill(1, 1, kMinPlusOne, 100 * kClearingScale, kClearingScale);
    ASSERT_EQ(add.status, PositionStatus::kOk);
    EXPECT_EQ(add.opened_abs_qty, kMaxQty);
    EXPECT_EQ(add.closed_abs_qty, 0);
    EXPECT_EQ(add.realized_pnl, 0);

    const Position* pos = ledger.FindPosition(1, 1);
    ASSERT_NE(pos, nullptr);
    EXPECT_EQ(pos->signed_qty, kMinQty);
    EXPECT_EQ(pos->entry_price, 100 * kClearingScale);
    EXPECT_EQ(ledger.SumSignedQty(1), static_cast<Int128>(kMinQty));

    // Partial close of 1 unit from an INT64_MIN short at 105e8: loss 5e8.
    const FillResult close =
        ledger.ApplyFill(1, 1, 1, 105 * kClearingScale, kClearingScale);
    ASSERT_EQ(close.status, PositionStatus::kOk);
    EXPECT_EQ(close.closed_abs_qty, 1);
    EXPECT_EQ(close.opened_abs_qty, 0);
    EXPECT_EQ(close.realized_pnl, -5 * kClearingScale);
    EXPECT_FALSE(close.reversed);
    EXPECT_FALSE(close.position_closed);
    EXPECT_EQ(ledger.FindPosition(1, 1)->signed_qty, kMinPlusOne);
    EXPECT_EQ(ledger.FindPosition(1, 1)->entry_price, 100 * kClearingScale);

    // Adding -2 would fall below INT64_MIN -> overflow, state unchanged.
    EXPECT_EQ(ledger.ApplyFill(1, 1, -2, 100 * kClearingScale, kClearingScale)
                  .status,
              PositionStatus::kOverflow);
    EXPECT_EQ(ledger.FindPosition(1, 1)->signed_qty, kMinPlusOne);
  }

  // Reverse-split with INT64_MIN as the opposite-direction fill is valid:
  // closing 1 long and opening 1 + INT64_MIN = -(INT64_MAX) short.
  {
    PositionLedger ledger;
    ASSERT_EQ(
        ledger.ApplyFill(1, 7, 1, 100 * kClearingScale, kClearingScale).status,
        PositionStatus::kOk);
    const FillResult result =
        ledger.ApplyFill(1, 7, kMinQty, 50 * kClearingScale, kClearingScale);
    ASSERT_EQ(result.status, PositionStatus::kOk);
    EXPECT_TRUE(result.reversed);
    EXPECT_FALSE(result.position_closed);
    EXPECT_EQ(result.closed_abs_qty, 1);
    EXPECT_EQ(result.opened_abs_qty, kMaxQty);
    EXPECT_EQ(result.realized_pnl, -50 * kClearingScale);

    const Position* pos = ledger.FindPosition(1, 7);
    ASSERT_NE(pos, nullptr);
    EXPECT_EQ(pos->signed_qty, kMinQty + 1);
    EXPECT_EQ(pos->entry_price, 50 * kClearingScale);
    EXPECT_EQ(ledger.SumSignedQty(7), static_cast<Int128>(kMinQty + 1));
    EXPECT_EQ(ledger.AffectedAccounts(7).size(), 1u);
  }
}

TEST(PositionLedgerTest, MultiSymbolMultiAccountIndexAndZeroSum) {
  PositionLedger ledger;
  ASSERT_EQ(ledger
                .ApplyFill(1, 7, 10, 100 * kClearingScale, kClearingScale)
                .status,
            PositionStatus::kOk);
  ASSERT_EQ(ledger
                .ApplyFill(2, 7, -10, 101 * kClearingScale, kClearingScale)
                .status,
            PositionStatus::kOk);
  ASSERT_EQ(ledger
                .ApplyFill(1, 8, 3, 50 * kClearingScale, kClearingScale)
                .status,
            PositionStatus::kOk);
  ASSERT_EQ(ledger
                .ApplyFill(3, 8, -3, 50 * kClearingScale, kClearingScale)
                .status,
            PositionStatus::kOk);
  ASSERT_EQ(ledger
                .ApplyFill(4, 9, 2, 10 * kClearingScale, kClearingScale)
                .status,
            PositionStatus::kOk);

  EXPECT_EQ(ledger.position_count(), 5u);
  EXPECT_EQ(ledger.indexed_symbol_count(), 3u);

  EXPECT_EQ(ledger.AffectedAccounts(7).size(), 2u);
  EXPECT_TRUE(ledger.AffectedAccounts(7).contains(1));
  EXPECT_TRUE(ledger.AffectedAccounts(7).contains(2));
  EXPECT_EQ(ledger.SumSignedQty(7), Int128{0});

  EXPECT_EQ(ledger.AffectedAccounts(8).size(), 2u);
  EXPECT_TRUE(ledger.AffectedAccounts(8).contains(1));
  EXPECT_TRUE(ledger.AffectedAccounts(8).contains(3));
  EXPECT_FALSE(ledger.AffectedAccounts(8).contains(2));
  EXPECT_EQ(ledger.SumSignedQty(8), Int128{0});

  EXPECT_EQ(ledger.AffectedAccounts(9).size(), 1u);
  EXPECT_TRUE(ledger.AffectedAccounts(9).contains(4));
  EXPECT_EQ(ledger.SumSignedQty(9), Int128{2});
  EXPECT_TRUE(ledger.AffectedAccounts(999).empty());

  ASSERT_NE(ledger.FindPosition(1, 7), nullptr);
  EXPECT_EQ(ledger.FindPosition(1, 7)->signed_qty, 10);
  ASSERT_NE(ledger.FindPosition(1, 8), nullptr);
  EXPECT_EQ(ledger.FindPosition(1, 8)->signed_qty, 3);

  // Same account adding to the same symbol must not duplicate the index entry.
  ASSERT_EQ(ledger
                .ApplyFill(1, 7, 2, 102 * kClearingScale, kClearingScale)
                .status,
            PositionStatus::kOk);
  EXPECT_EQ(ledger.position_count(), 5u);
  EXPECT_EQ(ledger.AffectedAccounts(7).size(), 2u);
  EXPECT_EQ(ledger.SumSignedQty(7), Int128{2});

  // Closing account 2 removes only that account from symbol 7's bucket.
  const FillResult close_two =
      ledger.ApplyFill(2, 7, 10, 100 * kClearingScale, kClearingScale);
  ASSERT_EQ(close_two.status, PositionStatus::kOk);
  EXPECT_EQ(close_two.realized_pnl, 10 * kClearingScale);
  EXPECT_TRUE(close_two.position_closed);
  EXPECT_EQ(ledger.AffectedAccounts(7).size(), 1u);
  EXPECT_TRUE(ledger.AffectedAccounts(7).contains(1));
  EXPECT_FALSE(ledger.AffectedAccounts(7).contains(2));
  EXPECT_EQ(ledger.SumSignedQty(7), Int128{12});
  EXPECT_EQ(ledger.position_count(), 4u);
  EXPECT_EQ(ledger.indexed_symbol_count(), 3u);

  // Closing account 1 empties symbol 7's bucket entirely.
  ASSERT_EQ(ledger
                .ApplyFill(1, 7, -12, 100 * kClearingScale, kClearingScale)
                .status,
            PositionStatus::kOk);
  EXPECT_TRUE(ledger.AffectedAccounts(7).empty());
  EXPECT_EQ(ledger.SumSignedQty(7), Int128{0});
  EXPECT_EQ(ledger.position_count(), 3u);
  EXPECT_EQ(ledger.indexed_symbol_count(), 2u);
  EXPECT_EQ(ledger.FindPosition(1, 7), nullptr);
  ASSERT_NE(ledger.FindPosition(1, 8), nullptr);
  EXPECT_EQ(ledger.FindPosition(1, 8)->signed_qty, 3);
  EXPECT_EQ(ledger.SumSignedQty(8), Int128{0});
  EXPECT_EQ(ledger.SumSignedQty(9), Int128{2});
}

TEST(PositionLedgerTest, SetIsolatedMarginValidation) {
  PositionLedger ledger;
  EXPECT_FALSE(ledger.SetIsolatedMargin(1, 1, 10));

  ASSERT_EQ(ledger
                .ApplyFill(1, 1, 5, 100 * kClearingScale, kClearingScale,
                           MarginMode::kCross)
                .status,
            PositionStatus::kOk);
  EXPECT_FALSE(ledger.SetIsolatedMargin(1, 1, 10));
  EXPECT_EQ(ledger.FindPosition(1, 1)->isolated_margin, 0);

  ASSERT_EQ(ledger
                .ApplyFill(2, 1, -5, 100 * kClearingScale, kClearingScale,
                           MarginMode::kIsolated)
                .status,
            PositionStatus::kOk);
  EXPECT_EQ(ledger.FindPosition(2, 1)->isolated_margin, 0);

  EXPECT_FALSE(ledger.SetIsolatedMargin(2, 1, -1));
  EXPECT_FALSE(ledger.SetIsolatedMargin(
      2, 1, std::numeric_limits<Amount>::min()));
  EXPECT_EQ(ledger.FindPosition(2, 1)->isolated_margin, 0);

  EXPECT_TRUE(ledger.SetIsolatedMargin(2, 1, 50 * kClearingScale));
  EXPECT_EQ(ledger.FindPosition(2, 1)->isolated_margin, 50 * kClearingScale);

  EXPECT_TRUE(ledger.SetIsolatedMargin(2, 1, 0));
  EXPECT_EQ(ledger.FindPosition(2, 1)->isolated_margin, 0);

  EXPECT_TRUE(ledger.SetIsolatedMargin(
      2, 1, std::numeric_limits<Amount>::max()));
  EXPECT_EQ(ledger.FindPosition(2, 1)->isolated_margin,
            std::numeric_limits<Amount>::max());

  EXPECT_FALSE(ledger.SetIsolatedMargin(9, 1, 1));
  EXPECT_FALSE(ledger.SetIsolatedMargin(2, 9, 1));

  ASSERT_EQ(ledger
                .ApplyFill(2, 1, 5, 100 * kClearingScale, kClearingScale,
                           MarginMode::kIsolated)
                .status,
            PositionStatus::kOk);
  EXPECT_EQ(ledger.FindPosition(2, 1), nullptr);
  EXPECT_FALSE(ledger.SetIsolatedMargin(2, 1, 1));
}

TEST(PositionLedgerTest, ShortRealizedPnlRoundsDownConservatively) {
  // Short profit: price falls by 1.5x scale -> +1.5 floors to 1.
  {
    PositionLedger ledger;
    ASSERT_EQ(ledger.ApplyFill(1, 1, -1, 100 * kClearingScale, 1).status,
              PositionStatus::kOk);
    const FillResult result =
        ledger.ApplyFill(1, 1, 1, 100 * kClearingScale - 150'000'000, 1);
    ASSERT_EQ(result.status, PositionStatus::kOk);
    EXPECT_EQ(result.realized_pnl, 1);
    EXPECT_TRUE(result.position_closed);
    EXPECT_FALSE(result.reversed);
  }
  // Short loss: price rises by 1.5x scale -> -1.5 floors to -2.
  {
    PositionLedger ledger;
    ASSERT_EQ(ledger.ApplyFill(1, 1, -1, 100 * kClearingScale, 1).status,
              PositionStatus::kOk);
    const FillResult result =
        ledger.ApplyFill(1, 1, 1, 100 * kClearingScale + 150'000'000, 1);
    ASSERT_EQ(result.status, PositionStatus::kOk);
    EXPECT_EQ(result.realized_pnl, -2);
    EXPECT_TRUE(result.position_closed);
    EXPECT_FALSE(result.reversed);
  }
}

TEST(PositionLedgerTest, ReverseSplitLosingLegFractionalNegativePnlRoundsDown) {
  PositionLedger ledger;
  const Amount mult = 150'000'000;  // 1.5x contract multiplier
  const Price entry = 100 * kClearingScale;
  const Price fill = entry - 1;
  ASSERT_EQ(ledger.ApplyFill(1, 1, 1, entry, mult).status, PositionStatus::kOk);

  // Old long leg closes at a loss: 1 * 1.5 * (-1) / 1e8 = -1.5 -> floors to -2.
  const FillResult result = ledger.ApplyFill(1, 1, -3, fill, mult);
  ASSERT_EQ(result.status, PositionStatus::kOk);
  EXPECT_EQ(result.closed_abs_qty, 1);
  EXPECT_EQ(result.opened_abs_qty, 2);
  EXPECT_EQ(result.realized_pnl, -2);
  EXPECT_TRUE(result.reversed);
  EXPECT_FALSE(result.position_closed);
  EXPECT_EQ(result.released_isolated_margin, 0);

  const Position* pos = ledger.FindPosition(1, 1);
  ASSERT_NE(pos, nullptr);
  EXPECT_EQ(pos->signed_qty, -2);
  EXPECT_EQ(pos->entry_price, fill);
  EXPECT_EQ(ledger.position_count(), 1u);
  EXPECT_EQ(ledger.indexed_symbol_count(), 1u);
  EXPECT_TRUE(ledger.AffectedAccounts(1).contains(1));
  EXPECT_EQ(ledger.SumSignedQty(1), Int128{-2});
}

TEST(PositionLedgerTest, RealizedPnlOverflowLeavesPositionAndIndexUnchanged) {
  // Int128 intermediate product overflow in ComputeRealizedPnl.
  {
    PositionLedger ledger;
    ASSERT_EQ(ledger
                  .ApplyFill(1, 1, kMaxQty, 100 * kClearingScale,
                             kClearingScale, MarginMode::kIsolated)
                  .status,
              PositionStatus::kOk);
    const Amount margin = 7 * kClearingScale;
    ASSERT_TRUE(ledger.SetIsolatedMargin(1, 1, margin));

    const FillResult result =
        ledger.ApplyFill(1, 1, -kMaxQty, 100 * kClearingScale + 10,
                        std::numeric_limits<Amount>::max(),
                        MarginMode::kIsolated);
    EXPECT_EQ(result.status, PositionStatus::kOverflow);
    EXPECT_FALSE(result.position_closed);
    EXPECT_EQ(result.released_isolated_margin, 0);

    const Position* pos = ledger.FindPosition(1, 1);
    ASSERT_NE(pos, nullptr);
    EXPECT_EQ(pos->signed_qty, kMaxQty);
    EXPECT_EQ(pos->entry_price, 100 * kClearingScale);
    EXPECT_EQ(pos->margin_mode, MarginMode::kIsolated);
    EXPECT_EQ(pos->isolated_margin, margin);
    EXPECT_EQ(ledger.position_count(), 1u);
    EXPECT_EQ(ledger.indexed_symbol_count(), 1u);
    EXPECT_EQ(ledger.AffectedAccounts(1).size(), 1u);
    EXPECT_TRUE(ledger.AffectedAccounts(1).contains(1));
    EXPECT_EQ(ledger.SumSignedQty(1), static_cast<Int128>(kMaxQty));
    EXPECT_EQ(ledger.SumIsolatedMargins(), static_cast<Int128>(margin));
  }

  // Product fits in Int128 but the PnL does not narrow to Amount.
  {
    PositionLedger ledger;
    ASSERT_EQ(ledger
                  .ApplyFill(1, 1, kMaxQty, 100 * kClearingScale, 1)
                  .status,
              PositionStatus::kOk);
    const FillResult result =
        ledger.ApplyFill(1, 1, -kMaxQty,
                        std::numeric_limits<Price>::max(), 1);
    EXPECT_EQ(result.status, PositionStatus::kOverflow);
    EXPECT_FALSE(result.position_closed);
    EXPECT_EQ(result.released_isolated_margin, 0);

    const Position* pos = ledger.FindPosition(1, 1);
    ASSERT_NE(pos, nullptr);
    EXPECT_EQ(pos->signed_qty, kMaxQty);
    EXPECT_EQ(pos->entry_price, 100 * kClearingScale);
    EXPECT_EQ(ledger.position_count(), 1u);
    EXPECT_EQ(ledger.indexed_symbol_count(), 1u);
    EXPECT_EQ(ledger.AffectedAccounts(1).size(), 1u);
    EXPECT_TRUE(ledger.AffectedAccounts(1).contains(1));
    EXPECT_EQ(ledger.SumSignedQty(1), static_cast<Int128>(kMaxQty));
  }
}

TEST(PositionLedgerTest, FullCloseReportsReleasedIsolatedMarginAndSum) {
  PositionLedger ledger;
  ASSERT_EQ(ledger
                .ApplyFill(1, 1, 5, 100 * kClearingScale, kClearingScale,
                           MarginMode::kIsolated)
                .status,
            PositionStatus::kOk);
  const Amount margin_one = 30 * kClearingScale;
  ASSERT_TRUE(ledger.SetIsolatedMargin(1, 1, margin_one));
  ASSERT_EQ(ledger
                .ApplyFill(2, 2, -4, 50 * kClearingScale, kClearingScale,
                           MarginMode::kIsolated)
                .status,
            PositionStatus::kOk);
  const Amount margin_two = 12 * kClearingScale;
  ASSERT_TRUE(ledger.SetIsolatedMargin(2, 2, margin_two));
  ASSERT_EQ(ledger
                .ApplyFill(3, 1, 2, 100 * kClearingScale, kClearingScale,
                           MarginMode::kCross)
                .status,
            PositionStatus::kOk);
  EXPECT_EQ(ledger.SumIsolatedMargins(),
            static_cast<Int128>(margin_one + margin_two));

  // Partial close does not release isolated margin.
  const FillResult partial =
      ledger.ApplyFill(1, 1, -2, 100 * kClearingScale, kClearingScale,
                       MarginMode::kIsolated);
  ASSERT_EQ(partial.status, PositionStatus::kOk);
  EXPECT_FALSE(partial.position_closed);
  EXPECT_EQ(partial.released_isolated_margin, 0);
  EXPECT_EQ(ledger.FindPosition(1, 1)->isolated_margin, margin_one);
  EXPECT_EQ(ledger.SumIsolatedMargins(),
            static_cast<Int128>(margin_one + margin_two));

  // Full close reports the exact released collateral.
  const FillResult close_isolated =
      ledger.ApplyFill(1, 1, -3, 100 * kClearingScale, kClearingScale,
                       MarginMode::kIsolated);
  ASSERT_EQ(close_isolated.status, PositionStatus::kOk);
  EXPECT_EQ(close_isolated.realized_pnl, 0);
  EXPECT_TRUE(close_isolated.position_closed);
  EXPECT_EQ(close_isolated.released_isolated_margin, margin_one);
  EXPECT_EQ(ledger.SumIsolatedMargins(), static_cast<Int128>(margin_two));

  // Cross positions contribute nothing to the isolated margin sum.
  const FillResult close_cross =
      ledger.ApplyFill(3, 1, -2, 100 * kClearingScale, kClearingScale,
                       MarginMode::kCross);
  ASSERT_EQ(close_cross.status, PositionStatus::kOk);
  EXPECT_TRUE(close_cross.position_closed);
  EXPECT_EQ(close_cross.released_isolated_margin, 0);
  EXPECT_EQ(ledger.SumIsolatedMargins(), static_cast<Int128>(margin_two));

  const FillResult close_last =
      ledger.ApplyFill(2, 2, 4, 50 * kClearingScale, kClearingScale,
                       MarginMode::kIsolated);
  ASSERT_EQ(close_last.status, PositionStatus::kOk);
  EXPECT_TRUE(close_last.position_closed);
  EXPECT_EQ(close_last.released_isolated_margin, margin_two);
  EXPECT_EQ(ledger.SumIsolatedMargins(), Int128{0});
}

TEST(PositionLedgerTest, PositionsAndSymbolAccountsReflectStateAndReopen) {
  PositionLedger ledger;
  const Price entry = 100 * kClearingScale;
  ASSERT_EQ(ledger
                .ApplyFill(1, 5, 3, entry, kClearingScale,
                           MarginMode::kIsolated)
                .status,
            PositionStatus::kOk);
  const Amount margin = 20 * kClearingScale;
  ASSERT_TRUE(ledger.SetIsolatedMargin(1, 5, margin));

  ASSERT_EQ(ledger.Positions().size(), 1u);
  const auto pos_it = ledger.Positions().find(PositionKey{1, 5});
  ASSERT_NE(pos_it, ledger.Positions().end());
  EXPECT_EQ(pos_it->second.signed_qty, 3);
  EXPECT_EQ(pos_it->second.entry_price, entry);
  EXPECT_EQ(pos_it->second.isolated_margin, margin);
  ASSERT_EQ(ledger.AccountSymbols(1).size(), 1u);
  EXPECT_TRUE(ledger.AccountSymbols(1).contains(5));
  EXPECT_TRUE(ledger.AffectedAccounts(5).contains(1));

  ASSERT_EQ(ledger.SymbolAccounts().size(), 1u);
  const auto bucket_it = ledger.SymbolAccounts().find(5);
  ASSERT_NE(bucket_it, ledger.SymbolAccounts().end());
  EXPECT_EQ(bucket_it->second.size(), 1u);
  EXPECT_TRUE(bucket_it->second.contains(1));

  const FillResult close =
      ledger.ApplyFill(1, 5, -3, entry, kClearingScale, MarginMode::kIsolated);
  ASSERT_EQ(close.status, PositionStatus::kOk);
  EXPECT_TRUE(close.position_closed);
  EXPECT_EQ(close.released_isolated_margin, margin);
  EXPECT_TRUE(ledger.Positions().empty());
  EXPECT_TRUE(ledger.SymbolAccounts().empty());
  EXPECT_EQ(ledger.FindPosition(1, 5), nullptr);
  EXPECT_TRUE(ledger.AffectedAccounts(5).empty());
  EXPECT_TRUE(ledger.AccountSymbols(1).empty());

  // Reopening the closed symbol creates a fresh position with zero margin and
  // recreates the symbol -> account index bucket.
  const Price reopen_price = 90 * kClearingScale;
  ASSERT_EQ(ledger
                .ApplyFill(1, 5, 2, reopen_price, kClearingScale,
                           MarginMode::kIsolated)
                .status,
            PositionStatus::kOk);
  ASSERT_EQ(ledger.Positions().size(), 1u);
  const auto reopened_it = ledger.Positions().find(PositionKey{1, 5});
  ASSERT_NE(reopened_it, ledger.Positions().end());
  EXPECT_EQ(reopened_it->second.signed_qty, 2);
  EXPECT_EQ(reopened_it->second.entry_price, reopen_price);
  EXPECT_EQ(reopened_it->second.isolated_margin, 0);
  EXPECT_EQ(ledger.SumIsolatedMargins(), Int128{0});
  ASSERT_EQ(ledger.SymbolAccounts().size(), 1u);
  const auto reopened_bucket = ledger.SymbolAccounts().find(5);
  ASSERT_NE(reopened_bucket, ledger.SymbolAccounts().end());
  EXPECT_EQ(reopened_bucket->second.size(), 1u);
  EXPECT_TRUE(reopened_bucket->second.contains(1));
  ASSERT_EQ(ledger.AccountSymbols(1).size(), 1u);
  EXPECT_TRUE(ledger.AccountSymbols(1).contains(5));
}

TEST(PositionLedgerTest, AccountSymbolsTracksAffectedAccountsSymmetrically) {
  PositionLedger ledger;
  const Price entry = 100 * kClearingScale;

  EXPECT_TRUE(ledger.AccountSymbols(1).empty());
  EXPECT_TRUE(ledger.AccountSymbols(999).empty());

  ASSERT_EQ(ledger.ApplyFill(1, 5, 2, entry, kClearingScale).status,
            PositionStatus::kOk);
  ASSERT_EQ(ledger.ApplyFill(1, 6, 1, entry, kClearingScale).status,
            PositionStatus::kOk);
  ASSERT_EQ(ledger.ApplyFill(2, 5, 3, entry, kClearingScale).status,
            PositionStatus::kOk);

  ASSERT_EQ(ledger.AccountSymbols(1).size(), 2u);
  EXPECT_TRUE(ledger.AccountSymbols(1).contains(5));
  EXPECT_TRUE(ledger.AccountSymbols(1).contains(6));
  ASSERT_EQ(ledger.AccountSymbols(2).size(), 1u);
  EXPECT_TRUE(ledger.AccountSymbols(2).contains(5));
  EXPECT_TRUE(ledger.AffectedAccounts(5).contains(1));
  EXPECT_TRUE(ledger.AffectedAccounts(5).contains(2));
  EXPECT_TRUE(ledger.AffectedAccounts(6).contains(1));

  // Closing account 1's symbol 5 removes only that reverse-index entry.
  const FillResult close_five =
      ledger.ApplyFill(1, 5, -2, entry, kClearingScale);
  ASSERT_EQ(close_five.status, PositionStatus::kOk);
  EXPECT_TRUE(close_five.position_closed);
  EXPECT_FALSE(ledger.AccountSymbols(1).contains(5));
  ASSERT_EQ(ledger.AccountSymbols(1).size(), 1u);
  EXPECT_TRUE(ledger.AccountSymbols(1).contains(6));
  EXPECT_FALSE(ledger.AffectedAccounts(5).contains(1));
  EXPECT_TRUE(ledger.AffectedAccounts(5).contains(2));

  // Closing account 1's last position empties its account_symbols_ bucket.
  const FillResult close_six =
      ledger.ApplyFill(1, 6, -1, entry, kClearingScale);
  ASSERT_EQ(close_six.status, PositionStatus::kOk);
  EXPECT_TRUE(close_six.position_closed);
  EXPECT_TRUE(ledger.AccountSymbols(1).empty());
  EXPECT_TRUE(ledger.AffectedAccounts(6).empty());

  // Reopening restores both directions of the index consistently.
  ASSERT_EQ(ledger.ApplyFill(1, 5, 4, entry, kClearingScale).status,
            PositionStatus::kOk);
  ASSERT_EQ(ledger.AccountSymbols(1).size(), 1u);
  EXPECT_TRUE(ledger.AccountSymbols(1).contains(5));
  EXPECT_TRUE(ledger.AffectedAccounts(5).contains(1));
  EXPECT_TRUE(ledger.AffectedAccounts(5).contains(2));

  // Closing all positions leaves both indexes empty.
  ASSERT_EQ(ledger.ApplyFill(1, 5, -4, entry, kClearingScale).status,
            PositionStatus::kOk);
  ASSERT_EQ(ledger.ApplyFill(2, 5, -3, entry, kClearingScale).status,
            PositionStatus::kOk);
  EXPECT_TRUE(ledger.AccountSymbols(1).empty());
  EXPECT_TRUE(ledger.AccountSymbols(2).empty());
  EXPECT_TRUE(ledger.AffectedAccounts(5).empty());
  EXPECT_TRUE(ledger.SymbolAccounts().empty());
}

TEST(PositionLedgerTest, Int64MinWithInt64MaxFillLeavesMinusOne) {
  PositionLedger ledger;
  ASSERT_EQ(ledger.ApplyFill(1, 1, -1, 100 * kClearingScale, kClearingScale)
                .status,
            PositionStatus::kOk);
  ASSERT_EQ(ledger
                .ApplyFill(1, 1, kMinQty + 1, 100 * kClearingScale,
                           kClearingScale)
                .status,
            PositionStatus::kOk);
  ASSERT_EQ(ledger.FindPosition(1, 1)->signed_qty, kMinQty);

  const FillResult result =
      ledger.ApplyFill(1, 1, kMaxQty, 100 * kClearingScale, kClearingScale);
  ASSERT_EQ(result.status, PositionStatus::kOk);
  EXPECT_EQ(result.closed_abs_qty, kMaxQty);
  EXPECT_EQ(result.opened_abs_qty, 0);
  EXPECT_EQ(result.realized_pnl, 0);
  EXPECT_FALSE(result.reversed);
  EXPECT_FALSE(result.position_closed);

  const Position* pos = ledger.FindPosition(1, 1);
  ASSERT_NE(pos, nullptr);
  EXPECT_EQ(pos->signed_qty, -1);
  EXPECT_EQ(pos->entry_price, 100 * kClearingScale);
  EXPECT_EQ(ledger.SumSignedQty(1), Int128{-1});
  EXPECT_EQ(ledger.position_count(), 1u);
  EXPECT_EQ(ledger.indexed_symbol_count(), 1u);
  EXPECT_TRUE(ledger.AffectedAccounts(1).contains(1));
}

TEST(PositionLedgerTest, SetEntryPriceUpdatesPricePreservingModeAndMargin) {
  PositionLedger ledger;
  const Price initial = 100 * kClearingScale;
  const Price updated = 105 * kClearingScale;

  EXPECT_FALSE(ledger.SetEntryPrice(1, 5, updated));

  ASSERT_EQ(ledger
                .ApplyFill(1, 5, 2, initial, kClearingScale,
                           MarginMode::kIsolated)
                .status,
            PositionStatus::kOk);
  ASSERT_TRUE(ledger.SetIsolatedMargin(1, 5, 30 * kClearingScale));

  EXPECT_FALSE(ledger.SetEntryPrice(1, 5, 0));
  EXPECT_FALSE(ledger.SetEntryPrice(1, 5, -1));
  EXPECT_FALSE(ledger.SetEntryPrice(2, 5, updated));
  ASSERT_NE(ledger.FindPosition(1, 5), nullptr);
  EXPECT_EQ(ledger.FindPosition(1, 5)->entry_price, initial);

  EXPECT_TRUE(ledger.SetEntryPrice(1, 5, updated));
  const Position* position = ledger.FindPosition(1, 5);
  ASSERT_NE(position, nullptr);
  EXPECT_EQ(position->entry_price, updated);
  EXPECT_EQ(position->margin_mode, MarginMode::kIsolated);
  EXPECT_EQ(position->isolated_margin, 30 * kClearingScale);
  EXPECT_EQ(position->signed_qty, 2);
}

}  // namespace
