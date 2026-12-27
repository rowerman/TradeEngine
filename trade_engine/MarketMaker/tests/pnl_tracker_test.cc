#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <limits>

#include "mm/pnl_tracker.h"
#include "trading_common/fixed_point.h"
#include "trading_common/types.h"

namespace {

using trading::Price;
using trading::Qty;
using trading::Side;
using mm::LiquidityRole;
using mm::PnlSnapshot;

constexpr double kEps = 1e-9;

Price PriceOf(double yuan) {
  return trading::ToFixedPrice(yuan);
}

void ExpectPnlIdentity(const PnlSnapshot& snapshot) {
  EXPECT_NEAR(snapshot.gross_pnl,
              snapshot.realized_pnl + snapshot.unrealized_pnl, kEps);
  EXPECT_NEAR(snapshot.net_pnl, snapshot.gross_pnl - snapshot.total_fees, kEps);
  EXPECT_NEAR(snapshot.spread_capture + snapshot.inventory_mtm -
                  snapshot.total_fees,
              snapshot.net_pnl, kEps);
}

TEST(PnlTrackerTest, HandCalculatedLifecycleWithMakerAndTakerFees) {
  mm::PnlFeeConfig fee_config;
  fee_config.maker_fee_bps = -2.0;  // maker rebate
  fee_config.taker_fee_bps = 5.0;
  mm::PositionAndPnlTracker tracker(fee_config);
  EXPECT_DOUBLE_EQ(tracker.fee_config().maker_fee_bps, -2.0);
  EXPECT_DOUBLE_EQ(tracker.fee_config().taker_fee_bps, 5.0);

  // 1) Open long 100 @ 10.0 maker, mid 10.5.
  //    fee = 1000 * (-2e-4) = -0.2, spread = (10.5 - 10.0) * 100 = 50.
  tracker.OnMarkPrice(10.5);
  tracker.OnFill(Side::kBuy, PriceOf(10.0), 100, LiquidityRole::kMaker, 10.5);
  auto s = tracker.snapshot();
  EXPECT_EQ(s.position, 100);
  EXPECT_DOUBLE_EQ(s.avg_entry_price, 10.0);
  EXPECT_DOUBLE_EQ(s.realized_pnl, 0.0);
  EXPECT_DOUBLE_EQ(s.unrealized_pnl, 50.0);
  EXPECT_DOUBLE_EQ(s.gross_pnl, 50.0);
  EXPECT_NEAR(s.maker_fees, -0.2, kEps);
  EXPECT_DOUBLE_EQ(s.taker_fees, 0.0);
  EXPECT_NEAR(s.total_fees, -0.2, kEps);
  EXPECT_NEAR(s.net_pnl, 50.2, kEps);
  EXPECT_DOUBLE_EQ(s.spread_capture, 50.0);
  EXPECT_DOUBLE_EQ(s.inventory_mtm, 0.0);
  EXPECT_DOUBLE_EQ(s.mark_price, 10.5);
  EXPECT_EQ(s.fill_count, std::uint64_t{1});
  EXPECT_EQ(s.traded_volume, 100);
  ExpectPnlIdentity(s);

  // 2) Add long 100 @ 10.5 taker, mid 10.5.
  //    fee = 1050 * 5e-4 = 0.525, avg = (100*10 + 100*10.5)/200 = 10.25.
  tracker.OnFill(Side::kBuy, PriceOf(10.5), 100, LiquidityRole::kTaker, 10.5);
  s = tracker.snapshot();
  EXPECT_EQ(s.position, 200);
  EXPECT_DOUBLE_EQ(s.avg_entry_price, 10.25);
  EXPECT_DOUBLE_EQ(s.realized_pnl, 0.0);
  EXPECT_DOUBLE_EQ(s.unrealized_pnl, 50.0);
  EXPECT_DOUBLE_EQ(s.gross_pnl, 50.0);
  EXPECT_NEAR(s.maker_fees, -0.2, kEps);
  EXPECT_NEAR(s.taker_fees, 0.525, kEps);
  EXPECT_NEAR(s.total_fees, 0.325, kEps);
  EXPECT_NEAR(s.net_pnl, 49.675, kEps);
  EXPECT_DOUBLE_EQ(s.spread_capture, 50.0);
  EXPECT_DOUBLE_EQ(s.inventory_mtm, 0.0);
  EXPECT_EQ(s.fill_count, std::uint64_t{2});
  EXPECT_EQ(s.traded_volume, 200);
  ExpectPnlIdentity(s);

  // 3) Partial close: sell 100 @ 11.0 maker, mid 10.5.
  //    realized = (11.0 - 10.25) * 100 = 75, avg unchanged 10.25.
  //    fee = 1100 * (-2e-4) = -0.22, spread += (11.0 - 10.5) * 100 = 50.
  tracker.OnMarkPrice(11.0);
  tracker.OnFill(Side::kSell, PriceOf(11.0), 100, LiquidityRole::kMaker, 10.5);
  s = tracker.snapshot();
  EXPECT_EQ(s.position, 100);
  EXPECT_DOUBLE_EQ(s.avg_entry_price, 10.25);
  EXPECT_DOUBLE_EQ(s.realized_pnl, 75.0);
  EXPECT_DOUBLE_EQ(s.unrealized_pnl, 75.0);
  EXPECT_DOUBLE_EQ(s.gross_pnl, 150.0);
  EXPECT_NEAR(s.maker_fees, -0.42, kEps);
  EXPECT_NEAR(s.taker_fees, 0.525, kEps);
  EXPECT_NEAR(s.total_fees, 0.105, kEps);
  EXPECT_NEAR(s.net_pnl, 149.895, kEps);
  EXPECT_DOUBLE_EQ(s.spread_capture, 100.0);
  EXPECT_DOUBLE_EQ(s.inventory_mtm, 50.0);
  EXPECT_EQ(s.fill_count, std::uint64_t{3});
  EXPECT_EQ(s.traded_volume, 300);
  ExpectPnlIdentity(s);

  // 4) Flip to short: sell 250 @ 10.0 taker, mid 10.25.
  //    closes 100 long: realized += (10.0 - 10.25) * 100 = -25 -> 50.
  //    opens 150 short with avg_entry_price = 10.0.
  //    fee = 2500 * 5e-4 = 1.25, spread += (10.0 - 10.25) * 250 = -62.5.
  tracker.OnMarkPrice(9.5);
  tracker.OnFill(Side::kSell, PriceOf(10.0), 250, LiquidityRole::kTaker, 10.25);
  s = tracker.snapshot();
  EXPECT_EQ(s.position, -150);
  EXPECT_DOUBLE_EQ(s.avg_entry_price, 10.0);
  EXPECT_DOUBLE_EQ(s.realized_pnl, 50.0);
  EXPECT_DOUBLE_EQ(s.unrealized_pnl, 75.0);
  EXPECT_DOUBLE_EQ(s.gross_pnl, 125.0);
  EXPECT_NEAR(s.maker_fees, -0.42, kEps);
  EXPECT_NEAR(s.taker_fees, 1.775, kEps);
  EXPECT_NEAR(s.total_fees, 1.355, kEps);
  EXPECT_NEAR(s.net_pnl, 123.645, kEps);
  EXPECT_DOUBLE_EQ(s.spread_capture, 37.5);
  EXPECT_DOUBLE_EQ(s.inventory_mtm, 87.5);
  EXPECT_EQ(s.fill_count, std::uint64_t{4});
  EXPECT_EQ(s.traded_volume, 550);
  ExpectPnlIdentity(s);

  // 5) Flip back to long: buy 250 @ 9.5 maker, mid 9.5.
  //    closes 150 short: realized += (10.0 - 9.5) * 150 = 75 -> 125.
  //    opens 100 long with avg_entry_price = 9.5.
  //    fee = 2375 * (-2e-4) = -0.475, spread += 0.
  tracker.OnMarkPrice(10.0);
  tracker.OnFill(Side::kBuy, PriceOf(9.5), 250, LiquidityRole::kMaker, 9.5);
  s = tracker.snapshot();
  EXPECT_EQ(s.position, 100);
  EXPECT_DOUBLE_EQ(s.avg_entry_price, 9.5);
  EXPECT_DOUBLE_EQ(s.realized_pnl, 125.0);
  EXPECT_DOUBLE_EQ(s.unrealized_pnl, 50.0);
  EXPECT_DOUBLE_EQ(s.gross_pnl, 175.0);
  EXPECT_NEAR(s.maker_fees, -0.895, kEps);
  EXPECT_NEAR(s.taker_fees, 1.775, kEps);
  EXPECT_NEAR(s.total_fees, 0.88, kEps);
  EXPECT_NEAR(s.net_pnl, 174.12, kEps);
  EXPECT_DOUBLE_EQ(s.spread_capture, 37.5);
  EXPECT_DOUBLE_EQ(s.inventory_mtm, 137.5);
  EXPECT_EQ(s.fill_count, std::uint64_t{5});
  EXPECT_EQ(s.traded_volume, 800);
  ExpectPnlIdentity(s);

  // 6) Exact full close: sell 100 @ 10.0 taker, mid 10.0.
  //    realized += (10.0 - 9.5) * 100 = 50 -> 175.
  //    fee = 1000 * 5e-4 = 0.5, avg resets to 0.0.
  tracker.OnFill(Side::kSell, PriceOf(10.0), 100, LiquidityRole::kTaker, 10.0);
  s = tracker.snapshot();
  EXPECT_EQ(s.position, 0);
  EXPECT_DOUBLE_EQ(s.avg_entry_price, 0.0);
  EXPECT_DOUBLE_EQ(s.realized_pnl, 175.0);
  EXPECT_DOUBLE_EQ(s.unrealized_pnl, 0.0);
  EXPECT_DOUBLE_EQ(s.gross_pnl, 175.0);
  EXPECT_NEAR(s.maker_fees, -0.895, kEps);
  EXPECT_NEAR(s.taker_fees, 2.275, kEps);
  EXPECT_NEAR(s.total_fees, 1.38, kEps);
  EXPECT_NEAR(s.net_pnl, 173.62, kEps);
  EXPECT_DOUBLE_EQ(s.spread_capture, 37.5);
  EXPECT_DOUBLE_EQ(s.inventory_mtm, 137.5);
  EXPECT_DOUBLE_EQ(s.mark_price, 10.0);
  EXPECT_EQ(s.fill_count, std::uint64_t{6});
  EXPECT_EQ(s.traded_volume, 900);
  ExpectPnlIdentity(s);

  EXPECT_EQ(tracker.position(), 0);
  EXPECT_DOUBLE_EQ(tracker.avg_entry_price(), 0.0);
  EXPECT_NEAR(tracker.net_pnl(), 173.62, kEps);
  EXPECT_NEAR(tracker.total_fees(), 1.38, kEps);
}

TEST(PnlTrackerTest, SpreadCaptureAndInventoryMtmIdentityWithMissingMid) {
  mm::PnlFeeConfig fee_config;
  fee_config.maker_fee_bps = 1.0;
  fee_config.taker_fee_bps = 2.0;
  mm::PositionAndPnlTracker tracker(fee_config);

  // No mark price and no mid: unrealized and spread capture stay 0.
  tracker.OnFill(Side::kBuy, PriceOf(10.0), 10, LiquidityRole::kMaker, 0.0);
  auto s = tracker.snapshot();
  EXPECT_EQ(s.position, 10);
  EXPECT_DOUBLE_EQ(s.avg_entry_price, 10.0);
  EXPECT_DOUBLE_EQ(s.spread_capture, 0.0);
  EXPECT_DOUBLE_EQ(s.unrealized_pnl, 0.0);
  EXPECT_DOUBLE_EQ(s.gross_pnl, 0.0);
  EXPECT_NEAR(s.total_fees, 100.0 * 1e-4, kEps);
  EXPECT_NEAR(s.net_pnl, -0.01, kEps);
  ExpectPnlIdentity(s);

  // Valid mark drives unrealized PnL; inventory_mtm absorbs the spread gap.
  tracker.OnMarkPrice(12.0);
  s = tracker.snapshot();
  EXPECT_DOUBLE_EQ(s.unrealized_pnl, 20.0);
  EXPECT_DOUBLE_EQ(s.gross_pnl, 20.0);
  EXPECT_DOUBLE_EQ(s.spread_capture, 0.0);
  EXPECT_DOUBLE_EQ(s.inventory_mtm, 20.0);
  ExpectPnlIdentity(s);

  // Invalid mid on a closing fill must not touch spread_capture.
  tracker.OnFill(Side::kSell, PriceOf(11.0), 10, LiquidityRole::kTaker,
                 std::numeric_limits<double>::quiet_NaN());
  s = tracker.snapshot();
  EXPECT_EQ(s.position, 0);
  EXPECT_DOUBLE_EQ(s.realized_pnl, 10.0);
  EXPECT_DOUBLE_EQ(s.unrealized_pnl, 0.0);
  EXPECT_DOUBLE_EQ(s.gross_pnl, 10.0);
  EXPECT_DOUBLE_EQ(s.spread_capture, 0.0);
  EXPECT_DOUBLE_EQ(s.inventory_mtm, 10.0);
  ExpectPnlIdentity(s);

  // Positive mid captures edge: sell 20 @ 10.0 with mid 10.5 ->
  // (10.0 - 10.5) * 20 = -10.
  tracker.OnFill(Side::kSell, PriceOf(10.0), 20, LiquidityRole::kMaker, 10.5);
  s = tracker.snapshot();
  EXPECT_DOUBLE_EQ(s.spread_capture, -10.0);
  EXPECT_EQ(s.position, -20);
  EXPECT_DOUBLE_EQ(s.avg_entry_price, 10.0);
  ExpectPnlIdentity(s);
}

TEST(PnlTrackerTest, IgnoresInvalidFillsAndMarks) {
  mm::PositionAndPnlTracker tracker;

  tracker.OnFill(Side::kBuy, PriceOf(10.0), 0, LiquidityRole::kMaker, 10.0);
  tracker.OnFill(Side::kBuy, PriceOf(10.0), -10, LiquidityRole::kMaker, 10.0);
  tracker.OnFill(Side::kBuy, Price{0}, 10, LiquidityRole::kMaker, 10.0);
  tracker.OnFill(Side::kBuy, Price{-100000}, 10, LiquidityRole::kMaker, 10.0);
  tracker.OnFill(static_cast<Side>(2), PriceOf(10.0), 10, LiquidityRole::kMaker,
                 10.0);
  tracker.OnFill(Side::kBuy, PriceOf(10.0), 10,
                 static_cast<LiquidityRole>(9), 10.0);

  PnlSnapshot s = tracker.snapshot();
  EXPECT_EQ(s.position, 0);
  EXPECT_DOUBLE_EQ(s.avg_entry_price, 0.0);
  EXPECT_DOUBLE_EQ(s.realized_pnl, 0.0);
  EXPECT_DOUBLE_EQ(s.unrealized_pnl, 0.0);
  EXPECT_DOUBLE_EQ(s.total_fees, 0.0);
  EXPECT_DOUBLE_EQ(s.maker_fees, 0.0);
  EXPECT_DOUBLE_EQ(s.taker_fees, 0.0);
  EXPECT_DOUBLE_EQ(s.spread_capture, 0.0);
  EXPECT_EQ(s.fill_count, std::uint64_t{0});
  EXPECT_EQ(s.traded_volume, 0);

  tracker.OnMarkPrice(std::numeric_limits<double>::quiet_NaN());
  tracker.OnMarkPrice(std::numeric_limits<double>::infinity());
  tracker.OnMarkPrice(-std::numeric_limits<double>::infinity());
  tracker.OnMarkPrice(0.0);
  tracker.OnMarkPrice(-12.0);
  tracker.OnMarkPrice(Price{0});
  tracker.OnMarkPrice(Price{-100000});
  EXPECT_DOUBLE_EQ(tracker.snapshot().mark_price, 0.0);

  // Valid fills with invalid mids still update inventory but not spread.
  tracker.OnFill(Side::kBuy, PriceOf(10.0), 10, LiquidityRole::kMaker,
                 std::numeric_limits<double>::quiet_NaN());
  tracker.OnFill(Side::kSell, PriceOf(10.0), 10, LiquidityRole::kMaker, -1.0);
  tracker.OnFill(Side::kSell, PriceOf(10.0), 10, LiquidityRole::kTaker, 0.0);
  s = tracker.snapshot();
  EXPECT_EQ(s.position, -10);
  EXPECT_EQ(s.fill_count, std::uint64_t{3});
  EXPECT_EQ(s.traded_volume, 30);
  EXPECT_DOUBLE_EQ(s.spread_capture, 0.0);
  EXPECT_DOUBLE_EQ(s.mark_price, 0.0);
  EXPECT_DOUBLE_EQ(s.unrealized_pnl, 0.0);

  // Price overload converts fixed-point -> yuan; invalid marks don't overwrite.
  tracker.OnMarkPrice(PriceOf(11.5));
  tracker.OnMarkPrice(std::numeric_limits<double>::quiet_NaN());
  tracker.OnMarkPrice(-1.0);
  tracker.OnMarkPrice(Price{-1});
  s = tracker.snapshot();
  EXPECT_DOUBLE_EQ(s.mark_price, 11.5);
  EXPECT_DOUBLE_EQ(s.unrealized_pnl, -15.0);
}

TEST(PnlTrackerTest, QuoteUptimeTracking) {
  mm::PositionAndPnlTracker tracker;
  EXPECT_DOUBLE_EQ(tracker.uptime_ratio(), 0.0);
  auto s = tracker.snapshot();
  EXPECT_EQ(s.total_observed_ns, std::uint64_t{0});
  EXPECT_EQ(s.quote_uptime_ns, std::uint64_t{0});

  // First sample establishes baseline only.
  tracker.OnQuoteState(true, 1000);
  s = tracker.snapshot();
  EXPECT_EQ(s.total_observed_ns, std::uint64_t{0});
  EXPECT_EQ(s.quote_uptime_ns, std::uint64_t{0});
  EXPECT_DOUBLE_EQ(s.uptime_ratio, 0.0);

  tracker.OnQuoteState(true, 2000);  // +1000 quoting
  s = tracker.snapshot();
  EXPECT_EQ(s.total_observed_ns, std::uint64_t{1000});
  EXPECT_EQ(s.quote_uptime_ns, std::uint64_t{1000});
  EXPECT_DOUBLE_EQ(s.uptime_ratio, 1.0);

  tracker.OnQuoteState(false, 2500);  // +500 quoting
  s = tracker.snapshot();
  EXPECT_EQ(s.total_observed_ns, std::uint64_t{1500});
  EXPECT_EQ(s.quote_uptime_ns, std::uint64_t{1500});
  EXPECT_DOUBLE_EQ(s.uptime_ratio, 1.0);

  tracker.OnQuoteState(false, 4000);  // +1500 not quoting
  s = tracker.snapshot();
  EXPECT_EQ(s.total_observed_ns, std::uint64_t{3000});
  EXPECT_EQ(s.quote_uptime_ns, std::uint64_t{1500});
  EXPECT_DOUBLE_EQ(s.uptime_ratio, 0.5);

  // Out-of-order timestamp is ignored without rolling clock or state back.
  tracker.OnQuoteState(true, 3000);
  s = tracker.snapshot();
  EXPECT_EQ(s.total_observed_ns, std::uint64_t{3000});
  EXPECT_EQ(s.quote_uptime_ns, std::uint64_t{1500});
  EXPECT_DOUBLE_EQ(s.uptime_ratio, 0.5);

  // Interval 4000..5000 is measured with the pre-existing false state.
  tracker.OnQuoteState(true, 5000);
  s = tracker.snapshot();
  EXPECT_EQ(s.total_observed_ns, std::uint64_t{4000});
  EXPECT_EQ(s.quote_uptime_ns, std::uint64_t{1500});
  EXPECT_DOUBLE_EQ(s.uptime_ratio, 0.375);

  // Equal timestamp adds zero elapsed time but updates quoted state (already
  // true here); then 5000..6000 counts as quoting.
  tracker.OnQuoteState(true, 5000);
  tracker.OnQuoteState(true, 6000);
  s = tracker.snapshot();
  EXPECT_EQ(s.total_observed_ns, std::uint64_t{5000});
  EXPECT_EQ(s.quote_uptime_ns, std::uint64_t{2500});
  EXPECT_DOUBLE_EQ(s.uptime_ratio, 0.5);
  EXPECT_DOUBLE_EQ(tracker.uptime_ratio(), 0.5);
  EXPECT_GE(s.uptime_ratio, 0.0);
  EXPECT_LE(s.uptime_ratio, 1.0);
}

TEST(PnlTrackerTest, ResetClearsAllMutableState) {
  mm::PnlFeeConfig fee_config;
  fee_config.maker_fee_bps = -1.5;
  fee_config.taker_fee_bps = 3.0;
  mm::PositionAndPnlTracker tracker(fee_config);

  tracker.OnQuoteState(true, 1000);
  tracker.OnQuoteState(true, 2000);  // 1000 ns uptime
  tracker.OnMarkPrice(10.8);
  tracker.OnFill(Side::kBuy, PriceOf(10.0), 100, LiquidityRole::kMaker, 10.5);
  PnlSnapshot before = tracker.snapshot();
  EXPECT_NE(before.position, 0);
  EXPECT_NE(before.total_fees, 0.0);
  EXPECT_NE(before.spread_capture, 0.0);
  EXPECT_NE(before.mark_price, 0.0);
  EXPECT_EQ(before.fill_count, std::uint64_t{1});
  EXPECT_EQ(before.total_observed_ns, std::uint64_t{1000});

  tracker.Reset();
  PnlSnapshot s = tracker.snapshot();
  EXPECT_EQ(s.position, 0);
  EXPECT_DOUBLE_EQ(s.avg_entry_price, 0.0);
  EXPECT_DOUBLE_EQ(s.realized_pnl, 0.0);
  EXPECT_DOUBLE_EQ(s.unrealized_pnl, 0.0);
  EXPECT_DOUBLE_EQ(s.total_fees, 0.0);
  EXPECT_DOUBLE_EQ(s.maker_fees, 0.0);
  EXPECT_DOUBLE_EQ(s.taker_fees, 0.0);
  EXPECT_DOUBLE_EQ(s.gross_pnl, 0.0);
  EXPECT_DOUBLE_EQ(s.net_pnl, 0.0);
  EXPECT_DOUBLE_EQ(s.spread_capture, 0.0);
  EXPECT_DOUBLE_EQ(s.inventory_mtm, 0.0);
  EXPECT_DOUBLE_EQ(s.mark_price, 0.0);
  EXPECT_EQ(s.fill_count, std::uint64_t{0});
  EXPECT_EQ(s.traded_volume, 0);
  EXPECT_EQ(s.quote_uptime_ns, std::uint64_t{0});
  EXPECT_EQ(s.total_observed_ns, std::uint64_t{0});
  EXPECT_DOUBLE_EQ(s.uptime_ratio, 0.0);
  EXPECT_EQ(tracker.position(), 0);
  EXPECT_DOUBLE_EQ(tracker.avg_entry_price(), 0.0);
  EXPECT_DOUBLE_EQ(tracker.net_pnl(), 0.0);
  EXPECT_DOUBLE_EQ(tracker.total_fees(), 0.0);
  EXPECT_DOUBLE_EQ(tracker.uptime_ratio(), 0.0);
  EXPECT_DOUBLE_EQ(tracker.fee_config().maker_fee_bps, -1.5);
  EXPECT_DOUBLE_EQ(tracker.fee_config().taker_fee_bps, 3.0);

  // Quoting baseline is re-established after reset.
  tracker.OnQuoteState(false, 999999);
  s = tracker.snapshot();
  EXPECT_EQ(s.total_observed_ns, std::uint64_t{0});
  EXPECT_DOUBLE_EQ(s.uptime_ratio, 0.0);

  // FillRecord overload works on the fresh state.
  tracker.OnFill(mm::FillRecord{.side = Side::kSell,
                                .price = PriceOf(12.0),
                                .qty = 40,
                                .role = LiquidityRole::kTaker,
                                .mid_price_at_fill = 0.0});
  s = tracker.snapshot();
  EXPECT_EQ(s.position, -40);
  EXPECT_DOUBLE_EQ(s.avg_entry_price, 12.0);
  EXPECT_DOUBLE_EQ(s.realized_pnl, 0.0);
  EXPECT_DOUBLE_EQ(s.unrealized_pnl, 0.0);
  EXPECT_DOUBLE_EQ(s.spread_capture, 0.0);
  EXPECT_NEAR(s.taker_fees, 480.0 * 3e-4, kEps);
  EXPECT_NEAR(s.total_fees, 0.144, kEps);
  EXPECT_NEAR(s.net_pnl, -0.144, kEps);
  ExpectPnlIdentity(s);
}

TEST(PnlTrackerTest, ShortSideAddPartialCloseAndExactFlat) {
  mm::PnlFeeConfig fee_config;
  fee_config.maker_fee_bps = 0.0;
  fee_config.taker_fee_bps = 0.0;
  mm::PositionAndPnlTracker tracker(fee_config);

  // Open short 100 @ 10.0.
  tracker.OnFill(Side::kSell, PriceOf(10.0), 100, LiquidityRole::kMaker, 0.0);
  auto s = tracker.snapshot();
  EXPECT_EQ(s.position, -100);
  EXPECT_DOUBLE_EQ(s.avg_entry_price, 10.0);
  EXPECT_DOUBLE_EQ(s.realized_pnl, 0.0);

  // Add short 100 @ 11.0 -> weighted avg = (100*10 + 100*11) / 200 = 10.5.
  tracker.OnFill(Side::kSell, PriceOf(11.0), 100, LiquidityRole::kMaker, 0.0);
  s = tracker.snapshot();
  EXPECT_EQ(s.position, -200);
  EXPECT_DOUBLE_EQ(s.avg_entry_price, 10.5);
  EXPECT_DOUBLE_EQ(s.realized_pnl, 0.0);

  // Partial close: buy 50 @ 10.0 -> realized = (10.5 - 10.0) * 50 = 25.
  tracker.OnFill(Side::kBuy, PriceOf(10.0), 50, LiquidityRole::kMaker, 0.0);
  s = tracker.snapshot();
  EXPECT_EQ(s.position, -150);
  EXPECT_DOUBLE_EQ(s.avg_entry_price, 10.5);
  EXPECT_DOUBLE_EQ(s.realized_pnl, 25.0);

  // Exact close from short to flat: buy 150 @ 10.5 -> avg resets to 0.0.
  tracker.OnFill(Side::kBuy, PriceOf(10.5), 150, LiquidityRole::kMaker, 0.0);
  s = tracker.snapshot();
  EXPECT_EQ(s.position, 0);
  EXPECT_DOUBLE_EQ(s.avg_entry_price, 0.0);
  EXPECT_DOUBLE_EQ(s.realized_pnl, 25.0);
  EXPECT_DOUBLE_EQ(s.total_fees, 0.0);
  EXPECT_EQ(s.fill_count, std::uint64_t{4});
  EXPECT_EQ(s.traded_volume, 400);
  ExpectPnlIdentity(s);
}

TEST(PnlTrackerTest, RejectsFillThatOverflowsTradedVolumeAtFlatPosition) {
  constexpr Qty kMax = std::numeric_limits<Qty>::max();
  mm::PositionAndPnlTracker tracker;

  // Reach traded_volume == kMax while ending at a position where the next
  // fill would not overflow the signed position.
  tracker.OnFill(Side::kBuy, Price{1}, kMax / 2, LiquidityRole::kMaker, 0.0);
  tracker.OnFill(Side::kSell, Price{1}, kMax / 2 + 1, LiquidityRole::kMaker,
                 0.0);
  auto s = tracker.snapshot();
  EXPECT_EQ(s.position, -1);
  EXPECT_EQ(s.traded_volume, kMax);
  EXPECT_EQ(s.fill_count, std::uint64_t{2});

  // Buying 1 would take the position to flat, so only the volume guard rejects.
  tracker.OnFill(Side::kBuy, Price{1}, 1, LiquidityRole::kMaker, 0.0);
  s = tracker.snapshot();
  EXPECT_EQ(s.position, -1);
  EXPECT_EQ(s.traded_volume, kMax);
  EXPECT_EQ(s.fill_count, std::uint64_t{2});
  EXPECT_DOUBLE_EQ(s.realized_pnl, 0.0);
}

TEST(PnlTrackerTest, ExtremeFiniteMidDoesNotPoisonSpreadCapture) {
  mm::PositionAndPnlTracker tracker;

  const double huge_mid = std::numeric_limits<double>::max();
  tracker.OnFill(Side::kBuy, PriceOf(1.0), 1000, LiquidityRole::kMaker,
                 huge_mid);
  auto s = tracker.snapshot();
  EXPECT_EQ(s.position, 1000);
  EXPECT_DOUBLE_EQ(s.avg_entry_price, 1.0);
  EXPECT_TRUE(std::isfinite(s.spread_capture));
  EXPECT_DOUBLE_EQ(s.spread_capture, 0.0);
  EXPECT_EQ(s.fill_count, std::uint64_t{1});
  EXPECT_EQ(s.traded_volume, 1000);

  // Later normal fills still accumulate spread capture.
  tracker.OnFill(Side::kSell, PriceOf(1.0), 1000, LiquidityRole::kMaker, 2.0);
  s = tracker.snapshot();
  EXPECT_DOUBLE_EQ(s.spread_capture, -1000.0);
  EXPECT_TRUE(std::isfinite(s.spread_capture));
  ExpectPnlIdentity(s);
}

TEST(PnlTrackerTest, RejectsFillsThatOverflowPositionOrVolume) {
  constexpr Qty kMax = std::numeric_limits<Qty>::max();

  mm::PositionAndPnlTracker long_tracker;
  long_tracker.OnFill(Side::kBuy, Price{1}, kMax / 2, LiquidityRole::kMaker,
                      0.0);
  EXPECT_EQ(long_tracker.position(), kMax / 2);
  long_tracker.OnFill(Side::kBuy, Price{1}, kMax / 2 + 10,
                      LiquidityRole::kMaker, 0.0);
  EXPECT_EQ(long_tracker.position(), kMax / 2);
  EXPECT_EQ(long_tracker.snapshot().fill_count, std::uint64_t{1});
  EXPECT_EQ(long_tracker.snapshot().traded_volume, kMax / 2);

  mm::PositionAndPnlTracker short_tracker;
  short_tracker.OnFill(Side::kSell, Price{1}, kMax, LiquidityRole::kMaker,
                       0.0);
  EXPECT_EQ(short_tracker.position(), -kMax);
  EXPECT_EQ(short_tracker.snapshot().fill_count, std::uint64_t{1});
  short_tracker.OnFill(Side::kSell, Price{1}, 1, LiquidityRole::kMaker, 0.0);
  EXPECT_EQ(short_tracker.position(), -kMax);
  // Both position and traded-volume overflow guards reject the second fill.
  EXPECT_EQ(short_tracker.snapshot().fill_count, std::uint64_t{1});
  EXPECT_EQ(short_tracker.snapshot().traded_volume, kMax);
}

}  // namespace
