#include <gtest/gtest.h>

#include <limits>
#include <string>

#include "algo/chase_policy.h"

namespace {

using algo::ChaseConfig;
using algo::ChaseDecision;
using algo::ChasePolicy;
using algo::ChaseStage;
using algo::MarketSnapshot;
using algo::Price;
using algo::Side;
using algo::TimestampMs;

MarketSnapshot MakeSnapshot(Price bid, Price ask, Price limit_up = 0,
                            Price limit_down = 0) {
  MarketSnapshot snapshot;
  snapshot.valid = true;
  snapshot.best_bid = bid;
  snapshot.best_ask = ask;
  snapshot.bid_qty = 100;
  snapshot.ask_qty = 100;
  snapshot.limit_up_price = limit_up;
  snapshot.limit_down_price = limit_down;
  return snapshot;
}

ChaseConfig MakeConfig(TimestampMs mid_delay = 1000,
                       TimestampMs cross_delay = 3000,
                       Price cross_offset = 0) {
  ChaseConfig config;
  config.mid_delay_ms = mid_delay;
  config.cross_delay_ms = cross_delay;
  config.cross_offset_ticks = cross_offset;
  return config;
}

void ExpectInvalid(const ChaseDecision& decision) {
  EXPECT_FALSE(decision.valid);
  EXPECT_EQ(decision.price, 0);
  EXPECT_FALSE(decision.capped_by_limit);
}

TEST(ChasePolicyTest, ValidateConfigAcceptsAndRejects) {
  std::string error = "sentinel";
  EXPECT_TRUE(ChasePolicy::ValidateConfig(ChaseConfig{}, &error));
  EXPECT_TRUE(error.empty());
  EXPECT_TRUE(ChasePolicy::ValidateConfig(MakeConfig(0, 0, 0)));
  EXPECT_TRUE(ChasePolicy::ValidateConfig(MakeConfig(1000, 1000, 0)));
  EXPECT_TRUE(ChasePolicy::ValidateConfig(MakeConfig(0, 5000, 100)));
  EXPECT_TRUE(ChasePolicy::ValidateConfig(
      MakeConfig(std::numeric_limits<TimestampMs>::max(),
                 std::numeric_limits<TimestampMs>::max(),
                 std::numeric_limits<Price>::max())));

  auto expect_invalid = [](const ChaseConfig& config) {
    std::string err = "sentinel";
    EXPECT_FALSE(ChasePolicy::ValidateConfig(config, &err));
    EXPECT_FALSE(err.empty());
    EXPECT_NE(err, "sentinel");
    EXPECT_FALSE(ChasePolicy::ValidateConfig(config));
  };
  expect_invalid(MakeConfig(-1, 3000, 0));
  expect_invalid(MakeConfig(1000, 999, 0));
  expect_invalid(MakeConfig(1000, 3000, -1));
  expect_invalid(MakeConfig(-10, -20, 0));
}

TEST(ChasePolicyTest, ResolveStageBoundaries) {
  const ChaseConfig standard = MakeConfig(1000, 3000, 0);
  EXPECT_EQ(ChasePolicy::ResolveStage(-1000, standard),
            ChaseStage::kPassive);
  EXPECT_EQ(ChasePolicy::ResolveStage(-1, standard), ChaseStage::kPassive);
  EXPECT_EQ(ChasePolicy::ResolveStage(0, standard), ChaseStage::kPassive);
  EXPECT_EQ(ChasePolicy::ResolveStage(999, standard), ChaseStage::kPassive);
  EXPECT_EQ(ChasePolicy::ResolveStage(1000, standard), ChaseStage::kMid);
  EXPECT_EQ(ChasePolicy::ResolveStage(2999, standard), ChaseStage::kMid);
  EXPECT_EQ(ChasePolicy::ResolveStage(3000, standard), ChaseStage::kCross);
  EXPECT_EQ(ChasePolicy::ResolveStage(std::numeric_limits<TimestampMs>::max(),
                                      standard),
            ChaseStage::kCross);
  EXPECT_EQ(ChasePolicy::ResolveStage(
                std::numeric_limits<TimestampMs>::min(), standard),
            ChaseStage::kPassive);

  // Equal delays skip kMid entirely.
  const ChaseConfig equal = MakeConfig(1000, 1000, 0);
  EXPECT_EQ(ChasePolicy::ResolveStage(999, equal), ChaseStage::kPassive);
  EXPECT_EQ(ChasePolicy::ResolveStage(1000, equal), ChaseStage::kCross);

  // Zero delays cross immediately for non-negative elapsed times.
  const ChaseConfig instant = MakeConfig(0, 0, 0);
  EXPECT_EQ(ChasePolicy::ResolveStage(-1, instant), ChaseStage::kPassive);
  EXPECT_EQ(ChasePolicy::ResolveStage(0, instant), ChaseStage::kCross);
}

TEST(ChasePolicyTest, BuyEscalationNormalMarket) {
  const MarketSnapshot snapshot = MakeSnapshot(10000, 10200);
  const ChaseConfig config = MakeConfig(1000, 3000, 0);

  const ChaseDecision passive = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kPassive, snapshot, 0, 100, config);
  ASSERT_TRUE(passive.valid);
  EXPECT_EQ(passive.stage, ChaseStage::kPassive);
  EXPECT_EQ(passive.price, 10000);
  EXPECT_FALSE(passive.capped_by_limit);

