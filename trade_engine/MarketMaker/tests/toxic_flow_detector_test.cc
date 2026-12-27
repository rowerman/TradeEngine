#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <limits>

#include "gateway/protocol/md_wire.h"
#include "mm/toxic_flow_detector.h"
#include "trading_common/fixed_point.h"
#include "trading_common/types.h"

namespace {

using gateway::wire::TradeMessage;
using mm::BookLevel;
using mm::TopOfBook;
using mm::ToxicFlowConfig;
using mm::ToxicFlowDetector;
using mm::ToxicFlowSignal;

constexpr double kBpsEps = 1e-9;
constexpr double kEmaEps = 1e-9;

TopOfBook MakeTop(double bid_price, double ask_price,
                  trading::Qty bid_qty = 100,
                  trading::Qty ask_qty = 100) {
  TopOfBook top;
  top.best_bid = BookLevel{trading::ToFixedPrice(bid_price), bid_qty, 1};
  top.best_ask = BookLevel{trading::ToFixedPrice(ask_price), ask_qty, 1};
  return top;
}

TradeMessage MakeTrade(trading::Side side, trading::Qty qty,
                       std::uint64_t timestamp_ns = 0) {
  TradeMessage trade;
  trade.timestamp_ns = timestamp_ns;
  trade.qty = qty;
  trade.side = side;
  trade.price = trading::ToFixedPrice(100.0);
  return trade;
}

ToxicFlowConfig UnitAlphaConfig() {
  ToxicFlowConfig config;
  config.ofi_ema_alpha = 1.0;
  config.tfi_ema_alpha = 1.0;
  config.ofi_widen_threshold = 1e9;
  config.ofi_pull_threshold = 1e9;
  config.tfi_widen_threshold = 1e9;
  config.tfi_pull_threshold = 1e9;
  return config;
}

TEST(ToxicFlowDetectorTest, OfiFormulaExactChecks) {
  // Bid price up: +curr_bid_qty (ask unchanged and same qty => 0).
  {
    ToxicFlowDetector det(UnitAlphaConfig());
    det.OnBookUpdate(MakeTop(100.00, 102.00, 10, 20), 0);
    det.OnBookUpdate(MakeTop(101.00, 102.00, 15, 20), 1);
    EXPECT_NEAR(det.signal().ofi_last, 15.0, kEmaEps);
  }
  // Bid price unchanged: curr_bid_qty - prev_bid_qty (ask unchanged qty).
  {
    ToxicFlowDetector det(UnitAlphaConfig());
    det.OnBookUpdate(MakeTop(100.00, 102.00, 10, 20), 0);
    det.OnBookUpdate(MakeTop(100.00, 102.00, 25, 20), 1);
    EXPECT_NEAR(det.signal().ofi_last, 15.0, kEmaEps);
  }
  // Bid price down: -prev_bid_qty (ask unchanged qty).
  {
    ToxicFlowDetector det(UnitAlphaConfig());
    det.OnBookUpdate(MakeTop(100.00, 102.00, 10, 20), 0);
    det.OnBookUpdate(MakeTop(99.00, 102.00, 5, 20), 1);
    EXPECT_NEAR(det.signal().ofi_last, -10.0, kEmaEps);
  }
  // Ask price down: -curr_ask_qty (bid unchanged qty).
  {
    ToxicFlowDetector det(UnitAlphaConfig());
    det.OnBookUpdate(MakeTop(100.00, 102.00, 10, 20), 0);
    det.OnBookUpdate(MakeTop(100.00, 101.00, 10, 8), 1);
    EXPECT_NEAR(det.signal().ofi_last, -8.0, kEmaEps);
  }
  // Ask price unchanged: -(curr_ask_qty - prev_ask_qty).
  {
    ToxicFlowDetector det(UnitAlphaConfig());
    det.OnBookUpdate(MakeTop(100.00, 102.00, 10, 20), 0);
    det.OnBookUpdate(MakeTop(100.00, 102.00, 10, 27), 1);
    EXPECT_NEAR(det.signal().ofi_last, -7.0, kEmaEps);
  }
  // Ask price up: +prev_ask_qty (bid unchanged qty).
  {
    ToxicFlowDetector det(UnitAlphaConfig());
    det.OnBookUpdate(MakeTop(100.00, 102.00, 10, 20), 0);
    det.OnBookUpdate(MakeTop(100.00, 103.00, 10, 30), 1);
    EXPECT_NEAR(det.signal().ofi_last, 20.0, kEmaEps);
  }
  // Bid and ask contributions combine with correct signs.
  {
    ToxicFlowDetector det(UnitAlphaConfig());
    det.OnBookUpdate(MakeTop(100.00, 102.00, 10, 20), 0);
    // bid up (+15) and ask down (-5) => net +10.
    det.OnBookUpdate(MakeTop(101.00, 101.50, 15, 5), 1);
    EXPECT_NEAR(det.signal().ofi_last, 10.0, kEmaEps);
  }
}

TEST(ToxicFlowDetectorTest, StrictOfiTfiSeparation) {
  ToxicFlowDetector det(UnitAlphaConfig());

  det.OnBookUpdate(MakeTop(100.00, 102.00, 10, 10), 0);
  det.OnBookUpdate(MakeTop(100.00, 102.00, 60, 10), 1);
  ToxicFlowSignal s = det.signal();
  EXPECT_NEAR(s.ofi_last, 50.0, kEmaEps);
  EXPECT_NEAR(s.ofi_ema, 50.0, kEmaEps);
  EXPECT_DOUBLE_EQ(s.tfi_last, 0.0);
  EXPECT_DOUBLE_EQ(s.tfi_ema, 0.0);

  det.OnTrade(MakeTrade(trading::Side::kBuy, 40));
  s = det.signal();
  EXPECT_NEAR(s.tfi_last, 40.0, kEmaEps);
  EXPECT_NEAR(s.tfi_ema, 40.0, kEmaEps);
  EXPECT_NEAR(s.ofi_last, 50.0, kEmaEps);
  EXPECT_NEAR(s.ofi_ema, 50.0, kEmaEps);

  // Another book update leaves TFI untouched.
  det.OnBookUpdate(MakeTop(100.00, 102.00, 70, 10), 2);
  s = det.signal();
  EXPECT_NEAR(s.ofi_last, 10.0, kEmaEps);
  EXPECT_NEAR(s.ofi_ema, 10.0, kEmaEps);
  EXPECT_NEAR(s.tfi_last, 40.0, kEmaEps);
  EXPECT_NEAR(s.tfi_ema, 40.0, kEmaEps);
}

TEST(ToxicFlowDetectorTest, NoDoubleCountingOnSimultaneousSweep) {
  ToxicFlowConfig config = UnitAlphaConfig();
  config.ofi_widen_threshold = 50.0;
  config.ofi_pull_threshold = 1000.0;
  config.tfi_widen_threshold = 30.0;
  config.tfi_pull_threshold = 1000.0;
  config.widen_bps_per_unit = 0.1;
  config.max_extra_spread_bps = 50.0;

  ToxicFlowDetector det(config);
  det.OnBookUpdate(MakeTop(100.00, 102.00, 10, 10), 0);
  det.OnBookUpdate(MakeTop(100.00, 102.00, 110, 10), 1);
  det.OnTrade(MakeTrade(trading::Side::kBuy, 100));

  ToxicFlowSignal s = det.signal();
  EXPECT_NEAR(s.ofi_ema, 100.0, kEmaEps);
  EXPECT_NEAR(s.tfi_ema, 100.0, kEmaEps);

  const double ofi_widen = (100.0 - 50.0) * 0.1;  // 5.0
  const double tfi_widen = (100.0 - 30.0) * 0.1;  // 7.0
  EXPECT_NEAR(s.extra_spread_bps, std::max(ofi_widen, tfi_widen),
              kBpsEps);
  // Explicitly NOT their sum.
  EXPECT_LT(s.extra_spread_bps, ofi_widen + tfi_widen - kBpsEps);

  // Cap applies to the max.
  ToxicFlowConfig capped = config;
  capped.max_extra_spread_bps = 3.0;
  ToxicFlowDetector det_capped(capped);
  det_capped.OnBookUpdate(MakeTop(100.00, 102.00, 10, 10), 0);
  det_capped.OnBookUpdate(MakeTop(100.00, 102.00, 110, 10), 1);
  det_capped.OnTrade(MakeTrade(trading::Side::kBuy, 100));
  EXPECT_NEAR(det_capped.signal().extra_spread_bps, 3.0, kBpsEps);
}

TEST(ToxicFlowDetectorTest, OneSidedSweepPullsThreatenedSide) {
  ToxicFlowConfig config = UnitAlphaConfig();
  config.ofi_pull_threshold = 200.0;
  config.tfi_pull_threshold = 120.0;
  config.ofi_widen_threshold = 50.0;
  config.tfi_widen_threshold = 30.0;

  // Aggressive sell wave via trades: threatens our resting BID.
  {
    ToxicFlowDetector det(config);
    det.OnTrade(MakeTrade(trading::Side::kSell, 150));
    ToxicFlowSignal s = det.signal();
    EXPECT_NEAR(s.tfi_ema, -150.0, kEmaEps);
    EXPECT_TRUE(s.pull_bid);
    EXPECT_FALSE(s.pull_ask);
    EXPECT_TRUE(s.tfi_triggered);
    EXPECT_FALSE(s.ofi_triggered);
  }
  // Aggressive buy wave via trades: threatens our resting ASK.
  {
    ToxicFlowDetector det(config);
    det.OnTrade(MakeTrade(trading::Side::kBuy, 150));
    ToxicFlowSignal s = det.signal();
    EXPECT_NEAR(s.tfi_ema, 150.0, kEmaEps);
    EXPECT_TRUE(s.pull_ask);
    EXPECT_FALSE(s.pull_bid);
    EXPECT_TRUE(s.tfi_triggered);
    EXPECT_FALSE(s.ofi_triggered);
  }
  // Selling pressure via book (bid collapses): threatens BID.
  {
    ToxicFlowDetector det(config);
    det.OnBookUpdate(MakeTop(100.00, 102.00, 300, 10), 0);
    det.OnBookUpdate(MakeTop(99.00, 102.00, 5, 10), 1);
    ToxicFlowSignal s = det.signal();
    EXPECT_NEAR(s.ofi_ema, -300.0, kEmaEps);
    EXPECT_TRUE(s.pull_bid);
    EXPECT_FALSE(s.pull_ask);
    EXPECT_TRUE(s.ofi_triggered);
    EXPECT_FALSE(s.tfi_triggered);
  }
  // Buying pressure via book (ask lifts): threatens ASK.
  {
    ToxicFlowDetector det(config);
    det.OnBookUpdate(MakeTop(100.00, 102.00, 10, 300), 0);
    det.OnBookUpdate(MakeTop(100.00, 103.00, 10, 5), 1);
    ToxicFlowSignal s = det.signal();
    EXPECT_NEAR(s.ofi_ema, 300.0, kEmaEps);
    EXPECT_TRUE(s.pull_ask);
    EXPECT_FALSE(s.pull_bid);
  }
}

TEST(ToxicFlowDetectorTest, InvalidBookAndTradeIgnored) {
  ToxicFlowDetector det(UnitAlphaConfig());
  det.OnBookUpdate(MakeTop(100.00, 102.00, 10, 10), 0);
  det.OnBookUpdate(MakeTop(100.00, 102.00, 60, 10), 1);
  det.OnTrade(MakeTrade(trading::Side::kBuy, 40));
  const ToxicFlowSignal before = det.signal();

  TopOfBook missing_bid;
  missing_bid.best_ask = BookLevel{trading::ToFixedPrice(102.0), 10, 1};
  TopOfBook missing_ask;
  missing_ask.best_bid = BookLevel{trading::ToFixedPrice(100.0), 10, 1};

  det.OnBookUpdate(missing_bid, 2);
  det.OnBookUpdate(missing_ask, 3);
  det.OnBookUpdate(MakeTop(102.00, 100.00, 10, 10), 4);  // crossed
  det.OnBookUpdate(MakeTop(100.00, 100.00, 10, 10), 5);  // locked/crossed
  det.OnBookUpdate(MakeTop(-1.0, 102.0, 10, 10), 6);     // non-positive price
  det.OnBookUpdate(MakeTop(100.0, 102.0, -5, 10), 7);    // negative qty

  // Invalid trades: zero qty, negative qty, invalid side enum.
  det.OnTrade(MakeTrade(trading::Side::kBuy, 0));
  det.OnTrade(MakeTrade(trading::Side::kSell, -10));
  det.OnTrade(MakeTrade(static_cast<trading::Side>(99), 10));

  const ToxicFlowSignal after = det.signal();
  EXPECT_DOUBLE_EQ(after.ofi_last, before.ofi_last);
  EXPECT_DOUBLE_EQ(after.ofi_ema, before.ofi_ema);
  EXPECT_DOUBLE_EQ(after.tfi_last, before.tfi_last);
  EXPECT_DOUBLE_EQ(after.tfi_ema, before.tfi_ema);
  EXPECT_EQ(after.extra_spread_bps, before.extra_spread_bps);
  EXPECT_EQ(after.pull_bid, before.pull_bid);
  EXPECT_EQ(after.pull_ask, before.pull_ask);

  // Prior book state is intact: a valid update computes from the last good
  // top (bid 100/ask 102, bid qty 60). Asking price up 102 -> 103 adds
  // +prev_ask_qty (10); bid unchanged qty 60 adds 0 => +10.
  det.OnBookUpdate(MakeTop(100.00, 103.00, 60, 10), 8);
  EXPECT_NEAR(det.signal().ofi_last, 10.0, kEmaEps);
}

TEST(ToxicFlowDetectorTest, TimeBasedDecayReducesStaleEmas) {
  constexpr std::uint64_t kHalfLife = 1'000'000'000ULL;

  // TFI decay: first buy 100 at t=0 with alpha=0.5 => ema=50.
  // Half-life later, sell 100: decay 50 -> 25, then 0.5*25+0.5*(-100) = -37.5.
  {
    ToxicFlowConfig config = UnitAlphaConfig();
    config.tfi_ema_alpha = 0.5;
    config.decay_half_life_ns = kHalfLife;
    ToxicFlowDetector det(config);
    det.OnTrade(MakeTrade(trading::Side::kBuy, 100, 0));
    EXPECT_NEAR(det.signal().tfi_ema, 50.0, kEmaEps);
    det.OnTrade(MakeTrade(trading::Side::kSell, 100, kHalfLife));
    EXPECT_NEAR(det.signal().tfi_ema, -37.5, kEmaEps);
  }
  // Same sequence without decay: 0.5*50 + 0.5*(-100) = -25.
  {
    ToxicFlowConfig config = UnitAlphaConfig();
    config.tfi_ema_alpha = 0.5;
    config.decay_half_life_ns = 0;
    ToxicFlowDetector det(config);
    det.OnTrade(MakeTrade(trading::Side::kBuy, 100, 0));
    det.OnTrade(MakeTrade(trading::Side::kSell, 100, kHalfLife));
    EXPECT_NEAR(det.signal().tfi_ema, -25.0, kEmaEps);
  }
  // OFI decay: seed, +100 step at t=0 => ema=50.
  // Half-life later step=0: decay 50 -> 25, then 0.5*25 + 0.5*0 = 12.5.
  {
    ToxicFlowConfig config = UnitAlphaConfig();
    config.ofi_ema_alpha = 0.5;
    config.decay_half_life_ns = kHalfLife;
    ToxicFlowDetector det(config);
    det.OnBookUpdate(MakeTop(100.00, 102.00, 10, 10), 0);
    det.OnBookUpdate(MakeTop(100.00, 102.00, 110, 10), 0);
    EXPECT_NEAR(det.signal().ofi_ema, 50.0, kEmaEps);
    det.OnBookUpdate(MakeTop(100.00, 102.00, 110, 10), kHalfLife);
    EXPECT_NEAR(det.signal().ofi_ema, 12.5, kEmaEps);
  }
  // Same OFI sequence without decay stays at 25.
  {
    ToxicFlowConfig config = UnitAlphaConfig();
    config.ofi_ema_alpha = 0.5;
    config.decay_half_life_ns = 0;
    ToxicFlowDetector det(config);
    det.OnBookUpdate(MakeTop(100.00, 102.00, 10, 10), 0);
    det.OnBookUpdate(MakeTop(100.00, 102.00, 110, 10), 0);
    det.OnBookUpdate(MakeTop(100.00, 102.00, 110, 10), kHalfLife);
    EXPECT_NEAR(det.signal().ofi_ema, 25.0, kEmaEps);
  }
}

TEST(ToxicFlowDetectorTest, ConfigSanitization) {
  ToxicFlowConfig config;
  config.ofi_ema_alpha = std::numeric_limits<double>::quiet_NaN();
  config.tfi_ema_alpha = 2.5;  // clamped to 1.0
  config.ofi_widen_threshold = -10.0;
  config.ofi_pull_threshold = 5.0;  // < widen -> raised to widen
  config.tfi_widen_threshold = std::numeric_limits<double>::infinity();
  config.tfi_pull_threshold = 10.0;
  config.max_extra_spread_bps = -1.0;  // clamped to 0
  config.widen_bps_per_unit = -0.5;    // clamped to 0

  ToxicFlowDetector det(config);
  const ToxicFlowConfig& c = det.config();
  const ToxicFlowConfig d;
  EXPECT_DOUBLE_EQ(c.ofi_ema_alpha, d.ofi_ema_alpha);
  EXPECT_DOUBLE_EQ(c.tfi_ema_alpha, 1.0);
  EXPECT_DOUBLE_EQ(c.ofi_widen_threshold, d.ofi_widen_threshold);
  EXPECT_DOUBLE_EQ(c.ofi_pull_threshold, c.ofi_widen_threshold);
  EXPECT_DOUBLE_EQ(c.tfi_widen_threshold, d.tfi_widen_threshold);
  EXPECT_DOUBLE_EQ(c.tfi_pull_threshold, d.tfi_widen_threshold);
  EXPECT_DOUBLE_EQ(c.max_extra_spread_bps, 0.0);
  EXPECT_DOUBLE_EQ(c.widen_bps_per_unit, 0.0);
}

TEST(ToxicFlowDetectorTest, ResetClearsAllState) {
  ToxicFlowConfig config = UnitAlphaConfig();
  config.ofi_pull_threshold = 50.0;
  config.tfi_pull_threshold = 30.0;
  config.ofi_widen_threshold = 10.0;
  config.tfi_widen_threshold = 10.0;
  ToxicFlowDetector det(config);

  det.OnBookUpdate(MakeTop(100.00, 102.00, 10, 10), 0);
  det.OnBookUpdate(MakeTop(100.00, 102.00, 300, 10), 1);
  det.OnTrade(MakeTrade(trading::Side::kBuy, 150));
  const ToxicFlowSignal active = det.signal();
  ASSERT_TRUE(active.ofi_triggered);
  ASSERT_TRUE(active.tfi_triggered);
  ASSERT_TRUE(active.pull_ask);
  ASSERT_GT(active.extra_spread_bps, 0.0);

  det.Reset();
  const ToxicFlowSignal cleared = det.signal();
  EXPECT_DOUBLE_EQ(cleared.ofi_last, 0.0);
  EXPECT_DOUBLE_EQ(cleared.ofi_ema, 0.0);
  EXPECT_DOUBLE_EQ(cleared.tfi_last, 0.0);
  EXPECT_DOUBLE_EQ(cleared.tfi_ema, 0.0);
  EXPECT_DOUBLE_EQ(cleared.extra_spread_bps, 0.0);
  EXPECT_FALSE(cleared.pull_bid);
  EXPECT_FALSE(cleared.pull_ask);
  EXPECT_FALSE(cleared.ofi_triggered);
  EXPECT_FALSE(cleared.tfi_triggered);

  // After Reset the detector re-seeds its book rather than diffing against
  // stale state: first update yields ofi_last == 0, second diffs from it.
  det.OnBookUpdate(MakeTop(100.00, 102.00, 10, 10), 10);
  EXPECT_DOUBLE_EQ(det.signal().ofi_last, 0.0);
  det.OnBookUpdate(MakeTop(100.00, 102.00, 40, 10), 11);
  EXPECT_NEAR(det.signal().ofi_last, 30.0, kEmaEps);
  EXPECT_NEAR(det.signal().ofi_ema, 30.0, kEmaEps);
}

}  // namespace
