#include <gtest/gtest.h>

#include <cmath>
#include <limits>

#include "algo/execution_metrics.h"

namespace {

using algo::ExecutionMetrics;
using algo::MarketSnapshot;
using algo::Price;
using algo::Qty;
using algo::Side;
using algo::TcaSnapshot;

MarketSnapshot TwoSidedSnapshot(Price bid, Price ask, Price reference = 0,
                                bool valid = true) {
  MarketSnapshot snapshot;
  snapshot.best_bid = bid;
  snapshot.best_ask = ask;
  snapshot.reference_price = reference;
  snapshot.valid = valid;
  return snapshot;
}

void ExpectAllFinite(const TcaSnapshot& snap) {
  EXPECT_TRUE(std::isfinite(snap.fill_rate));
  EXPECT_TRUE(std::isfinite(snap.avg_fill_price));
  EXPECT_TRUE(std::isfinite(snap.arrival_price));
  EXPECT_TRUE(std::isfinite(snap.market_vwap));
  EXPECT_TRUE(std::isfinite(snap.arrival_slippage_bps));
  EXPECT_TRUE(std::isfinite(snap.vwap_slippage_bps));
  EXPECT_TRUE(std::isfinite(snap.is_total_bps));
  EXPECT_TRUE(std::isfinite(snap.is_execution_bps));
  EXPECT_TRUE(std::isfinite(snap.is_opportunity_bps));
  EXPECT_TRUE(std::isfinite(snap.is_cost_notional));
}

TEST(ExecutionMetricsTest, ComputeSlippageBpsSignAndGuards) {
  EXPECT_NEAR(ExecutionMetrics::ComputeSlippageBps(Side::kBuy, 100320.0,
                                                   100000.0),
              32.0, 1e-9);
  EXPECT_NEAR(ExecutionMetrics::ComputeSlippageBps(Side::kSell, 100320.0,
                                                   100000.0),
              -32.0, 1e-9);
  EXPECT_NEAR(ExecutionMetrics::ComputeSlippageBps(Side::kBuy, 99800.0,
                                                   100000.0),
              -20.0, 1e-9);
  EXPECT_NEAR(ExecutionMetrics::ComputeSlippageBps(Side::kSell, 99800.0,
                                                   100000.0),
              20.0, 1e-9);
  EXPECT_DOUBLE_EQ(
      ExecutionMetrics::ComputeSlippageBps(Side::kBuy, 100000.0, 100000.0),
      0.0);

  // Non-positive or non-finite inputs return 0.0.
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double inf = std::numeric_limits<double>::infinity();
  EXPECT_DOUBLE_EQ(
      ExecutionMetrics::ComputeSlippageBps(Side::kBuy, 0.0, 100000.0), 0.0);
  EXPECT_DOUBLE_EQ(
      ExecutionMetrics::ComputeSlippageBps(Side::kBuy, 100000.0, 0.0), 0.0);
  EXPECT_DOUBLE_EQ(
      ExecutionMetrics::ComputeSlippageBps(Side::kSell, -1.0, 100000.0), 0.0);
  EXPECT_DOUBLE_EQ(
      ExecutionMetrics::ComputeSlippageBps(Side::kSell, 100000.0, -1.0), 0.0);
  EXPECT_DOUBLE_EQ(
      ExecutionMetrics::ComputeSlippageBps(Side::kBuy, nan, 100000.0), 0.0);
  EXPECT_DOUBLE_EQ(
      ExecutionMetrics::ComputeSlippageBps(Side::kBuy, inf, 100000.0), 0.0);
  EXPECT_DOUBLE_EQ(
      ExecutionMetrics::ComputeSlippageBps(Side::kBuy, 100000.0, nan), 0.0);
  EXPECT_DOUBLE_EQ(
      ExecutionMetrics::ComputeSlippageBps(Side::kBuy, 100000.0, inf), 0.0);
}

TEST(ExecutionMetricsTest, BuySequenceHandCalculated) {
  ExecutionMetrics metrics(Side::kBuy, 1000);
  // Two-sided valid book: bid 9.9900, ask 10.0100 -> mid 10.0000 = 100000.
  // reference_price is intentionally different to verify mid takes priority.
  metrics.SetArrivalPrice(TwoSidedSnapshot(99900, 100100, 98000));

  metrics.RecordFill(100200, 400);  // 10.0200 x 400
  metrics.RecordFill(100400, 600);  // 10.0400 x 600
  metrics.RecordMarketTrade(100000, 1000);  // 10.0000 x 1000
  metrics.RecordMarketTrade(101000, 1000);  // 10.1000 x 1000

  // avg fill = (100200*400 + 100400*600) / 1000 = 100320.
  // arrival slippage = (100320 - 100000) / 100000 * 10000 = +32 bps.
  // market vwap = (100000*1000 + 101000*1000) / 2000 = 100500.
  // vwap slippage = (100320 - 100500) / 100500 * 10000 = -17.9104478 bps.
  // Full fill: is_execution = 32, is_opportunity = 0, is_total = 32 bps.
  // is_cost_notional = (100320 - 100000) * 1000 = 320000 Price*Qty units.
  const TcaSnapshot snap = metrics.Compute();
  ExpectAllFinite(snap);
  EXPECT_EQ(snap.filled_qty, 1000);
  EXPECT_EQ(snap.total_qty, 1000);
  EXPECT_DOUBLE_EQ(snap.fill_rate, 1.0);
  EXPECT_NEAR(snap.avg_fill_price, 100320.0, 1e-9);
  EXPECT_NEAR(snap.arrival_price, 100000.0, 1e-9);
  EXPECT_NEAR(snap.market_vwap, 100500.0, 1e-9);

  EXPECT_TRUE(snap.has_arrival_slippage);
  EXPECT_NEAR(snap.arrival_slippage_bps, 32.0, 1e-6);
  EXPECT_TRUE(snap.has_vwap_slippage);
  EXPECT_NEAR(snap.vwap_slippage_bps,
              -180.0 / 100500.0 * 10000.0, 1e-6);
  EXPECT_NEAR(snap.vwap_slippage_bps, -17.9104477612, 1e-6);

  EXPECT_TRUE(snap.has_implementation_shortfall);
  EXPECT_NEAR(snap.is_execution_bps, 32.0, 1e-6);
  EXPECT_NEAR(snap.is_opportunity_bps, 0.0, 1e-9);
  EXPECT_NEAR(snap.is_total_bps, 32.0, 1e-6);
  EXPECT_NEAR(snap.is_cost_notional, 320000.0, 1e-6);
}

TEST(ExecutionMetricsTest, SellSequenceOppositeSignConvention) {
  // Selling above benchmark is an improvement (negative cost).
  {
    ExecutionMetrics metrics(Side::kSell, 1000);
    metrics.SetArrivalPrice(static_cast<Price>(100000));
    metrics.RecordFill(100500, 500);
    metrics.RecordFill(99900, 500);
    metrics.RecordMarketTrade(100000, 1000);
    metrics.RecordMarketTrade(101000, 1000);

    // avg fill = (100500*500 + 99900*500) / 1000 = 100200.
    // sell arrival slippage = (100000 - 100200) / 100000 * 10000 = -20 bps.
    // market vwap = 100500 -> sell vwap slippage = (100500 - 100200) /
    // 100500 * 10000 = +29.8507463 bps.
    // is_cost_notional = -(100200 - 100000) * 1000 = -200000.
    const TcaSnapshot snap = metrics.Compute();
    ExpectAllFinite(snap);
    EXPECT_DOUBLE_EQ(snap.fill_rate, 1.0);
    EXPECT_NEAR(snap.avg_fill_price, 100200.0, 1e-9);
    EXPECT_TRUE(snap.has_arrival_slippage);
    EXPECT_NEAR(snap.arrival_slippage_bps, -20.0, 1e-6);
    EXPECT_TRUE(snap.has_vwap_slippage);
    EXPECT_NEAR(snap.vwap_slippage_bps,
                300.0 / 100500.0 * 10000.0, 1e-6);
    EXPECT_TRUE(snap.has_implementation_shortfall);
    EXPECT_NEAR(snap.is_execution_bps, -20.0, 1e-6);
    EXPECT_NEAR(snap.is_opportunity_bps, 0.0, 1e-9);
    EXPECT_NEAR(snap.is_total_bps, -20.0, 1e-6);
    EXPECT_NEAR(snap.is_cost_notional, -200000.0, 1e-6);
  }

  // Selling below benchmark is an adverse cost (positive).
  {
    ExecutionMetrics metrics(Side::kSell, 1000);
    metrics.SetArrivalPrice(static_cast<Price>(100000));
    metrics.RecordFill(99800, 1000);

    // sell arrival slippage = (100000 - 99800) / 100000 * 10000 = +20 bps.
    // is_cost_notional = -(99800 - 100000) * 1000 = +200000.
    const TcaSnapshot snap = metrics.Compute();
    ExpectAllFinite(snap);
    EXPECT_TRUE(snap.has_arrival_slippage);
    EXPECT_NEAR(snap.arrival_slippage_bps, 20.0, 1e-6);
    EXPECT_NEAR(snap.is_execution_bps, 20.0, 1e-6);
    EXPECT_NEAR(snap.is_total_bps, 20.0, 1e-6);
    EXPECT_NEAR(snap.is_cost_notional, 200000.0, 1e-6);
  }
}

TEST(ExecutionMetricsTest, ArrivalPriceFallbacksAndIdempotency) {
  // Valid two-sided book -> mid, even when reference_price is present.
  {
    ExecutionMetrics metrics(Side::kBuy, 100);
    metrics.SetArrivalPrice(TwoSidedSnapshot(100000, 100100, 90000, true));
    EXPECT_DOUBLE_EQ(metrics.ArrivalPrice(), 100050.0);
  }
  // Valid two-sided book with fractional mid.
  {
    ExecutionMetrics metrics(Side::kBuy, 100);
    metrics.SetArrivalPrice(TwoSidedSnapshot(100000, 100101, 0, true));
    EXPECT_DOUBLE_EQ(metrics.ArrivalPrice(), 100050.5);
  }
  // Invalid snapshot with reference_price -> reference fallback.
  {
    ExecutionMetrics metrics(Side::kBuy, 100);
    metrics.SetArrivalPrice(TwoSidedSnapshot(100000, 100100, 98000, false));
    EXPECT_DOUBLE_EQ(metrics.ArrivalPrice(), 98000.0);
  }
  // Valid but one-sided book with reference_price -> reference fallback.
  {
    ExecutionMetrics metrics(Side::kBuy, 100);
    metrics.SetArrivalPrice(TwoSidedSnapshot(100000, 0, 97500, true));
    EXPECT_DOUBLE_EQ(metrics.ArrivalPrice(), 97500.0);
  }
  // Valid one-sided book without reference_price -> best_bid.
  {
    ExecutionMetrics metrics(Side::kBuy, 100);
    metrics.SetArrivalPrice(TwoSidedSnapshot(100000, 0, 0, true));
    EXPECT_DOUBLE_EQ(metrics.ArrivalPrice(), 100000.0);
  }
  // Valid one-sided ask-only book without reference_price -> best_ask.
  {
    ExecutionMetrics metrics(Side::kBuy, 100);
    metrics.SetArrivalPrice(TwoSidedSnapshot(0, 100200, 0, true));
    EXPECT_DOUBLE_EQ(metrics.ArrivalPrice(), 100200.0);
  }
  // Crossed book treated as invalid for mid; falls back to reference_price.
  {
    ExecutionMetrics metrics(Side::kBuy, 100);
    metrics.SetArrivalPrice(TwoSidedSnapshot(100200, 100000, 99000, true));
    EXPECT_DOUBLE_EQ(metrics.ArrivalPrice(), 99000.0);
  }
  // All-missing snapshot leaves arrival unset.
  {
    ExecutionMetrics metrics(Side::kBuy, 100);
    metrics.SetArrivalPrice(MarketSnapshot{});
    EXPECT_DOUBLE_EQ(metrics.ArrivalPrice(), 0.0);
  }
  // Idempotent across snapshots: first valid price is frozen.
  {
    ExecutionMetrics metrics(Side::kBuy, 100);
    metrics.SetArrivalPrice(TwoSidedSnapshot(100000, 100100, 0, true));
    metrics.SetArrivalPrice(TwoSidedSnapshot(200000, 200100, 0, true));
    metrics.SetArrivalPrice(static_cast<Price>(300000));
    EXPECT_DOUBLE_EQ(metrics.ArrivalPrice(), 100050.0);
  }
  // Price overload ignores non-positive values and freezes the first positive.
  {
    ExecutionMetrics metrics(Side::kBuy, 100);
    metrics.SetArrivalPrice(static_cast<Price>(0));
    metrics.SetArrivalPrice(static_cast<Price>(-100));
    EXPECT_DOUBLE_EQ(metrics.ArrivalPrice(), 0.0);
    metrics.SetArrivalPrice(static_cast<Price>(100000));
    metrics.SetArrivalPrice(static_cast<Price>(200000));
    EXPECT_DOUBLE_EQ(metrics.ArrivalPrice(), 100000.0);
    // A snapshot cannot overwrite a price already set via the Price overload.
    metrics.SetArrivalPrice(TwoSidedSnapshot(300000, 300100, 0, true));
    EXPECT_DOUBLE_EQ(metrics.ArrivalPrice(), 100000.0);
  }
  // Midpoint near INT64_MAX does not overflow.
  {
    constexpr Price kMax = std::numeric_limits<Price>::max();
    const Price bid = kMax / 2;
    const Price ask = kMax;
    ExecutionMetrics metrics(Side::kBuy, 100);
    metrics.SetArrivalPrice(TwoSidedSnapshot(bid, ask, 0, true));
    const long double expected =
        static_cast<long double>(bid) +
        (static_cast<long double>(ask) - static_cast<long double>(bid)) /
            2.0L;
    EXPECT_DOUBLE_EQ(metrics.ArrivalPrice(), static_cast<double>(expected));
    EXPECT_TRUE(std::isfinite(metrics.ArrivalPrice()));
  }
}

TEST(ExecutionMetricsTest, MissingDataProducesFlagsFalseAndZeros) {
  // Fresh object: no fills, no arrival, no market trades.
  {
    ExecutionMetrics metrics(Side::kBuy, 1000);
    const TcaSnapshot snap = metrics.Compute();
    ExpectAllFinite(snap);
    EXPECT_EQ(snap.filled_qty, 0);
    EXPECT_EQ(snap.total_qty, 1000);
    EXPECT_DOUBLE_EQ(snap.fill_rate, 0.0);
    EXPECT_DOUBLE_EQ(snap.avg_fill_price, 0.0);
    EXPECT_DOUBLE_EQ(snap.arrival_price, 0.0);
    EXPECT_DOUBLE_EQ(snap.market_vwap, 0.0);
    EXPECT_FALSE(snap.has_arrival_slippage);
    EXPECT_FALSE(snap.has_vwap_slippage);
    EXPECT_FALSE(snap.has_implementation_shortfall);
    EXPECT_DOUBLE_EQ(snap.arrival_slippage_bps, 0.0);
    EXPECT_DOUBLE_EQ(snap.vwap_slippage_bps, 0.0);
    EXPECT_DOUBLE_EQ(snap.is_total_bps, 0.0);
    EXPECT_DOUBLE_EQ(snap.is_execution_bps, 0.0);
    EXPECT_DOUBLE_EQ(snap.is_opportunity_bps, 0.0);
    EXPECT_DOUBLE_EQ(snap.is_cost_notional, 0.0);
  }
  // Fills present but no arrival and no market trades.
  {
    ExecutionMetrics metrics(Side::kBuy, 1000);
    metrics.RecordFill(100200, 500);
    const TcaSnapshot snap = metrics.Compute();
    ExpectAllFinite(snap);
    EXPECT_DOUBLE_EQ(snap.fill_rate, 0.5);
    EXPECT_NEAR(snap.avg_fill_price, 100200.0, 1e-9);
    EXPECT_FALSE(snap.has_arrival_slippage);
    EXPECT_FALSE(snap.has_vwap_slippage);
    EXPECT_FALSE(snap.has_implementation_shortfall);
    EXPECT_DOUBLE_EQ(snap.arrival_slippage_bps, 0.0);
    EXPECT_DOUBLE_EQ(snap.vwap_slippage_bps, 0.0);
    EXPECT_DOUBLE_EQ(snap.is_total_bps, 0.0);
    EXPECT_DOUBLE_EQ(snap.is_cost_notional, 0.0);
  }
  // Arrival and close present but no fills: flags stay false.
  {
    ExecutionMetrics metrics(Side::kBuy, 1000);
    metrics.SetArrivalPrice(static_cast<Price>(100000));
    metrics.SetClosePrice(static_cast<Price>(101000));
    metrics.RecordMarketTrade(100000, 1000);
    const TcaSnapshot snap = metrics.Compute();
    ExpectAllFinite(snap);
    EXPECT_DOUBLE_EQ(snap.arrival_price, 100000.0);
    EXPECT_DOUBLE_EQ(snap.market_vwap, 100000.0);
    EXPECT_FALSE(snap.has_arrival_slippage);
    EXPECT_FALSE(snap.has_vwap_slippage);
    EXPECT_FALSE(snap.has_implementation_shortfall);
    EXPECT_DOUBLE_EQ(snap.arrival_slippage_bps, 0.0);
    EXPECT_DOUBLE_EQ(snap.vwap_slippage_bps, 0.0);
    EXPECT_DOUBLE_EQ(snap.is_execution_bps, 0.0);
    EXPECT_DOUBLE_EQ(snap.is_opportunity_bps, 0.0);
    EXPECT_DOUBLE_EQ(snap.is_total_bps, 0.0);
    EXPECT_DOUBLE_EQ(snap.is_cost_notional, 0.0);
  }
  // total_qty == 0 with fills: fill_rate stays 0, no division by zero / NaN;
  // arrival slippage is still computable, but IS decomposition is disabled.
  {
    ExecutionMetrics metrics(Side::kBuy, 0);
    metrics.SetArrivalPrice(static_cast<Price>(100000));
    metrics.RecordFill(100200, 500);
    const TcaSnapshot snap = metrics.Compute();
    ExpectAllFinite(snap);
    EXPECT_DOUBLE_EQ(snap.fill_rate, 0.0);
    EXPECT_NEAR(snap.arrival_slippage_bps, 20.0, 1e-6);
    EXPECT_TRUE(snap.has_arrival_slippage);
    EXPECT_FALSE(snap.has_vwap_slippage);
    EXPECT_FALSE(snap.has_implementation_shortfall);
    EXPECT_DOUBLE_EQ(snap.is_total_bps, 0.0);
    EXPECT_DOUBLE_EQ(snap.is_cost_notional, 0.0);
  }
}

TEST(ExecutionMetricsTest, PartialFillIsDecompositionWithAndWithoutClose) {
  // Buy 600 / 1000 @ 100200, arrival 100000 -> 20 bps on filled part.
  // filled_fraction = 0.6 -> is_execution = 12 bps.
  {
    ExecutionMetrics metrics(Side::kBuy, 1000);
    metrics.SetArrivalPrice(static_cast<Price>(100000));
    metrics.RecordFill(100200, 600);

    // Without close_price: opportunity cost is zero.
    TcaSnapshot snap = metrics.Compute();
    ExpectAllFinite(snap);
    EXPECT_TRUE(snap.has_implementation_shortfall);
    EXPECT_NEAR(snap.avg_fill_price, 100200.0, 1e-9);
    EXPECT_NEAR(snap.arrival_slippage_bps, 20.0, 1e-6);
    EXPECT_NEAR(snap.is_execution_bps, 12.0, 1e-6);
    EXPECT_NEAR(snap.is_opportunity_bps, 0.0, 1e-9);
    EXPECT_NEAR(snap.is_total_bps, 12.0, 1e-6);
    EXPECT_NEAR(snap.is_cost_notional, 120000.0, 1e-6);

    // With close_price above arrival for a buy: missed 40 bps on 400 shares.
    // is_opportunity = 0.4 * (101000 - 100000)/100000 * 10000 = 40 bps.
    // is_total = 12 + 40 = 52 bps.
    // is_cost_notional = 120000 + (101000-100000)*400 = 520000.
    metrics.SetClosePrice(static_cast<Price>(101000));
    snap = metrics.Compute();
    ExpectAllFinite(snap);
    EXPECT_TRUE(snap.has_implementation_shortfall);
    EXPECT_NEAR(snap.is_execution_bps, 12.0, 1e-6);
    EXPECT_NEAR(snap.is_opportunity_bps, 40.0, 1e-6);
    EXPECT_NEAR(snap.is_total_bps, 52.0, 1e-6);
    EXPECT_NEAR(snap.is_cost_notional, 520000.0, 1e-6);
  }

  // Sell 400 / 1000 @ 100200 below arrival? Above arrival: -20 bps fill.
  // filled_fraction = 0.4 -> is_execution = -8 bps.
  // close 99000 (price fell): missing the sell is adverse for a seller.
  // is_opportunity = 0.6 * (-1) * (99000 - 100000)/100000 * 10000 = +60 bps.
  // is_total = -8 + 60 = 52 bps.
  // is_cost_notional = -1 * ((100200-100000)*400 + (99000-100000)*600)
  //                  = -1 * (80000 - 600000) = +520000.
  {
    ExecutionMetrics metrics(Side::kSell, 1000);
    metrics.SetArrivalPrice(static_cast<Price>(100000));
    metrics.RecordFill(100200, 400);
    metrics.SetClosePrice(static_cast<Price>(99000));

    const TcaSnapshot snap = metrics.Compute();
    ExpectAllFinite(snap);
    EXPECT_TRUE(snap.has_implementation_shortfall);
    EXPECT_NEAR(snap.arrival_slippage_bps, -20.0, 1e-6);
    EXPECT_NEAR(snap.is_execution_bps, -8.0, 1e-6);
    EXPECT_NEAR(snap.is_opportunity_bps, 60.0, 1e-6);
    EXPECT_NEAR(snap.is_total_bps, 52.0, 1e-6);
    EXPECT_NEAR(snap.is_cost_notional, 520000.0, 1e-6);
  }

  // Partial sell where the price rose after arrival: opportunity is a gain
  // (negative cost).
  {
    ExecutionMetrics metrics(Side::kSell, 1000);
    metrics.SetArrivalPrice(static_cast<Price>(100000));
    metrics.RecordFill(100200, 400);
    metrics.SetClosePrice(static_cast<Price>(101000));
    // is_opportunity = 0.6 * (-1) * (101000-100000)/100000 * 10000 = -60 bps.
    const TcaSnapshot snap = metrics.Compute();
    ExpectAllFinite(snap);
    EXPECT_NEAR(snap.is_execution_bps, -8.0, 1e-6);
    EXPECT_NEAR(snap.is_opportunity_bps, -60.0, 1e-6);
    EXPECT_NEAR(snap.is_total_bps, -68.0, 1e-6);
    EXPECT_NEAR(snap.is_cost_notional, -680000.0, 1e-6);
  }
}

TEST(ExecutionMetricsTest, LargeValuesDoNotOverflow) {
  // Prices and quantities whose product exceeds INT64_MAX still accumulate
  // without overflow in long double.
  {
    constexpr Price kBigPrice = 1LL << 50;
    constexpr Qty kBigQty = 1LL << 50;
    ExecutionMetrics metrics(Side::kBuy, kBigQty);
    metrics.SetArrivalPrice(kBigPrice);
    metrics.RecordFill(kBigPrice, kBigQty);
    metrics.RecordMarketTrade(kBigPrice, kBigQty);

    const TcaSnapshot snap = metrics.Compute();
    ExpectAllFinite(snap);
    EXPECT_EQ(snap.filled_qty, kBigQty);
    EXPECT_DOUBLE_EQ(snap.avg_fill_price,
                     static_cast<double>(kBigPrice));
    EXPECT_DOUBLE_EQ(snap.arrival_price,
                     static_cast<double>(kBigPrice));
    EXPECT_DOUBLE_EQ(snap.market_vwap,
                     static_cast<double>(kBigPrice));
    EXPECT_DOUBLE_EQ(snap.fill_rate, 1.0);
    EXPECT_NEAR(snap.arrival_slippage_bps, 0.0, 1e-9);
    EXPECT_NEAR(snap.vwap_slippage_bps, 0.0, 1e-9);
    EXPECT_NEAR(snap.is_total_bps, 0.0, 1e-9);
    EXPECT_NEAR(snap.is_cost_notional, 0.0, 1e-3);
  }
  // Near INT64_MAX: quantity accumulation saturates, notional stays finite.
  {
    constexpr Price kMaxPrice = std::numeric_limits<Price>::max();
    constexpr Qty kMaxQty = std::numeric_limits<Qty>::max();
    ExecutionMetrics metrics(Side::kBuy, kMaxQty);
    metrics.SetArrivalPrice(kMaxPrice);
    metrics.RecordFill(kMaxPrice, kMaxQty);
    metrics.RecordFill(kMaxPrice, 10);  // saturated
    metrics.RecordMarketTrade(kMaxPrice, kMaxQty - 1);
    metrics.RecordMarketTrade(kMaxPrice, 10);  // saturated

    EXPECT_EQ(metrics.FilledQty(), kMaxQty);
    EXPECT_TRUE(std::isfinite(metrics.AvgFillPrice()));
    EXPECT_TRUE(std::isfinite(metrics.MarketVwap()));
    EXPECT_GT(metrics.AvgFillPrice(), 0.0);
    EXPECT_GT(metrics.MarketVwap(), 0.0);

    const TcaSnapshot snap = metrics.Compute();
    ExpectAllFinite(snap);
    EXPECT_EQ(snap.filled_qty, kMaxQty);
    EXPECT_EQ(snap.total_qty, kMaxQty);
    EXPECT_DOUBLE_EQ(snap.fill_rate, 1.0);
    EXPECT_TRUE(snap.has_arrival_slippage);
    EXPECT_TRUE(snap.has_vwap_slippage);
    EXPECT_TRUE(snap.has_implementation_shortfall);
    EXPECT_TRUE(std::isfinite(snap.is_cost_notional));
  }
}

TEST(ExecutionMetricsTest, NonPositiveInputsIgnored) {
  ExecutionMetrics metrics(Side::kBuy, 1000);
  metrics.SetArrivalPrice(static_cast<Price>(0));
  metrics.SetArrivalPrice(static_cast<Price>(-100));
  metrics.RecordFill(0, 100);
  metrics.RecordFill(-1, 100);
  metrics.RecordFill(10000, 0);
  metrics.RecordFill(10000, -5);
  metrics.RecordMarketTrade(0, 100);
  metrics.RecordMarketTrade(-1, 100);
  metrics.RecordMarketTrade(10000, 0);
  metrics.RecordMarketTrade(10000, -5);
  metrics.SetClosePrice(static_cast<Price>(0));
  metrics.SetClosePrice(static_cast<Price>(-100));

  EXPECT_EQ(metrics.FilledQty(), 0);
  EXPECT_DOUBLE_EQ(metrics.AvgFillPrice(), 0.0);
  EXPECT_DOUBLE_EQ(metrics.ArrivalPrice(), 0.0);
  EXPECT_DOUBLE_EQ(metrics.MarketVwap(), 0.0);

  const TcaSnapshot snap = metrics.Compute();
  ExpectAllFinite(snap);
  EXPECT_EQ(snap.filled_qty, 0);
  EXPECT_DOUBLE_EQ(snap.fill_rate, 0.0);
  EXPECT_DOUBLE_EQ(snap.avg_fill_price, 0.0);
  EXPECT_DOUBLE_EQ(snap.arrival_price, 0.0);
  EXPECT_DOUBLE_EQ(snap.market_vwap, 0.0);
  EXPECT_FALSE(snap.has_arrival_slippage);
  EXPECT_FALSE(snap.has_vwap_slippage);
  EXPECT_FALSE(snap.has_implementation_shortfall);

  // A negative close_price must not create an opportunity cost.
  metrics.SetArrivalPrice(static_cast<Price>(100000));
  metrics.RecordFill(100200, 500);
  metrics.SetClosePrice(static_cast<Price>(-1));
  const TcaSnapshot snap2 = metrics.Compute();
  ExpectAllFinite(snap2);
  EXPECT_TRUE(snap2.has_implementation_shortfall);
  EXPECT_NEAR(snap2.is_opportunity_bps, 0.0, 1e-9);
  EXPECT_NEAR(snap2.is_total_bps, 10.0, 1e-6);
}

TEST(ExecutionMetricsTest, GettersAndReset) {
  ExecutionMetrics metrics(Side::kSell, 1000);
  EXPECT_EQ(metrics.GetSide(), Side::kSell);
  EXPECT_EQ(metrics.TotalQty(), 1000);
  EXPECT_EQ(metrics.FilledQty(), 0);

  metrics.SetArrivalPrice(TwoSidedSnapshot(100000, 100100, 0));
  metrics.RecordFill(100400, 400);
  metrics.RecordMarketTrade(100000, 1000);
  metrics.RecordMarketTrade(100200, 1000);
  metrics.SetClosePrice(static_cast<Price>(100300));

  EXPECT_EQ(metrics.GetSide(), Side::kSell);
  EXPECT_EQ(metrics.TotalQty(), 1000);
  EXPECT_EQ(metrics.FilledQty(), 400);
  EXPECT_DOUBLE_EQ(metrics.ArrivalPrice(), 100050.0);
  EXPECT_NEAR(metrics.AvgFillPrice(), 100400.0, 1e-9);
  EXPECT_NEAR(metrics.MarketVwap(), 100100.0, 1e-9);

  metrics.Reset();
  // Reset clears accumulators and prices but keeps side and total_qty.
  EXPECT_EQ(metrics.GetSide(), Side::kSell);
  EXPECT_EQ(metrics.TotalQty(), 1000);
  EXPECT_EQ(metrics.FilledQty(), 0);
  EXPECT_DOUBLE_EQ(metrics.ArrivalPrice(), 0.0);
  EXPECT_DOUBLE_EQ(metrics.AvgFillPrice(), 0.0);
  EXPECT_DOUBLE_EQ(metrics.MarketVwap(), 0.0);

  const TcaSnapshot cleared = metrics.Compute();
  ExpectAllFinite(cleared);
  EXPECT_EQ(cleared.filled_qty, 0);
  EXPECT_EQ(cleared.total_qty, 1000);
  EXPECT_DOUBLE_EQ(cleared.fill_rate, 0.0);
  EXPECT_DOUBLE_EQ(cleared.avg_fill_price, 0.0);
  EXPECT_DOUBLE_EQ(cleared.arrival_price, 0.0);
  EXPECT_DOUBLE_EQ(cleared.market_vwap, 0.0);
  EXPECT_FALSE(cleared.has_arrival_slippage);
  EXPECT_FALSE(cleared.has_vwap_slippage);
  EXPECT_FALSE(cleared.has_implementation_shortfall);
  EXPECT_DOUBLE_EQ(cleared.is_total_bps, 0.0);
  EXPECT_DOUBLE_EQ(cleared.is_cost_notional, 0.0);

  // Reusable after Reset: new arrival/close prices can be set again.
  metrics.SetArrivalPrice(static_cast<Price>(100000));
  metrics.RecordFill(100200, 500);
  metrics.SetClosePrice(static_cast<Price>(101000));
  const TcaSnapshot reused = metrics.Compute();
  ExpectAllFinite(reused);
  EXPECT_DOUBLE_EQ(reused.arrival_price, 100000.0);
  EXPECT_TRUE(reused.has_arrival_slippage);
  EXPECT_NEAR(reused.arrival_slippage_bps, -20.0, 1e-6);
  EXPECT_NEAR(reused.is_execution_bps, -10.0, 1e-6);
  EXPECT_NEAR(reused.is_opportunity_bps, -50.0, 1e-6);
  EXPECT_NEAR(reused.is_total_bps, -60.0, 1e-6);
  EXPECT_NEAR(reused.is_cost_notional, -600000.0, 1e-6);
}

TEST(ExecutionMetricsTest, SaturationKeepsNumeratorAndDenominatorAligned) {
  constexpr Qty kMaxQty = std::numeric_limits<Qty>::max();
  ExecutionMetrics metrics(Side::kBuy, kMaxQty);
  metrics.SetArrivalPrice(static_cast<Price>(100000));
  metrics.RecordFill(100000, kMaxQty);
  metrics.RecordFill(100000, kMaxQty);
  metrics.RecordMarketTrade(100000, kMaxQty);
  metrics.RecordMarketTrade(100000, kMaxQty);

  EXPECT_EQ(metrics.FilledQty(), kMaxQty);
  EXPECT_DOUBLE_EQ(metrics.AvgFillPrice(), 100000.0);
  EXPECT_DOUBLE_EQ(metrics.MarketVwap(), 100000.0);

  const TcaSnapshot snap = metrics.Compute();
  ExpectAllFinite(snap);
  EXPECT_EQ(snap.filled_qty, kMaxQty);
  EXPECT_DOUBLE_EQ(snap.avg_fill_price, 100000.0);
  EXPECT_DOUBLE_EQ(snap.market_vwap, 100000.0);
  EXPECT_NEAR(snap.arrival_slippage_bps, 0.0, 1e-6);
  EXPECT_DOUBLE_EQ(snap.arrival_slippage_bps, 0.0);
}

TEST(ExecutionMetricsTest, OverfillDecompositionConsistency) {
  ExecutionMetrics metrics(Side::kBuy, 1000);
  metrics.SetArrivalPrice(static_cast<Price>(100000));
  metrics.RecordFill(100200, 1500);
  metrics.SetClosePrice(static_cast<Price>(105000));

  const TcaSnapshot snap = metrics.Compute();
  ExpectAllFinite(snap);
  EXPECT_DOUBLE_EQ(snap.fill_rate, 1.5);
  EXPECT_NEAR(snap.avg_fill_price, 100200.0, 1e-9);
  EXPECT_NEAR(snap.arrival_slippage_bps, 20.0, 1e-6);
  EXPECT_TRUE(snap.fill_rate > 1.0);
  EXPECT_TRUE(snap.has_implementation_shortfall);
  EXPECT_DOUBLE_EQ(snap.is_opportunity_bps, 0.0);
  EXPECT_NEAR(snap.is_execution_bps, 30.0, 1e-6);
  EXPECT_DOUBLE_EQ(snap.is_execution_bps,
                   snap.fill_rate * snap.arrival_slippage_bps);
  EXPECT_DOUBLE_EQ(snap.is_total_bps, snap.is_execution_bps);
  EXPECT_NEAR(snap.is_cost_notional, 300000.0, 1e-6);
  EXPECT_NEAR(snap.is_cost_notional / (snap.arrival_price * snap.total_qty) *
                  1e4,
              snap.is_total_bps, 1e-9);
}

TEST(ExecutionMetricsTest, InvalidAndCrossedBooksWithZeroReferenceStayUnset) {
  // Crossed book with reference_price == 0.
  {
    ExecutionMetrics metrics(Side::kBuy, 100);
    metrics.SetArrivalPrice(TwoSidedSnapshot(100200, 100000, 0, true));
    EXPECT_DOUBLE_EQ(metrics.ArrivalPrice(), 0.0);
    EXPECT_DOUBLE_EQ(metrics.Compute().arrival_price, 0.0);
  }
  // Invalid two-sided book with reference_price == 0.
  {
    ExecutionMetrics metrics(Side::kBuy, 100);
    metrics.SetArrivalPrice(TwoSidedSnapshot(100000, 100100, 0, false));
    EXPECT_DOUBLE_EQ(metrics.ArrivalPrice(), 0.0);
    EXPECT_DOUBLE_EQ(metrics.Compute().arrival_price, 0.0);
  }
  // Invalid one-sided book with reference_price == 0.
  {
    ExecutionMetrics metrics(Side::kBuy, 100);
    metrics.SetArrivalPrice(TwoSidedSnapshot(100000, 0, 0, false));
    EXPECT_DOUBLE_EQ(metrics.ArrivalPrice(), 0.0);
  }
}

TEST(ExecutionMetricsTest, OpportunityCostSignsAndFullFillSuppression) {
  // Buy partial fill, close below arrival -> negative opportunity cost.
  {
    ExecutionMetrics metrics(Side::kBuy, 1000);
    metrics.SetArrivalPrice(static_cast<Price>(100000));
    metrics.RecordFill(100100, 400);
    metrics.SetClosePrice(static_cast<Price>(99000));
    // avg fill slip = 10 bps; filled_fraction = 0.4 -> exec = 4 bps.
    // opp = 0.6 * 1 * (99000-100000)/100000 * 1e4 = -60 bps.
    // total = -56 bps.
    const TcaSnapshot snap = metrics.Compute();
    ExpectAllFinite(snap);
    EXPECT_NEAR(snap.arrival_slippage_bps, 10.0, 1e-6);
    EXPECT_NEAR(snap.is_execution_bps, 4.0, 1e-6);
    EXPECT_NEAR(snap.is_opportunity_bps, -60.0, 1e-6);
    EXPECT_NEAR(snap.is_total_bps, -56.0, 1e-6);
  }
  // Buy full fill, close != arrival -> opportunity cost stays 0.0.
  {
    ExecutionMetrics metrics(Side::kBuy, 1000);
    metrics.SetArrivalPrice(static_cast<Price>(100000));
    metrics.RecordFill(100200, 1000);
    metrics.SetClosePrice(static_cast<Price>(110000));
    const TcaSnapshot snap = metrics.Compute();
    ExpectAllFinite(snap);
    EXPECT_TRUE(snap.has_implementation_shortfall);
    EXPECT_DOUBLE_EQ(snap.is_opportunity_bps, 0.0);
    EXPECT_NEAR(snap.is_execution_bps, 20.0, 1e-6);
    EXPECT_NEAR(snap.is_total_bps, 20.0, 1e-6);
  }
}

TEST(ExecutionMetricsTest, NonPositiveClosePricePreservesPriorClose) {
  ExecutionMetrics metrics(Side::kBuy, 1000);
  metrics.SetArrivalPrice(static_cast<Price>(100000));
  metrics.RecordFill(100200, 600);
  metrics.SetClosePrice(static_cast<Price>(101000));
  EXPECT_NEAR(metrics.Compute().is_opportunity_bps, 40.0, 1e-6);

  metrics.SetClosePrice(static_cast<Price>(0));
  EXPECT_NEAR(metrics.Compute().is_opportunity_bps, 40.0, 1e-6);
  metrics.SetClosePrice(static_cast<Price>(-1));
  EXPECT_NEAR(metrics.Compute().is_opportunity_bps, 40.0, 1e-6);
}

TEST(ExecutionMetricsTest, MissingSnapshotBeforeValidDoesNotLatch) {
  ExecutionMetrics metrics(Side::kBuy, 100);
  metrics.SetArrivalPrice(MarketSnapshot{});
  EXPECT_DOUBLE_EQ(metrics.ArrivalPrice(), 0.0);
  metrics.SetArrivalPrice(TwoSidedSnapshot(100000, 100100, 0, true));
  EXPECT_DOUBLE_EQ(metrics.ArrivalPrice(), 100050.0);
}

}  // namespace