  const ChaseDecision mid = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kMid, snapshot, 0, 100, config);
  ASSERT_TRUE(mid.valid);
  EXPECT_EQ(mid.stage, ChaseStage::kMid);
  EXPECT_EQ(mid.price, 10100);
  EXPECT_FALSE(mid.capped_by_limit);

  const ChaseDecision cross = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kCross, snapshot, 0, 100, config);
  ASSERT_TRUE(cross.valid);
  EXPECT_EQ(cross.stage, ChaseStage::kCross);
  EXPECT_EQ(cross.price, 10200);
  EXPECT_FALSE(cross.capped_by_limit);
}

TEST(ChasePolicyTest, SellEscalationNormalMarket) {
  const MarketSnapshot snapshot = MakeSnapshot(10000, 10200);
  const ChaseConfig config = MakeConfig(1000, 3000, 0);

  const ChaseDecision passive = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kPassive, snapshot, 0, 100, config);
  ASSERT_TRUE(passive.valid);
  EXPECT_EQ(passive.stage, ChaseStage::kPassive);
  EXPECT_EQ(passive.price, 10200);
  EXPECT_FALSE(passive.capped_by_limit);

  const ChaseDecision mid = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kMid, snapshot, 0, 100, config);
  ASSERT_TRUE(mid.valid);
  EXPECT_EQ(mid.stage, ChaseStage::kMid);
  EXPECT_EQ(mid.price, 10100);
  EXPECT_FALSE(mid.capped_by_limit);

  const ChaseDecision cross = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kCross, snapshot, 0, 100, config);
  ASSERT_TRUE(cross.valid);
  EXPECT_EQ(cross.stage, ChaseStage::kCross);
  EXPECT_EQ(cross.price, 10000);
  EXPECT_FALSE(cross.capped_by_limit);
}

TEST(ChasePolicyTest, BuyRisingMarketStopsAtLimitPrice) {
  const ChaseConfig config = MakeConfig(1000, 3000, 0);

  // Rising step 1: all stages remain below the 10100 hard limit.
  const MarketSnapshot early = MakeSnapshot(9900, 10100);
  const ChaseDecision p1 = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kPassive, early, 10100, 100, config);
  ASSERT_TRUE(p1.valid);
  EXPECT_EQ(p1.price, 9900);
  EXPECT_FALSE(p1.capped_by_limit);
  const ChaseDecision m1 = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kMid, early, 10100, 100, config);
  ASSERT_TRUE(m1.valid);
  EXPECT_EQ(m1.price, 10000);
  EXPECT_FALSE(m1.capped_by_limit);
  const ChaseDecision c1 = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kCross, early, 10100, 100, config);
  ASSERT_TRUE(c1.valid);
  EXPECT_EQ(c1.price, 10100);
  EXPECT_FALSE(c1.capped_by_limit);

  // Rising step 2: cross targets 10200 but stops exactly at limit_price.
  const MarketSnapshot late = MakeSnapshot(10000, 10200);
  const ChaseDecision p2 = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kPassive, late, 10100, 100, config);
  ASSERT_TRUE(p2.valid);
  EXPECT_EQ(p2.price, 10000);
  EXPECT_FALSE(p2.capped_by_limit);
  const ChaseDecision m2 = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kMid, late, 10100, 100, config);
  ASSERT_TRUE(m2.valid);
  EXPECT_EQ(m2.price, 10100);
  EXPECT_FALSE(m2.capped_by_limit);
  const ChaseDecision c2 = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kCross, late, 10100, 100, config);
  ASSERT_TRUE(c2.valid);
  EXPECT_EQ(c2.price, 10100);
  EXPECT_TRUE(c2.capped_by_limit);

  // Tighter limit clamps mid and cross as well.
  const ChaseDecision m_tight = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kMid, late, 10000, 100, config);
  ASSERT_TRUE(m_tight.valid);
  EXPECT_EQ(m_tight.price, 10000);
  EXPECT_TRUE(m_tight.capped_by_limit);
  const ChaseDecision c_tight = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kCross, late, 10000, 100, config);
  ASSERT_TRUE(c_tight.valid);
  EXPECT_EQ(c_tight.price, 10000);
  EXPECT_TRUE(c_tight.capped_by_limit);
}

