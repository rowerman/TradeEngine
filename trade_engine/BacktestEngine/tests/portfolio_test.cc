#include <gtest/gtest.h>

#include <initializer_list>
#include <limits>

#include "backtest/portfolio.h"

namespace {

using backtest::FeeBreakdown;
using backtest::PortfolioConfig;
using backtest::Position;
using backtest::RejectReason;
using backtest::SettlementMode;
using backtest::SimPortfolio;
using trading::Price;
using trading::Qty;
using trading::Side;
using trading::SymbolId;
using trading::ToFixedPrice;

__extension__ using Int128 = __int128;

constexpr Price kP5 = ToFixedPrice(5.0);
constexpr Price kP9 = ToFixedPrice(9.0);
constexpr Price kP10 = ToFixedPrice(10.0);
constexpr Price kP11 = ToFixedPrice(11.0);
constexpr Price kP12 = ToFixedPrice(12.0);

PortfolioConfig MakeConfig(double cash_yuan, SettlementMode mode,
                           bool allow_short = false) {
  PortfolioConfig config;
  config.initial_cash = ToFixedPrice(cash_yuan);
  config.settlement_mode = mode;
  config.allow_short = allow_short;
  return config;
}

void ExpectEquityIdentity(const SimPortfolio& portfolio,
                          std::initializer_list<SymbolId> symbols) {
  Int128 expected = static_cast<Int128>(portfolio.AvailableCash()) +
                    static_cast<Int128>(portfolio.FrozenCash());
  for (const SymbolId symbol : symbols) {
    const Position* pos = portfolio.FindPosition(symbol);
    if (pos != nullptr) {
      expected += static_cast<Int128>(pos->total_qty) *
                  static_cast<Int128>(pos->mark_px);
    }
  }
  EXPECT_TRUE(portfolio.CheckInvariants());
  EXPECT_EQ(portfolio.TotalEquity(), static_cast<Price>(expected));
}

TEST(PortfolioTest, DuplicateSellOrderRejectedBySellableQuantity) {
  SimPortfolio portfolio(MakeConfig(10'000.0, SettlementMode::kTPlus0));
  ASSERT_EQ(portfolio.ReserveForOrder(1, 1, Side::kBuy, kP10, 100),
            RejectReason::kNone);
  ASSERT_TRUE(portfolio.ApplyFill(1, kP10, 100));
  ASSERT_EQ(portfolio.SellableQty(1), 100);

  ASSERT_EQ(portfolio.ReserveForOrder(2, 1, Side::kSell, kP10, 100),
            RejectReason::kNone);
  EXPECT_EQ(portfolio.SellableQty(1), 0);
  EXPECT_EQ(portfolio.FrozenSellableQty(1), 100);

  // Second sell for the same shares must be rejected: sellable is exhausted.
  EXPECT_EQ(portfolio.ReserveForOrder(3, 1, Side::kSell, kP10, 100),
            RejectReason::kInsufficientSellable);
  EXPECT_EQ(portfolio.SellableQty(1), 0);
  EXPECT_EQ(portfolio.FrozenSellableQty(1), 100);
  ExpectEquityIdentity(portfolio, {1});

  // Cancelling the first sell restores the full sellable quantity.
  ASSERT_TRUE(portfolio.ReleaseOrder(2));
  EXPECT_EQ(portfolio.SellableQty(1), 100);
  EXPECT_EQ(portfolio.FrozenSellableQty(1), 0);
  ExpectEquityIdentity(portfolio, {1});
}

TEST(PortfolioTest, TPlusOneBuySellableNextDay) {
  SimPortfolio portfolio(MakeConfig(10'000.0, SettlementMode::kTPlus1));
  ASSERT_EQ(portfolio.ReserveForOrder(1, 1, Side::kBuy, kP10, 100),
            RejectReason::kNone);
  ASSERT_TRUE(portfolio.ApplyFill(1, kP10, 100));
  EXPECT_EQ(portfolio.TotalQty(1), 100);
  EXPECT_EQ(portfolio.SellableQty(1), 0);
  EXPECT_EQ(portfolio.FrozenSellableQty(1), 0);

  EXPECT_EQ(portfolio.ReserveForOrder(2, 1, Side::kSell, kP10, 100),
            RejectReason::kInsufficientSellable);
  ExpectEquityIdentity(portfolio, {1});

  portfolio.OnPreOpenRoll();
  EXPECT_EQ(portfolio.SellableQty(1), 100);
  ASSERT_EQ(portfolio.ReserveForOrder(2, 1, Side::kSell, kP10, 100),
            RejectReason::kNone);
  EXPECT_EQ(portfolio.SellableQty(1), 0);
  EXPECT_EQ(portfolio.FrozenSellableQty(1), 100);
  ASSERT_TRUE(portfolio.ApplyFill(2, kP10, 100));
  EXPECT_EQ(portfolio.TotalQty(1), 0);
  EXPECT_EQ(portfolio.SellableQty(1), 0);
  EXPECT_EQ(portfolio.FrozenSellableQty(1), 0);

  constexpr Price kInitialCash = ToFixedPrice(10'000.0);
  // Buy cost: 1000.00 yuan notional + 5.01 yuan fee.
  // Sell proceeds: 1000.00 yuan notional - 5.51 yuan fee.
  constexpr Price kExpectedCash = kInitialCash - 10'050'100 + 9'944'900;
  EXPECT_EQ(portfolio.AvailableCash(), kExpectedCash);
  ExpectEquityIdentity(portfolio, {1});
}

TEST(PortfolioTest, TPlusZeroSellableSameDay) {
  SimPortfolio portfolio(MakeConfig(10'000.0, SettlementMode::kTPlus0));
  ASSERT_EQ(portfolio.ReserveForOrder(1, 1, Side::kBuy, kP10, 100),
            RejectReason::kNone);
  ASSERT_TRUE(portfolio.ApplyFill(1, kP10, 100));
  EXPECT_EQ(portfolio.TotalQty(1), 100);
  EXPECT_EQ(portfolio.SellableQty(1), 100);

  ASSERT_EQ(portfolio.ReserveForOrder(2, 1, Side::kSell, kP10, 100),
            RejectReason::kNone);
  EXPECT_EQ(portfolio.SellableQty(1), 0);
  EXPECT_EQ(portfolio.FrozenSellableQty(1), 100);
  ASSERT_TRUE(portfolio.ApplyFill(2, kP10, 100));
  EXPECT_EQ(portfolio.TotalQty(1), 0);
  EXPECT_EQ(portfolio.SellableQty(1), 0);
  EXPECT_EQ(portfolio.FrozenSellableQty(1), 0);
  ExpectEquityIdentity(portfolio, {1});
}

TEST(PortfolioTest, BuyFreezeRefundsPriceImprovement) {
  constexpr Price kInitialCash = ToFixedPrice(10'000.0);
  SimPortfolio portfolio(MakeConfig(10'000.0, SettlementMode::kTPlus1));

  ASSERT_EQ(portfolio.ReserveForOrder(1, 1, Side::kBuy, kP11, 100),
            RejectReason::kNone);
  // Limit notional 11,000,000 + fee 50,200 (5.00 commission + 0.02 transfer).
  constexpr Price kFrozenNeeded = 11'000'000 + 50'200;
  EXPECT_EQ(portfolio.FrozenCash(), kFrozenNeeded);
  EXPECT_EQ(portfolio.AvailableCash(), kInitialCash - kFrozenNeeded);
  ExpectEquityIdentity(portfolio, {1});

  // Fill below the limit at 10.00: actual fee 50,100.
  ASSERT_TRUE(portfolio.ApplyFill(1, kP10, 100));
  constexpr Price kActualCost = 10'000'000 + 50'100;
  EXPECT_EQ(portfolio.FrozenCash(), 0);
  EXPECT_EQ(portfolio.AvailableCash(), kInitialCash - kActualCost);
  EXPECT_EQ(portfolio.TotalQty(1), 100);
  ExpectEquityIdentity(portfolio, {1});
}

TEST(PortfolioTest, PartialFillsChargeMinimumCommissionOnce) {
  // Exactly enough cash to cover the 300-share order at 10.00.
  // Notional 30,000,000 + estimated fee 50,300 = 30,050,300.
  constexpr Price kExactCash = 30'000'000 + 50'300;
  PortfolioConfig config;
  config.initial_cash = kExactCash;
  config.settlement_mode = SettlementMode::kTPlus1;
  SimPortfolio portfolio(config);

  ASSERT_EQ(portfolio.ReserveForOrder(1, 1, Side::kBuy, kP10, 300),
            RejectReason::kNone);
  EXPECT_EQ(portfolio.AvailableCash(), 0);
  EXPECT_EQ(portfolio.FrozenCash(), kExactCash);

  FeeBreakdown fee1;
  ASSERT_TRUE(portfolio.ApplyFill(1, kP10, 100, &fee1));
  EXPECT_EQ(fee1.notional, 10'000'000);
  EXPECT_EQ(fee1.commission, 50'000);  // Full 5.00 yuan min commission.
  EXPECT_EQ(fee1.stamp_tax, 0);
  EXPECT_EQ(fee1.transfer_fee, 100);
  EXPECT_EQ(portfolio.AvailableCash(), 0);
  EXPECT_EQ(portfolio.TotalQty(1), 100);
  ExpectEquityIdentity(portfolio, {1});

  FeeBreakdown fee2;
  ASSERT_TRUE(portfolio.ApplyFill(1, kP10, 100, &fee2));
  EXPECT_EQ(fee2.commission, 0);  // Minimum already satisfied cumulatively.
  EXPECT_EQ(fee2.transfer_fee, 100);
  EXPECT_EQ(portfolio.AvailableCash(), 0);
  EXPECT_EQ(portfolio.TotalQty(1), 200);

  FeeBreakdown fee3;
  ASSERT_TRUE(portfolio.ApplyFill(1, kP10, 100, &fee3));
  EXPECT_EQ(fee3.commission, 0);
  EXPECT_EQ(fee3.transfer_fee, 100);
  EXPECT_EQ(fee1.commission + fee2.commission + fee3.commission, 50'000);
  EXPECT_EQ(portfolio.AvailableCash(), 0);
  EXPECT_EQ(portfolio.FrozenCash(), 0);
  EXPECT_EQ(portfolio.TotalQty(1), 300);
  ExpectEquityIdentity(portfolio, {1});

  // Order record is gone after the final fill.
  EXPECT_FALSE(portfolio.ApplyFill(1, kP10, 1));
}

TEST(PortfolioTest, ReleaseOrderRestoresExactFreezes) {
  constexpr Price kInitialCash = ToFixedPrice(10'000.0);
  SimPortfolio portfolio(MakeConfig(10'000.0, SettlementMode::kTPlus0));

  ASSERT_EQ(portfolio.ReserveForOrder(1, 1, Side::kBuy, kP10, 200),
            RejectReason::kNone);
  constexpr Price kFrozen = 20'000'000 + 50'200;
  EXPECT_EQ(portfolio.FrozenCash(), kFrozen);
  ASSERT_TRUE(portfolio.ApplyFill(1, kP10, 100));
  constexpr Price kRemainingFrozen = 10'000'000 + 25'100;
  EXPECT_EQ(portfolio.FrozenCash(), kRemainingFrozen);
  EXPECT_EQ(portfolio.TotalQty(1), 100);

  ASSERT_TRUE(portfolio.ReleaseOrder(1));
  EXPECT_EQ(portfolio.FrozenCash(), 0);
  EXPECT_EQ(portfolio.AvailableCash(), kInitialCash - 10'050'100);
  EXPECT_FALSE(portfolio.ReleaseOrder(1));
  EXPECT_FALSE(portfolio.ReleaseOrder(999));
  ExpectEquityIdentity(portfolio, {1});

  ASSERT_EQ(portfolio.ReserveForOrder(2, 1, Side::kSell, kP10, 40),
            RejectReason::kNone);
  EXPECT_EQ(portfolio.SellableQty(1), 60);
  EXPECT_EQ(portfolio.FrozenSellableQty(1), 40);
  ExpectEquityIdentity(portfolio, {1});
  ASSERT_TRUE(portfolio.ReleaseOrder(2));
  EXPECT_EQ(portfolio.SellableQty(1), 100);
  EXPECT_EQ(portfolio.FrozenSellableQty(1), 0);
  ExpectEquityIdentity(portfolio, {1});
}

TEST(PortfolioTest, EquityIdentityAcrossSymbolsMarksFillsAndCancels) {
  SimPortfolio portfolio(MakeConfig(10'000.0, SettlementMode::kTPlus0));

  ASSERT_EQ(portfolio.ReserveForOrder(1, 1, Side::kBuy, kP10, 100),
            RejectReason::kNone);
  ASSERT_TRUE(portfolio.ApplyFill(1, kP10, 100));
  ExpectEquityIdentity(portfolio, {1, 2});

  ASSERT_EQ(portfolio.ReserveForOrder(2, 2, Side::kBuy, kP5, 200),
            RejectReason::kNone);
  ASSERT_TRUE(portfolio.ApplyFill(2, kP5, 100));
  ExpectEquityIdentity(portfolio, {1, 2});
  ASSERT_TRUE(portfolio.ApplyFill(2, kP5, 100));
  ExpectEquityIdentity(portfolio, {1, 2});

  portfolio.UpdateMarkPrice(1, kP12);
  portfolio.UpdateMarkPrice(2, ToFixedPrice(6.0));
  EXPECT_EQ(portfolio.TotalEquity(), 103'899'800);
  ExpectEquityIdentity(portfolio, {1, 2});

  // Pending buy freeze and cancel do not change equity.
  const Price equity_before_cancel = portfolio.TotalEquity();
  ASSERT_EQ(portfolio.ReserveForOrder(3, 1, Side::kBuy, kP11, 50),
            RejectReason::kNone);
  EXPECT_GT(portfolio.FrozenCash(), 0);
  ExpectEquityIdentity(portfolio, {1, 2});
  EXPECT_EQ(portfolio.TotalEquity(), equity_before_cancel);
  ASSERT_TRUE(portfolio.ReleaseOrder(3));
  EXPECT_EQ(portfolio.FrozenCash(), 0);
  ExpectEquityIdentity(portfolio, {1, 2});
  EXPECT_EQ(portfolio.TotalEquity(), equity_before_cancel);

  // Sell all of symbol 1 at its mark price.
  ASSERT_EQ(portfolio.ReserveForOrder(4, 1, Side::kSell, kP12, 100),
            RejectReason::kNone);
  ASSERT_TRUE(portfolio.ApplyFill(4, kP12, 100));
  EXPECT_EQ(portfolio.TotalQty(1), 0);
  EXPECT_EQ(portfolio.TotalQty(2), 200);
  // Sell fee at 12,000,000 notional: 50,000 + 6,000 + 200 = 56,200.
  EXPECT_EQ(portfolio.TotalEquity(), 103'899'800 - 56'200);
  ExpectEquityIdentity(portfolio, {1, 2});

  // Invalid mark updates are ignored.
  portfolio.UpdateMarkPrice(2, 0);
  portfolio.UpdateMarkPrice(2, -100);
  EXPECT_EQ(portfolio.FindPosition(2)->mark_px, ToFixedPrice(6.0));
  EXPECT_EQ(portfolio.TotalEquity(), 103'843'600);
  ExpectEquityIdentity(portfolio, {1, 2});
  // Cash: 100,000,000 - two buys' notional/fees + sell proceeds.
  EXPECT_EQ(portfolio.AvailableCash(), 91'843'600);
  EXPECT_EQ(portfolio.FrozenCash(), 0);
  EXPECT_EQ(portfolio.TotalCash(), 91'843'600);
}

TEST(PortfolioTest, LongOnlyRejectsShortSell) {
  SimPortfolio portfolio(MakeConfig(10'000.0, SettlementMode::kTPlus0));
  EXPECT_EQ(portfolio.ReserveForOrder(1, 1, Side::kSell, kP10, 100),
            RejectReason::kInsufficientSellable);
  EXPECT_EQ(portfolio.AvailableCash(), ToFixedPrice(10'000.0));
  EXPECT_EQ(portfolio.FrozenCash(), 0);
  ExpectEquityIdentity(portfolio, {1});
}

TEST(PortfolioTest, AllowShortPermitsShortSellAndMarkPnl) {
  constexpr Price kInitialCash = ToFixedPrice(10'000.0);
  SimPortfolio portfolio(
      MakeConfig(10'000.0, SettlementMode::kTPlus1, /*allow_short=*/true));

  ASSERT_EQ(portfolio.ReserveForOrder(1, 1, Side::kSell, kP10, 100),
            RejectReason::kNone);
  EXPECT_EQ(portfolio.FrozenCash(), 0);
  EXPECT_EQ(portfolio.FrozenSellableQty(1), 0);
  ExpectEquityIdentity(portfolio, {1});

  ASSERT_TRUE(portfolio.ApplyFill(1, kP10, 100));
  const Position* pos = portfolio.FindPosition(1);
  ASSERT_NE(pos, nullptr);
  EXPECT_EQ(pos->total_qty, -100);
  EXPECT_EQ(pos->mark_px, kP10);
  // Cash increases by 1000.00 yuan proceeds minus 5.51 yuan sell fee.
  constexpr Price kCashAfterShort = kInitialCash + 10'000'000 - 55'100;
  EXPECT_EQ(portfolio.AvailableCash(), kCashAfterShort);
  EXPECT_EQ(portfolio.TotalEquity(), kInitialCash - 55'100);
  ExpectEquityIdentity(portfolio, {1});

  portfolio.UpdateMarkPrice(1, kP9);
  // Short 100 shares gains 100 * 1.00 yuan.
  EXPECT_EQ(portfolio.TotalEquity(), kInitialCash - 55'100 + 1'000'000);
  ExpectEquityIdentity(portfolio, {1});

  portfolio.UpdateMarkPrice(1, kP11);
  // Short 100 shares loses 100 * 1.00 yuan.
  EXPECT_EQ(portfolio.TotalEquity(), kInitialCash - 55'100 - 1'000'000);
  ExpectEquityIdentity(portfolio, {1});
}

TEST(PortfolioTest, RejectsInvalidInputsOverflowAndInsufficientCash) {
  // Insufficient cash.
  {
    SimPortfolio portfolio(MakeConfig(100.0, SettlementMode::kTPlus1));
    EXPECT_EQ(portfolio.ReserveForOrder(1, 1, Side::kBuy, kP10, 100),
              RejectReason::kInsufficientCash);
    EXPECT_EQ(portfolio.AvailableCash(), ToFixedPrice(100.0));
    EXPECT_EQ(portfolio.FrozenCash(), 0);
    ExpectEquityIdentity(portfolio, {1});
  }

  // Invalid order fields.
  {
    SimPortfolio portfolio(MakeConfig(10'000.0, SettlementMode::kTPlus1));
    EXPECT_EQ(portfolio.ReserveForOrder(0, 1, Side::kBuy, kP10, 100),
              RejectReason::kInvalidOrder);
    EXPECT_EQ(portfolio.ReserveForOrder(1, 1, Side::kBuy, 0, 100),
              RejectReason::kInvalidOrder);
    EXPECT_EQ(portfolio.ReserveForOrder(1, 1, Side::kBuy, -kP10, 100),
              RejectReason::kInvalidOrder);
    EXPECT_EQ(portfolio.ReserveForOrder(1, 1, Side::kBuy, kP10, 0),
              RejectReason::kInvalidOrder);
    EXPECT_EQ(portfolio.ReserveForOrder(1, 1, Side::kBuy, kP10, -5),
              RejectReason::kInvalidOrder);
    EXPECT_EQ(portfolio.ReserveForOrder(
                  1, 1, static_cast<Side>(7), kP10, 100),
              RejectReason::kInvalidOrder);
    ExpectEquityIdentity(portfolio, {1});
  }

  // Duplicate order_id.
  {
    SimPortfolio portfolio(MakeConfig(10'000.0, SettlementMode::kTPlus1));
    ASSERT_EQ(portfolio.ReserveForOrder(7, 1, Side::kBuy, kP10, 10),
              RejectReason::kNone);
    EXPECT_EQ(portfolio.ReserveForOrder(7, 1, Side::kBuy, kP10, 10),
              RejectReason::kInvalidOrder);
    ASSERT_TRUE(portfolio.ReleaseOrder(7));
    ExpectEquityIdentity(portfolio, {1});
  }

  // Notional overflow is rejected before touching cash.
  {
    PortfolioConfig config = MakeConfig(10'000.0, SettlementMode::kTPlus1);
    SimPortfolio portfolio(config);
    const Price huge_price = std::numeric_limits<Price>::max() / 2 + 1;
    EXPECT_EQ(portfolio.ReserveForOrder(1, 1, Side::kBuy, huge_price, 2),
              RejectReason::kInvalidOrder);
    EXPECT_EQ(portfolio.AvailableCash(), config.initial_cash);
    EXPECT_EQ(portfolio.FrozenCash(), 0);
    ExpectEquityIdentity(portfolio, {1});
  }

  // Fee-estimate overflow is rejected cleanly.
  {
    PortfolioConfig config = MakeConfig(10'000.0, SettlementMode::kTPlus1);
    config.fee_config.commission_ppm = 1'000'000;
    SimPortfolio portfolio(config);
    const Price huge_price = std::numeric_limits<Price>::max() / 2;
    EXPECT_EQ(portfolio.ReserveForOrder(1, 1, Side::kBuy, huge_price, 1),
              RejectReason::kInvalidOrder);
    EXPECT_EQ(portfolio.AvailableCash(), config.initial_cash);
    ExpectEquityIdentity(portfolio, {1});
  }

  // Invalid fills leave the reserved order untouched.
  {
    SimPortfolio portfolio(MakeConfig(10'000.0, SettlementMode::kTPlus1));
    ASSERT_EQ(portfolio.ReserveForOrder(1, 1, Side::kBuy, kP10, 100),
              RejectReason::kNone);
    const Price available_before = portfolio.AvailableCash();
    const Price frozen_before = portfolio.FrozenCash();
    EXPECT_FALSE(portfolio.ApplyFill(999, kP10, 100));
    EXPECT_FALSE(portfolio.ApplyFill(1, 0, 100));
    EXPECT_FALSE(portfolio.ApplyFill(1, -kP10, 100));
    EXPECT_FALSE(portfolio.ApplyFill(1, kP10, 0));
    EXPECT_FALSE(portfolio.ApplyFill(1, kP10, 101));
    EXPECT_EQ(portfolio.AvailableCash(), available_before);
    EXPECT_EQ(portfolio.FrozenCash(), frozen_before);
    EXPECT_EQ(portfolio.TotalQty(1), 0);
    ExpectEquityIdentity(portfolio, {1});
    ASSERT_TRUE(portfolio.ReleaseOrder(1));
    ExpectEquityIdentity(portfolio, {1});
  }
}

TEST(PortfolioTest, PreOpenRollPreservesFrozenSellableShares) {
  SimPortfolio portfolio(MakeConfig(10'000.0, SettlementMode::kTPlus1));
  ASSERT_EQ(portfolio.ReserveForOrder(1, 1, Side::kBuy, kP10, 100),
            RejectReason::kNone);
  ASSERT_TRUE(portfolio.ApplyFill(1, kP10, 100));
  portfolio.OnPreOpenRoll();
  ASSERT_EQ(portfolio.SellableQty(1), 100);

  ASSERT_EQ(portfolio.ReserveForOrder(2, 1, Side::kSell, kP10, 40),
            RejectReason::kNone);
  EXPECT_EQ(portfolio.SellableQty(1), 60);
  EXPECT_EQ(portfolio.FrozenSellableQty(1), 40);
  ExpectEquityIdentity(portfolio, {1});

  portfolio.OnPreOpenRoll();
  EXPECT_EQ(portfolio.SellableQty(1), 60);
  EXPECT_EQ(portfolio.FrozenSellableQty(1), 40);
  ExpectEquityIdentity(portfolio, {1});

  ASSERT_TRUE(portfolio.ApplyFill(2, kP10, 40));
  EXPECT_EQ(portfolio.TotalQty(1), 60);
  EXPECT_EQ(portfolio.SellableQty(1), 60);
  EXPECT_EQ(portfolio.FrozenSellableQty(1), 0);
  ExpectEquityIdentity(portfolio, {1});
}

TEST(PortfolioTest, AllowShortPartialSellFillAndCancelNoPhantomSellable) {
  // Single order: sell 150 while long 100; a 100-share fill flattens the
  // position and must release the full 100 frozen shares, not a pro-rata 66.
  {
    SimPortfolio portfolio(
        MakeConfig(10'000.0, SettlementMode::kTPlus0, /*allow_short=*/true));
    ASSERT_EQ(portfolio.ReserveForOrder(1, 1, Side::kBuy, kP10, 100),
              RejectReason::kNone);
    ASSERT_TRUE(portfolio.ApplyFill(1, kP10, 100));
    ASSERT_EQ(portfolio.SellableQty(1), 100);

    ASSERT_EQ(portfolio.ReserveForOrder(2, 1, Side::kSell, kP10, 150),
              RejectReason::kNone);
    EXPECT_EQ(portfolio.SellableQty(1), 0);
    EXPECT_EQ(portfolio.FrozenSellableQty(1), 100);

    ASSERT_TRUE(portfolio.ApplyFill(2, kP10, 100));
    EXPECT_EQ(portfolio.TotalQty(1), 0);
    EXPECT_EQ(portfolio.SellableQty(1), 0);
    EXPECT_EQ(portfolio.FrozenSellableQty(1), 0);
    ExpectEquityIdentity(portfolio, {1});

    ASSERT_TRUE(portfolio.ReleaseOrder(2));
    EXPECT_EQ(portfolio.TotalQty(1), 0);
    EXPECT_EQ(portfolio.SellableQty(1), 0);
    EXPECT_EQ(portfolio.FrozenSellableQty(1), 0);
    ExpectEquityIdentity(portfolio, {1});
  }

  // Partial fill then cancel: sellable restores only what is backed by the
  // remaining long position (60), not the full frozen record (60) on a
  // position that has shrunk to 60.
  {
    SimPortfolio portfolio(
        MakeConfig(10'000.0, SettlementMode::kTPlus0, /*allow_short=*/true));
    ASSERT_EQ(portfolio.ReserveForOrder(1, 1, Side::kBuy, kP10, 100),
              RejectReason::kNone);
    ASSERT_TRUE(portfolio.ApplyFill(1, kP10, 100));

    ASSERT_EQ(portfolio.ReserveForOrder(2, 1, Side::kSell, kP10, 150),
              RejectReason::kNone);
    ASSERT_TRUE(portfolio.ApplyFill(2, kP10, 40));
    EXPECT_EQ(portfolio.TotalQty(1), 60);
    EXPECT_EQ(portfolio.FrozenSellableQty(1), 60);
    ExpectEquityIdentity(portfolio, {1});

    ASSERT_TRUE(portfolio.ReleaseOrder(2));
    EXPECT_EQ(portfolio.TotalQty(1), 60);
    EXPECT_EQ(portfolio.SellableQty(1), 60);
    EXPECT_EQ(portfolio.FrozenSellableQty(1), 0);
    ExpectEquityIdentity(portfolio, {1});
  }

  // Multi-order: two sell orders freeze shares on the same long position; a
  // fill on the second order flattens the position, and cancelling the first
  // order must not create phantom sellable shares on the flat position.
  {
    SimPortfolio portfolio(
        MakeConfig(10'000.0, SettlementMode::kTPlus0, /*allow_short=*/true));
    ASSERT_EQ(portfolio.ReserveForOrder(1, 1, Side::kBuy, kP10, 100),
              RejectReason::kNone);
    ASSERT_TRUE(portfolio.ApplyFill(1, kP10, 100));

    ASSERT_EQ(portfolio.ReserveForOrder(10, 1, Side::kSell, kP10, 60),
              RejectReason::kNone);
    EXPECT_EQ(portfolio.SellableQty(1), 40);
    EXPECT_EQ(portfolio.FrozenSellableQty(1), 60);

    ASSERT_EQ(portfolio.ReserveForOrder(11, 1, Side::kSell, kP10, 150),
              RejectReason::kNone);
    EXPECT_EQ(portfolio.SellableQty(1), 0);
    EXPECT_EQ(portfolio.FrozenSellableQty(1), 100);

    ASSERT_TRUE(portfolio.ApplyFill(11, kP10, 100));
    EXPECT_EQ(portfolio.TotalQty(1), 0);
    EXPECT_EQ(portfolio.FrozenSellableQty(1), 60);
    ExpectEquityIdentity(portfolio, {1});

    ASSERT_TRUE(portfolio.ReleaseOrder(11));
    ASSERT_TRUE(portfolio.ReleaseOrder(10));
    EXPECT_EQ(portfolio.TotalQty(1), 0);
    EXPECT_EQ(portfolio.SellableQty(1), 0);
    EXPECT_EQ(portfolio.FrozenSellableQty(1), 0);
    ExpectEquityIdentity(portfolio, {1});
  }
}

TEST(PortfolioTest, AllowShortZeroCrossingResetsAvgCost) {
  // Long -> short flip resets avg_cost_px to the fill price.
  {
    SimPortfolio portfolio(
        MakeConfig(10'000.0, SettlementMode::kTPlus1, /*allow_short=*/true));
    ASSERT_EQ(portfolio.ReserveForOrder(1, 1, Side::kBuy, kP10, 100),
              RejectReason::kNone);
    ASSERT_TRUE(portfolio.ApplyFill(1, kP10, 100));
    portfolio.OnPreOpenRoll();
    ASSERT_EQ(portfolio.SellableQty(1), 100);

    ASSERT_EQ(portfolio.ReserveForOrder(2, 1, Side::kSell, kP11, 150),
              RejectReason::kNone);
    ASSERT_TRUE(portfolio.ApplyFill(2, kP11, 150));
    const Position* pos = portfolio.FindPosition(1);
    ASSERT_NE(pos, nullptr);
    EXPECT_EQ(pos->total_qty, -50);
    EXPECT_EQ(pos->avg_cost_px, kP11);
    EXPECT_EQ(pos->sellable_qty, 0);
    EXPECT_EQ(pos->frozen_sellable_qty, 0);
    ExpectEquityIdentity(portfolio, {1});
  }

  // Short -> long flip resets avg_cost_px to the fill price.
  {
    SimPortfolio portfolio(
        MakeConfig(10'000.0, SettlementMode::kTPlus1, /*allow_short=*/true));
    ASSERT_EQ(portfolio.ReserveForOrder(1, 1, Side::kSell, kP10, 100),
              RejectReason::kNone);
    ASSERT_TRUE(portfolio.ApplyFill(1, kP10, 100));
    const Position* short_pos = portfolio.FindPosition(1);
    ASSERT_NE(short_pos, nullptr);
    EXPECT_EQ(short_pos->total_qty, -100);
    EXPECT_EQ(short_pos->avg_cost_px, kP10);

    ASSERT_EQ(portfolio.ReserveForOrder(2, 1, Side::kBuy, kP11, 150),
              RejectReason::kNone);
    ASSERT_TRUE(portfolio.ApplyFill(2, kP11, 150));
    const Position* long_pos = portfolio.FindPosition(1);
    ASSERT_NE(long_pos, nullptr);
    EXPECT_EQ(long_pos->total_qty, 50);
    EXPECT_EQ(long_pos->avg_cost_px, kP11);
    ExpectEquityIdentity(portfolio, {1});
  }
}

TEST(PortfolioTest, ApplyFillRejectsPriceOutsideLimit) {
  // Buy fill above the limit price is rejected without mutating state.
  {
    SimPortfolio portfolio(MakeConfig(10'000.0, SettlementMode::kTPlus1));
    ASSERT_EQ(portfolio.ReserveForOrder(1, 1, Side::kBuy, kP10, 100),
              RejectReason::kNone);
    const Price available_before = portfolio.AvailableCash();
    const Price frozen_before = portfolio.FrozenCash();

    EXPECT_FALSE(portfolio.ApplyFill(1, kP11, 100));
    EXPECT_FALSE(portfolio.ApplyFill(1, kP11, 40));
    EXPECT_EQ(portfolio.AvailableCash(), available_before);
    EXPECT_EQ(portfolio.FrozenCash(), frozen_before);
    EXPECT_EQ(portfolio.TotalQty(1), 0);
    EXPECT_EQ(portfolio.FrozenSellableQty(1), 0);
    ExpectEquityIdentity(portfolio, {1});

    // The order record is intact and can still fill at or below the limit.
    ASSERT_TRUE(portfolio.ApplyFill(1, kP10, 100));
    EXPECT_EQ(portfolio.TotalQty(1), 100);
    EXPECT_EQ(portfolio.FrozenCash(), 0);
    ExpectEquityIdentity(portfolio, {1});
  }

  // Sell fill below the limit price is rejected without mutating state.
  {
    SimPortfolio portfolio(MakeConfig(10'000.0, SettlementMode::kTPlus0));
    ASSERT_EQ(portfolio.ReserveForOrder(1, 1, Side::kBuy, kP10, 100),
              RejectReason::kNone);
    ASSERT_TRUE(portfolio.ApplyFill(1, kP10, 100));
    ASSERT_EQ(portfolio.ReserveForOrder(2, 1, Side::kSell, kP10, 100),
              RejectReason::kNone);
    const Price available_before = portfolio.AvailableCash();
    const Price frozen_before = portfolio.FrozenCash();

    EXPECT_FALSE(portfolio.ApplyFill(2, kP9, 100));
    EXPECT_FALSE(portfolio.ApplyFill(2, kP9, 40));
    EXPECT_EQ(portfolio.AvailableCash(), available_before);
    EXPECT_EQ(portfolio.FrozenCash(), frozen_before);
    EXPECT_EQ(portfolio.TotalQty(1), 100);
    EXPECT_EQ(portfolio.SellableQty(1), 0);
    EXPECT_EQ(portfolio.FrozenSellableQty(1), 100);
    ExpectEquityIdentity(portfolio, {1});

    // The order record is intact and can still fill at or above the limit.
    ASSERT_TRUE(portfolio.ApplyFill(2, kP10, 100));
    EXPECT_EQ(portfolio.TotalQty(1), 0);
    EXPECT_EQ(portfolio.SellableQty(1), 0);
    EXPECT_EQ(portfolio.FrozenSellableQty(1), 0);
    ExpectEquityIdentity(portfolio, {1});
  }
}

}  // namespace