TEST(ChasePolicyTest, BuyRisingMarketStopsAtExchangeLimitUp) {
  const ChaseConfig config = MakeConfig(1000, 3000, 0);
  const MarketSnapshot snapshot = MakeSnapshot(10000, 10200, 10100, 0);

  const ChaseDecision passive = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kPassive, snapshot, 0, 100, config);
  ASSERT_TRUE(passive.valid);
  EXPECT_EQ(passive.price, 10000);
  EXPECT_FALSE(passive.capped_by_limit);

  const ChaseDecision mid = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kMid, snapshot, 0, 100, config);
  ASSERT_TRUE(mid.valid);
  EXPECT_EQ(mid.price, 10100);
  EXPECT_FALSE(mid.capped_by_limit);

  const ChaseDecision cross = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kCross, snapshot, 0, 100, config);
  ASSERT_TRUE(cross.valid);
  EXPECT_EQ(cross.price, 10100);
  EXPECT_TRUE(cross.capped_by_limit);

  // Effective upper bound is min(limit_price, limit_up_price).
  const ChaseDecision tighter = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kCross, snapshot, 10000, 100, config);
  ASSERT_TRUE(tighter.valid);
  EXPECT_EQ(tighter.price, 10000);
  EXPECT_TRUE(tighter.capped_by_limit);
}

TEST(ChasePolicyTest, SellFallingMarketStopsAtLimitPrice) {
  const ChaseConfig config = MakeConfig(1000, 3000, 0);

  // Falling step 1: all stages remain at or above the 10100 hard limit.
  const MarketSnapshot early = MakeSnapshot(10100, 10300);
  const ChaseDecision p1 = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kPassive, early, 10100, 100, config);
  ASSERT_TRUE(p1.valid);
  EXPECT_EQ(p1.price, 10300);
  EXPECT_FALSE(p1.capped_by_limit);
  const ChaseDecision m1 = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kMid, early, 10100, 100, config);
  ASSERT_TRUE(m1.valid);
  EXPECT_EQ(m1.price, 10200);
  EXPECT_FALSE(m1.capped_by_limit);
  const ChaseDecision c1 = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kCross, early, 10100, 100, config);
  ASSERT_TRUE(c1.valid);
  EXPECT_EQ(c1.price, 10100);
  EXPECT_FALSE(c1.capped_by_limit);

  // Falling step 2: cross targets 10000 but stops exactly at limit_price.
  const MarketSnapshot late = MakeSnapshot(10000, 10200);
  const ChaseDecision p2 = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kPassive, late, 10100, 100, config);
  ASSERT_TRUE(p2.valid);
  EXPECT_EQ(p2.price, 10200);
  EXPECT_FALSE(p2.capped_by_limit);
  const ChaseDecision m2 = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kMid, late, 10100, 100, config);
  ASSERT_TRUE(m2.valid);
  EXPECT_EQ(m2.price, 10100);
  EXPECT_FALSE(m2.capped_by_limit);
  const ChaseDecision c2 = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kCross, late, 10100, 100, config);
  ASSERT_TRUE(c2.valid);
  EXPECT_EQ(c2.price, 10100);
  EXPECT_TRUE(c2.capped_by_limit);

  // Higher limit clamps passive and mid as well.
  const ChaseDecision m_tight = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kMid, late, 10300, 100, config);
  ASSERT_TRUE(m_tight.valid);
  EXPECT_EQ(m_tight.price, 10300);
  EXPECT_TRUE(m_tight.capped_by_limit);
  const ChaseDecision p_tight = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kPassive, late, 10300, 100, config);
  ASSERT_TRUE(p_tight.valid);
  EXPECT_EQ(p_tight.price, 10300);
  EXPECT_TRUE(p_tight.capped_by_limit);
}

TEST(ChasePolicyTest, SellFallingMarketStopsAtExchangeLimitDown) {
  const ChaseConfig config = MakeConfig(1000, 3000, 0);
  const MarketSnapshot snapshot = MakeSnapshot(10000, 10200, 0, 10100);

  const ChaseDecision passive = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kPassive, snapshot, 0, 100, config);
  ASSERT_TRUE(passive.valid);
  EXPECT_EQ(passive.price, 10200);
  EXPECT_FALSE(passive.capped_by_limit);

  const ChaseDecision mid = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kMid, snapshot, 0, 100, config);
  ASSERT_TRUE(mid.valid);
  EXPECT_EQ(mid.price, 10100);
  EXPECT_FALSE(mid.capped_by_limit);

  const ChaseDecision cross = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kCross, snapshot, 0, 100, config);
  ASSERT_TRUE(cross.valid);
  EXPECT_EQ(cross.price, 10100);
  EXPECT_TRUE(cross.capped_by_limit);

  // Effective lower bound is max(limit_price, limit_down_price).
  const ChaseDecision tighter = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kCross, snapshot, 10200, 100, config);
  ASSERT_TRUE(tighter.valid);
  EXPECT_EQ(tighter.price, 10200);
  EXPECT_TRUE(tighter.capped_by_limit);
}

TEST(ChasePolicyTest, LimitPriceZeroSentinelStillEnforcesExchangeBounds) {
  const ChaseConfig config = MakeConfig(1000, 3000, 0);

  const MarketSnapshot buy_snapshot = MakeSnapshot(10000, 10200, 10100, 9800);
  const ChaseDecision buy_passive = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kPassive, buy_snapshot, 0, 100, config);
  ASSERT_TRUE(buy_passive.valid);
  EXPECT_EQ(buy_passive.price, 10000);
  EXPECT_FALSE(buy_passive.capped_by_limit);
  const ChaseDecision buy_mid = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kMid, buy_snapshot, 0, 100, config);
  ASSERT_TRUE(buy_mid.valid);
  EXPECT_EQ(buy_mid.price, 10100);
  EXPECT_FALSE(buy_mid.capped_by_limit);
  const ChaseDecision buy_cross = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kCross, buy_snapshot, 0, 100, config);
  ASSERT_TRUE(buy_cross.valid);
  EXPECT_EQ(buy_cross.price, 10100);
  EXPECT_TRUE(buy_cross.capped_by_limit);

  const MarketSnapshot sell_snapshot =
      MakeSnapshot(10000, 10200, 10300, 10100);
  const ChaseDecision sell_passive = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kPassive, sell_snapshot, 0, 100, config);
  ASSERT_TRUE(sell_passive.valid);
  EXPECT_EQ(sell_passive.price, 10200);
  EXPECT_FALSE(sell_passive.capped_by_limit);
  const ChaseDecision sell_mid = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kMid, sell_snapshot, 0, 100, config);
  ASSERT_TRUE(sell_mid.valid);
  EXPECT_EQ(sell_mid.price, 10100);
  EXPECT_FALSE(sell_mid.capped_by_limit);
  const ChaseDecision sell_cross = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kCross, sell_snapshot, 0, 100, config);
  ASSERT_TRUE(sell_cross.valid);
  EXPECT_EQ(sell_cross.price, 10100);
  EXPECT_TRUE(sell_cross.capped_by_limit);

  // Negative exchange bounds are treated as unknown / no bound.
  const MarketSnapshot negative = MakeSnapshot(10000, 10200, -100, -100);
  const ChaseDecision buy_neg = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kCross, negative, 0, 100, config);
  ASSERT_TRUE(buy_neg.valid);
  EXPECT_EQ(buy_neg.price, 10200);
  EXPECT_FALSE(buy_neg.capped_by_limit);
  const ChaseDecision sell_neg = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kCross, negative, 0, 100, config);
  ASSERT_TRUE(sell_neg.valid);
  EXPECT_EQ(sell_neg.price, 10000);
  EXPECT_FALSE(sell_neg.capped_by_limit);
}

TEST(ChasePolicyTest, DirectionalTickRounding) {
  const ChaseConfig config = MakeConfig(1000, 3000, 0);

  // Odd number of ticks: midpoint lies between ticks; buy floors, sell ceils.
  const MarketSnapshot three_ticks = MakeSnapshot(10000, 10300);
  const ChaseDecision buy_mid = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kMid, three_ticks, 0, 100, config);
  ASSERT_TRUE(buy_mid.valid);
  EXPECT_EQ(buy_mid.price, 10100);
  EXPECT_FALSE(buy_mid.capped_by_limit);
  const ChaseDecision sell_mid = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kMid, three_ticks, 0, 100, config);
  ASSERT_TRUE(sell_mid.valid);
  EXPECT_EQ(sell_mid.price, 10200);
  EXPECT_FALSE(sell_mid.capped_by_limit);

  // Single-tick spread midpoint is a half tick: buy floors to bid, sell ceils
  // to ask.
  const MarketSnapshot one_tick = MakeSnapshot(10000, 10100);
  const ChaseDecision buy_half = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kMid, one_tick, 0, 100, config);
  ASSERT_TRUE(buy_half.valid);
  EXPECT_EQ(buy_half.price, 10000);
  const ChaseDecision sell_half = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kMid, one_tick, 0, 100, config);
  ASSERT_TRUE(sell_half.valid);
  EXPECT_EQ(sell_half.price, 10100);

  // Non-tick-aligned quotes also round directionally.
  const MarketSnapshot unaligned = MakeSnapshot(10050, 10150);
  const ChaseDecision buy_passive = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kPassive, unaligned, 0, 100, config);
  ASSERT_TRUE(buy_passive.valid);
  EXPECT_EQ(buy_passive.price, 10000);
  EXPECT_FALSE(buy_passive.capped_by_limit);
  const ChaseDecision sell_passive = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kPassive, unaligned, 0, 100, config);
  ASSERT_TRUE(sell_passive.valid);
  EXPECT_EQ(sell_passive.price, 10200);
  EXPECT_FALSE(sell_passive.capped_by_limit);

  const ChaseDecision buy_cross = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kCross, unaligned, 0, 100, config);
  ASSERT_TRUE(buy_cross.valid);
  EXPECT_EQ(buy_cross.price, 10100);
  const ChaseDecision sell_cross = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kCross, unaligned, 0, 100, config);
  ASSERT_TRUE(sell_cross.valid);
  EXPECT_EQ(sell_cross.price, 10100);

  // Midpoint on unaligned quotes is aligned before rounding.
  const ChaseDecision buy_mid_unaligned = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kMid, unaligned, 0, 100, config);
  ASSERT_TRUE(buy_mid_unaligned.valid);
  EXPECT_EQ(buy_mid_unaligned.price, 10100);
  const ChaseDecision sell_mid_unaligned = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kMid, unaligned, 0, 100, config);
  ASSERT_TRUE(sell_mid_unaligned.valid);
  EXPECT_EQ(sell_mid_unaligned.price, 10100);

  // Coarser tick that divides the quotes exactly needs no adjustment.
  const ChaseDecision buy_coarse = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kPassive, unaligned, 0, 50, config);
  ASSERT_TRUE(buy_coarse.valid);
  EXPECT_EQ(buy_coarse.price, 10050);
  const ChaseDecision sell_coarse = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kPassive, unaligned, 0, 50, config);
  ASSERT_TRUE(sell_coarse.valid);
  EXPECT_EQ(sell_coarse.price, 10150);
}

TEST(ChasePolicyTest, CrossOffsetTicksWithinBounds) {
  const MarketSnapshot snapshot = MakeSnapshot(10000, 10200);
  const ChaseConfig config = MakeConfig(1000, 3000, 2);

  const ChaseDecision buy_cross = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kCross, snapshot, 0, 100, config);
  ASSERT_TRUE(buy_cross.valid);
  EXPECT_EQ(buy_cross.price, 10400);
  EXPECT_FALSE(buy_cross.capped_by_limit);

  const ChaseDecision sell_cross = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kCross, snapshot, 0, 100, config);
  ASSERT_TRUE(sell_cross.valid);
  EXPECT_EQ(sell_cross.price, 9800);
  EXPECT_FALSE(sell_cross.capped_by_limit);

  const ChaseConfig one_tick = MakeConfig(1000, 3000, 1);
  const ChaseDecision buy_one = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kCross, snapshot, 0, 100, one_tick);
  ASSERT_TRUE(buy_one.valid);
  EXPECT_EQ(buy_one.price, 10300);
  const ChaseDecision sell_one = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kCross, snapshot, 0, 100, one_tick);
  ASSERT_TRUE(sell_one.valid);
  EXPECT_EQ(sell_one.price, 9900);

  // Offset is ignored for kPassive and kMid.
  const ChaseDecision buy_passive = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kPassive, snapshot, 0, 100, config);
  ASSERT_TRUE(buy_passive.valid);
  EXPECT_EQ(buy_passive.price, 10000);
  const ChaseDecision sell_mid = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kMid, snapshot, 0, 100, config);
  ASSERT_TRUE(sell_mid.valid);
  EXPECT_EQ(sell_mid.price, 10100);
}

TEST(ChasePolicyTest, CrossOffsetClampedByAllBounds) {
  const MarketSnapshot snapshot = MakeSnapshot(10000, 10200);
  const ChaseConfig config = MakeConfig(1000, 3000, 2);

  // Clamped by algo limit_price.
  const ChaseDecision buy_limit = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kCross, snapshot, 10300, 100, config);
  ASSERT_TRUE(buy_limit.valid);
  EXPECT_EQ(buy_limit.price, 10300);
  EXPECT_TRUE(buy_limit.capped_by_limit);
  const ChaseDecision sell_limit = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kCross, snapshot, 9900, 100, config);
  ASSERT_TRUE(sell_limit.valid);
  EXPECT_EQ(sell_limit.price, 9900);
  EXPECT_TRUE(sell_limit.capped_by_limit);

  // Clamped by exchange limit_up / limit_down with limit_price == 0 sentinel.
  const MarketSnapshot buy_up = MakeSnapshot(10000, 10200, 10300, 0);
  const ChaseDecision buy_exchange = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kCross, buy_up, 0, 100, config);
  ASSERT_TRUE(buy_exchange.valid);
  EXPECT_EQ(buy_exchange.price, 10300);
  EXPECT_TRUE(buy_exchange.capped_by_limit);

  const MarketSnapshot sell_down = MakeSnapshot(10000, 10200, 0, 9900);
  const ChaseDecision sell_exchange = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kCross, sell_down, 0, 100, config);
  ASSERT_TRUE(sell_exchange.valid);
  EXPECT_EQ(sell_exchange.price, 9900);
  EXPECT_TRUE(sell_exchange.capped_by_limit);

  // Clamped by the tighter of algo limit and exchange limit.
  const MarketSnapshot both_up = MakeSnapshot(10000, 10200, 10300, 0);
  const ChaseDecision buy_both = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kCross, both_up, 10200, 100, config);
  ASSERT_TRUE(buy_both.valid);
  EXPECT_EQ(buy_both.price, 10200);
  EXPECT_TRUE(buy_both.capped_by_limit);

  const MarketSnapshot both_down = MakeSnapshot(10000, 10200, 0, 9900);
  const ChaseDecision sell_both = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kCross, both_down, 10000, 100, config);
  ASSERT_TRUE(sell_both.valid);
  EXPECT_EQ(sell_both.price, 10000);
  EXPECT_TRUE(sell_both.capped_by_limit);
}

TEST(ChasePolicyTest, EqualBestBidAskIsValid) {
  const ChaseConfig config = MakeConfig(1000, 3000, 0);
  const MarketSnapshot flat = MakeSnapshot(10000, 10000);

  const ChaseDecision buy_passive = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kPassive, flat, 0, 100, config);
  ASSERT_TRUE(buy_passive.valid);
  EXPECT_EQ(buy_passive.price, 10000);
  const ChaseDecision sell_passive = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kPassive, flat, 0, 100, config);
  ASSERT_TRUE(sell_passive.valid);
  EXPECT_EQ(sell_passive.price, 10000);
  const ChaseDecision buy_mid = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kMid, flat, 0, 100, config);
  ASSERT_TRUE(buy_mid.valid);
  EXPECT_EQ(buy_mid.price, 10000);
  const ChaseDecision sell_mid = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kMid, flat, 0, 100, config);
  ASSERT_TRUE(sell_mid.valid);
  EXPECT_EQ(sell_mid.price, 10000);

  const ChaseConfig offset = MakeConfig(1000, 3000, 1);
  const ChaseDecision buy_cross = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kCross, flat, 0, 100, offset);
  ASSERT_TRUE(buy_cross.valid);
  EXPECT_EQ(buy_cross.price, 10100);
  const ChaseDecision sell_cross = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kCross, flat, 0, 100, offset);
  ASSERT_TRUE(sell_cross.valid);
  EXPECT_EQ(sell_cross.price, 9900);
}

TEST(ChasePolicyTest, RejectsInvalidConfigsSnapshotsAndArguments) {
  const MarketSnapshot snapshot = MakeSnapshot(10000, 10200);
  const ChaseConfig config = MakeConfig(1000, 3000, 0);

  // Invalid configs are rejected on every stage, including passive.
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kPassive, snapshot, 0, 100,
      MakeConfig(-1, 3000, 0)));
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kMid, snapshot, 0, 100,
      MakeConfig(1000, 999, 0)));
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kCross, snapshot, 0, 100,
      MakeConfig(1000, 3000, -1)));

  // Unknown stage value.
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kBuy, static_cast<ChaseStage>(99), snapshot, 0, 100, config));

  // Invalid snapshot flag.
  MarketSnapshot invalid = snapshot;
  invalid.valid = false;
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kPassive, invalid, 0, 100, config));

  // Non-positive quotes and crossed book.
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kPassive, MakeSnapshot(0, 10200), 0, 100,
      config));
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kPassive, MakeSnapshot(-100, 10200), 0, 100,
      config));
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kPassive, MakeSnapshot(10000, 0), 0, 100,
      config));
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kPassive, MakeSnapshot(0, 0), 0, 100, config));
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kPassive, MakeSnapshot(-100, -100), 0, 100,
      config));
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kPassive, MakeSnapshot(10200, 10000), 0, 100,
      config));
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kCross, MakeSnapshot(10200, 10000), 0, 100,
      config));

  // Non-positive tick size.
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kPassive, snapshot, 0, 0, config));
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kPassive, snapshot, 0, -100, config));

  // Negative limit_price.
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kPassive, snapshot, -100, 100, config));
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kCross, snapshot, -1, 100, config));
}

TEST(ChasePolicyTest, DegenerateBoundsRejectedOrCollapsedOnGrid) {
  const ChaseConfig config = MakeConfig(1000, 3000, 0);

  // Inverted exchange bounds: no tick-aligned price satisfies both.
  const MarketSnapshot inverted = MakeSnapshot(10000, 10200, 10000, 10200);
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kPassive, inverted, 0, 100, config));
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kCross, inverted, 0, 100, config));

  // Raw bounds overlap but aligned grid interval is empty.
  const MarketSnapshot gap = MakeSnapshot(10000, 10200, 10050, 10150);
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kMid, gap, 0, 100, config));
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kPassive, gap, 0, 100, config));

  // Single aligned price band collapses both sides to that price.
  const MarketSnapshot single = MakeSnapshot(10000, 10200, 10100, 10100);
  const ChaseDecision buy = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kPassive, single, 0, 100, config);
  ASSERT_TRUE(buy.valid);
  EXPECT_EQ(buy.price, 10100);
  EXPECT_FALSE(buy.capped_by_limit);
  const ChaseDecision sell = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kPassive, single, 0, 100, config);
  ASSERT_TRUE(sell.valid);
  EXPECT_EQ(sell.price, 10100);
  EXPECT_FALSE(sell.capped_by_limit);
}

TEST(ChasePolicyTest, OppositeBoundClampingIsNotCapped) {
  const ChaseConfig config = MakeConfig(1000, 3000, 0);

  // Buy raised to limit_down_price above best_bid: not an upper-bound cap.
  const MarketSnapshot buy_raised = MakeSnapshot(10000, 10200, 0, 10100);
  const ChaseDecision buy = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kPassive, buy_raised, 0, 100, config);
  ASSERT_TRUE(buy.valid);
  EXPECT_EQ(buy.price, 10100);
  EXPECT_FALSE(buy.capped_by_limit);

  // Sell lowered to limit_up_price below best_ask: not a lower-bound cap.
  const MarketSnapshot sell_lowered = MakeSnapshot(10000, 10200, 10100, 0);
  const ChaseDecision sell = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kPassive, sell_lowered, 0, 100, config);
  ASSERT_TRUE(sell.valid);
  EXPECT_EQ(sell.price, 10100);
  EXPECT_FALSE(sell.capped_by_limit);
}

TEST(ChasePolicyTest, UnalignedBoundsAndCappedByLimit) {
  const ChaseConfig config = MakeConfig(1000, 3000, 0);

  // Buy raw 10200 capped by unaligned limit 10150 -> aligned 10100, capped.
  const ChaseDecision buy_capped = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kCross, MakeSnapshot(10000, 10200), 10150, 100,
      config);
  ASSERT_TRUE(buy_capped.valid);
  EXPECT_EQ(buy_capped.price, 10100);
  EXPECT_TRUE(buy_capped.capped_by_limit);

  // Buy raw 10150 == unaligned limit 10150 -> aligned 10100, not capped.
  const ChaseDecision buy_equal = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kCross, MakeSnapshot(10000, 10150), 10150, 100,
      config);
  ASSERT_TRUE(buy_equal.valid);
  EXPECT_EQ(buy_equal.price, 10100);
  EXPECT_FALSE(buy_equal.capped_by_limit);

  // Sell raw 10000 raised by unaligned limit 10050 -> aligned 10100, capped.
  const ChaseDecision sell_capped = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kCross, MakeSnapshot(10000, 10200), 10050, 100,
      config);
  ASSERT_TRUE(sell_capped.valid);
  EXPECT_EQ(sell_capped.price, 10100);
  EXPECT_TRUE(sell_capped.capped_by_limit);

  // Buy raw 10150 above aligned limit 10100 -> 10100, not capped.
  const ChaseDecision buy_below = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kCross, MakeSnapshot(10000, 10150), 10100, 100,
      config);
  ASSERT_TRUE(buy_below.valid);
  EXPECT_EQ(buy_below.price, 10100);
  EXPECT_FALSE(buy_below.capped_by_limit);
}

TEST(ChasePolicyTest, OddSpreadWithUnalignedQuotes) {
  const ChaseConfig config = MakeConfig(1000, 3000, 0);
  const MarketSnapshot snapshot = MakeSnapshot(10050, 10151);

  const ChaseDecision buy_mid = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kMid, snapshot, 0, 100, config);
  ASSERT_TRUE(buy_mid.valid);
  EXPECT_EQ(buy_mid.price, 10100);
  EXPECT_FALSE(buy_mid.capped_by_limit);

  const ChaseDecision sell_mid = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kMid, snapshot, 0, 100, config);
  ASSERT_TRUE(sell_mid.valid);
  EXPECT_EQ(sell_mid.price, 10200);
  EXPECT_FALSE(sell_mid.capped_by_limit);
}

TEST(ChasePolicyTest, SellCeilOverflowWithValidUpperBound) {
  constexpr Price kMax = std::numeric_limits<Price>::max();
  const ChaseConfig config = MakeConfig(1000, 3000, 0);
  const MarketSnapshot snapshot = MakeSnapshot(100, kMax, kMax - 1, 0);

  const ChaseDecision sell = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kPassive, snapshot, 0, 2, config);
  ASSERT_TRUE(sell.valid);
  EXPECT_EQ(sell.price, kMax - 1);
  EXPECT_FALSE(sell.capped_by_limit);
}

TEST(ChasePolicyTest, ExactOverflowBoundaries) {
  constexpr Price kMax = std::numeric_limits<Price>::max();
  const ChaseConfig config = MakeConfig(1000, 3000, 0);

  // kMid with spread near kMax stays overflow-free.
  const MarketSnapshot near_max = MakeSnapshot(kMax - 3, kMax);
  const ChaseDecision buy_mid = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kMid, near_max, 0, 1, config);
  ASSERT_TRUE(buy_mid.valid);
  EXPECT_EQ(buy_mid.price, kMax - 2);
  EXPECT_FALSE(buy_mid.capped_by_limit);
  const ChaseDecision sell_mid = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kMid, near_max, 0, 1, config);
  ASSERT_TRUE(sell_mid.valid);
  EXPECT_EQ(sell_mid.price, kMax - 1);
  EXPECT_FALSE(sell_mid.capped_by_limit);

  const MarketSnapshot wide = MakeSnapshot(1, kMax);
  const ChaseDecision wide_buy_mid = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kMid, wide, 0, 1, config);
  ASSERT_TRUE(wide_buy_mid.valid);
  EXPECT_EQ(wide_buy_mid.price, kMax / 2 + 1);
  EXPECT_FALSE(wide_buy_mid.capped_by_limit);
  const ChaseDecision wide_sell_mid = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kMid, wide, 0, 1, config);
  ASSERT_TRUE(wide_sell_mid.valid);
  EXPECT_EQ(wide_sell_mid.price, kMax / 2 + 1);
  EXPECT_FALSE(wide_sell_mid.capped_by_limit);

  // kCross offset_ticks product boundary: kMax / tick passes, +1 overflows.
  const MarketSnapshot small = MakeSnapshot(1, 7);
  const Price max_offset_ticks = kMax / 100;
  const ChaseDecision buy_cross_max = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kCross, small, 0, 100,
      MakeConfig(1000, 3000, max_offset_ticks));
  ASSERT_TRUE(buy_cross_max.valid);
  EXPECT_EQ(buy_cross_max.price, max_offset_ticks * 100);
  EXPECT_FALSE(buy_cross_max.capped_by_limit);
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kCross, small, 0, 100,
      MakeConfig(1000, 3000, max_offset_ticks + 1)));

  // kCross addition boundary: offset == kMax - best_ask passes, +1 overflows.
  const MarketSnapshot one_tick = MakeSnapshot(50, 100);
  const Price max_offset = kMax - 100;
  const ChaseDecision buy_cross_add = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kCross, one_tick, 0, 1,
      MakeConfig(1000, 3000, max_offset));
  ASSERT_TRUE(buy_cross_add.valid);
  EXPECT_EQ(buy_cross_add.price, kMax);
  EXPECT_FALSE(buy_cross_add.capped_by_limit);
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kCross, one_tick, 0, 1,
      MakeConfig(1000, 3000, max_offset + 1)));
}

TEST(ChasePolicyTest, ResolveStageFailsSafeOnInvalidConfig) {
  const TimestampMs probes[] = {-1,
                                0,
                                500,
                                1500,
                                5000,
                                std::numeric_limits<TimestampMs>::max()};

  // Negative mid_delay_ms fails safe to kPassive.
  const ChaseConfig negative_mid = MakeConfig(-1, 3000, 0);
  for (const TimestampMs elapsed : probes) {
    EXPECT_EQ(ChasePolicy::ResolveStage(elapsed, negative_mid),
              ChaseStage::kPassive);
  }

  // cross_delay_ms < mid_delay_ms fails safe to kPassive.
  const ChaseConfig inverted_delays = MakeConfig(1000, 999, 0);
  for (const TimestampMs elapsed : probes) {
    EXPECT_EQ(ChasePolicy::ResolveStage(elapsed, inverted_delays),
              ChaseStage::kPassive);
  }

  // Both delays negative also fail safe.
  const ChaseConfig both_negative = MakeConfig(-10, -20, 0);
  for (const TimestampMs elapsed : probes) {
    EXPECT_EQ(ChasePolicy::ResolveStage(elapsed, both_negative),
              ChaseStage::kPassive);
  }
}

TEST(ChasePolicyTest, OverflowAndNonPositiveTargetSafety) {
  constexpr Price kMax = std::numeric_limits<Price>::max();
  const ChaseConfig config = MakeConfig(1000, 3000, 0);

  // Cross offset tick product overflow.
  const ChaseConfig huge_offset = MakeConfig(1000, 3000, kMax);
  const MarketSnapshot normal = MakeSnapshot(10000, 10200);
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kCross, normal, 0, 100, huge_offset));
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kCross, normal, 0, 100, huge_offset));

  // Cross buy addition overflow near kMax.
  const MarketSnapshot near_max = MakeSnapshot(kMax - 100, kMax);
  const ChaseConfig offset100 = MakeConfig(1000, 3000, 100);
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kCross, near_max, 0, 1, offset100));
  // Zero offset remains valid at the extreme.
  const ChaseDecision buy_zero = ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kCross, near_max, 0, 1, config);
  ASSERT_TRUE(buy_zero.valid);
  EXPECT_EQ(buy_zero.price, kMax);
  EXPECT_FALSE(buy_zero.capped_by_limit);

  // Sell cross offset reaching or underflowing zero is rejected.
  const MarketSnapshot small = MakeSnapshot(100, 200);
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kCross, small, 0, 100,
      MakeConfig(1000, 3000, 1)));
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kCross, small, 0, 100,
      MakeConfig(1000, 3000, 2)));
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kCross, near_max, 0, 1, huge_offset));

  // Sell CeilPriceToTick overflow at kMax with an even tick.
  const MarketSnapshot odd_max = MakeSnapshot(kMax - 1, kMax);
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kPassive, odd_max, 0, 2, config));

  // Buy ClampPriceToBounds Ceil(lower) overflow.
  MarketSnapshot lower_max = normal;
  lower_max.limit_down_price = kMax;
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kPassive, lower_max, 0, 2, config));

  // Aligned price <= 0 is rejected (buy floors to zero).
  const MarketSnapshot tiny = MakeSnapshot(50, 150);
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kPassive, tiny, 0, 100, config));
  const MarketSnapshot tiny_mid = MakeSnapshot(50, 100);
  ExpectInvalid(ChasePolicy::ComputePrice(
      Side::kBuy, ChaseStage::kMid, tiny_mid, 0, 100, config));
  // Sell ceiling of a positive raw quote stays positive.
  const ChaseDecision sell_tiny = ChasePolicy::ComputePrice(
      Side::kSell, ChaseStage::kPassive, tiny, 0, 100, config);
  ASSERT_TRUE(sell_tiny.valid);
  EXPECT_EQ(sell_tiny.price, 200);
}

}  // namespace
