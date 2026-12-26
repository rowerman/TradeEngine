#include <gtest/gtest.h>

#include <limits>
#include <string>

#include "algo/executors/sniper_executor.h"

namespace {

using algo::MarketSnapshot;
using algo::OrderType;
using algo::ParentOrder;
using algo::ParentState;
using algo::Price;
using algo::Qty;
using algo::Side;
using algo::SniperConfig;
using algo::SniperDecision;
using algo::SniperExecutor;

ParentOrder MakeParent(Side side, Qty total_qty, Qty lot_size, Qty filled = 0,
                       Qty pending_new = 0, Qty live = 0,
                       Qty pending_cancel = 0,
                       ParentState state = ParentState::kActive) {
  ParentOrder parent;
  parent.side = side;
  parent.total_qty = total_qty;
  parent.lot_size = lot_size;
  parent.state = state;
  parent.filled_qty = filled;
  parent.pending_new_leaves = pending_new;
  parent.live_leaves = live;
  parent.pending_cancel_leaves = pending_cancel;
  parent.remaining_qty =
      total_qty - filled - pending_new - live - pending_cancel;
  return parent;
}

MarketSnapshot MakeBuySnapshot(Price best_ask, Qty ask_qty,
                               Price best_bid = 9900, Qty bid_qty = 100) {
  MarketSnapshot snapshot;
  snapshot.valid = true;
  snapshot.best_ask = best_ask;
  snapshot.ask_qty = ask_qty;
  snapshot.best_bid = best_bid;
  snapshot.bid_qty = bid_qty;
  return snapshot;
}

MarketSnapshot MakeSellSnapshot(Price best_bid, Qty bid_qty,
                                Price best_ask = 10100, Qty ask_qty = 100) {
  MarketSnapshot snapshot;
  snapshot.valid = true;
  snapshot.best_bid = best_bid;
  snapshot.bid_qty = bid_qty;
  snapshot.best_ask = best_ask;
  snapshot.ask_qty = ask_qty;
  return snapshot;
}

SniperConfig MakeConfig(Qty trigger_qty = 0, Qty max_qty = 0,
                        Qty min_qty = 0) {
  SniperConfig config;
  config.min_trigger_qty = trigger_qty;
  config.max_order_qty = max_qty;
  config.min_order_qty = min_qty;
  return config;
}

void ExpectSilent(const SniperDecision& decision) {
  EXPECT_EQ(decision.order_qty, 0);
  EXPECT_EQ(decision.price, 0);
  EXPECT_EQ(decision.order_type, OrderType::kIOC);
}

TEST(SniperExecutorTest, BuySweepsBestAskWithIoc) {
  const ParentOrder parent = MakeParent(Side::kBuy, 1000, 100);
  const SniperDecision d = SniperExecutor::ComputeOrder(
      parent, MakeBuySnapshot(10000, 500), MakeConfig());
  EXPECT_EQ(d.order_qty, 500);
  EXPECT_EQ(d.price, 10000);
  EXPECT_EQ(d.order_type, OrderType::kIOC);

  // Depth deeper than remaining caps at remaining rounded to lots.
  const ParentOrder small = MakeParent(Side::kBuy, 300, 100);
  const SniperDecision capped = SniperExecutor::ComputeOrder(
      small, MakeBuySnapshot(10000, 5000), MakeConfig());
  EXPECT_EQ(capped.order_qty, 300);
  EXPECT_EQ(capped.price, 10000);

  // Buy never emits odd lots.
  const SniperDecision odd = SniperExecutor::ComputeOrder(
      parent, MakeBuySnapshot(10000, 350), MakeConfig());
  EXPECT_EQ(odd.order_qty, 300);
  EXPECT_EQ(odd.price, 10000);

  const SniperDecision tiny = SniperExecutor::ComputeOrder(
      parent, MakeBuySnapshot(10000, 50), MakeConfig());
  ExpectSilent(tiny);

  // Larger lot size floors to that lot.
  const ParentOrder lot500 = MakeParent(Side::kBuy, 10'000, 500);
  const SniperDecision floored = SniperExecutor::ComputeOrder(
      lot500, MakeBuySnapshot(10000, 1200), MakeConfig());
  EXPECT_EQ(floored.order_qty, 1000);
}

TEST(SniperExecutorTest, SellHitsBestBidWithIoc) {
  const ParentOrder parent = MakeParent(Side::kSell, 1000, 100);
  const SniperDecision d = SniperExecutor::ComputeOrder(
      parent, MakeSellSnapshot(10000, 400), MakeConfig());
  EXPECT_EQ(d.order_qty, 400);
  EXPECT_EQ(d.price, 10000);
  EXPECT_EQ(d.order_type, OrderType::kIOC);

  // Sell remaining larger than lot floors down to whole lots.
  const ParentOrder lots = MakeParent(Side::kSell, 250, 100);
  ASSERT_EQ(lots.remaining_qty, 250);
  const SniperDecision floored = SniperExecutor::ComputeOrder(
      lots, MakeSellSnapshot(10000, 1000), MakeConfig());
  EXPECT_EQ(floored.order_qty, 200);

  // Deep bid covers remaining.
  const ParentOrder exact = MakeParent(Side::kSell, 300, 100);
  const SniperDecision done = SniperExecutor::ComputeOrder(
      exact, MakeSellSnapshot(10000, 5000), MakeConfig());
  EXPECT_EQ(done.order_qty, 300);
}

TEST(SniperExecutorTest, SellOddLotFinalTail) {
  const ParentOrder sell_tail = MakeParent(Side::kSell, 50, 100);
  ASSERT_EQ(sell_tail.remaining_qty, 50);

  // Deep bid liquidates the full odd-lot tail in one shot.
  const SniperDecision tail = SniperExecutor::ComputeOrder(
      sell_tail, MakeSellSnapshot(10000, 400), MakeConfig());
  EXPECT_EQ(tail.order_qty, 50);
  EXPECT_EQ(tail.price, 10000);

  // max_order_qty below the tail leaves raw < remaining -> suppressed.
  const SniperDecision capped = SniperExecutor::ComputeOrder(
      sell_tail, MakeSellSnapshot(10000, 400), MakeConfig(0, 49));
  ExpectSilent(capped);
  // max_order_qty equal to the tail permits it.
  const SniperDecision exactly_capped = SniperExecutor::ComputeOrder(
      sell_tail, MakeSellSnapshot(10000, 400), MakeConfig(0, 50));
  EXPECT_EQ(exactly_capped.order_qty, 50);

  // Bid depth thinner than the tail cannot liquidate it -> 0.
  const SniperDecision shallow = SniperExecutor::ComputeOrder(
      sell_tail, MakeSellSnapshot(10000, 30), MakeConfig());
  ExpectSilent(shallow);

  // Sell odd-lot tail is exempt from min_order_qty suppression.
  const SniperDecision min_exempt = SniperExecutor::ComputeOrder(
      sell_tail, MakeSellSnapshot(10000, 400), MakeConfig(0, 0, 1000));
  EXPECT_EQ(min_exempt.order_qty, 50);

  // Buy with remaining below one lot never emits an odd lot.
  const ParentOrder buy_tail = MakeParent(Side::kBuy, 50, 100);
  ASSERT_EQ(buy_tail.remaining_qty, 50);
  ExpectSilent(SniperExecutor::ComputeOrder(
      buy_tail, MakeBuySnapshot(10000, 400), MakeConfig()));
}

TEST(SniperExecutorTest, LimitPriceGuardsBothSides) {
  const ParentOrder buy = MakeParent(Side::kBuy, 1000, 100);
  const MarketSnapshot ask = MakeBuySnapshot(10000, 500);

  // Best ask above limit -> stay silent.
  ParentOrder buy_limited = buy;
  buy_limited.limit_price = 9900;
  ExpectSilent(SniperExecutor::ComputeOrder(buy_limited, ask, MakeConfig()));

  // Best ask equal to limit -> trigger at best ask.
  buy_limited.limit_price = 10000;
  const SniperDecision buy_at_limit =
      SniperExecutor::ComputeOrder(buy_limited, ask, MakeConfig());
  EXPECT_EQ(buy_at_limit.order_qty, 500);
  EXPECT_EQ(buy_at_limit.price, 10000);

  // Limit above best ask still fires at the touch, not above it.
  buy_limited.limit_price = 10100;
  const SniperDecision buy_above =
      SniperExecutor::ComputeOrder(buy_limited, ask, MakeConfig());
  EXPECT_EQ(buy_above.order_qty, 500);
  EXPECT_EQ(buy_above.price, 10000);

  // Exchange limit_up below best ask -> silent.
  MarketSnapshot ask_capped = ask;
  ask_capped.limit_up_price = 9900;
  ExpectSilent(SniperExecutor::ComputeOrder(buy, ask_capped, MakeConfig()));

  // Exchange limit_up equal to best ask -> trigger.
  ask_capped.limit_up_price = 10000;
  const SniperDecision buy_up =
      SniperExecutor::ComputeOrder(buy, ask_capped, MakeConfig());
  EXPECT_EQ(buy_up.order_qty, 500);
  EXPECT_EQ(buy_up.price, 10000);

  // Negative limit_price is rejected by ClampPriceToBounds; stay noexcept.
  ParentOrder buy_negative = buy;
  buy_negative.limit_price = -100;
  ExpectSilent(SniperExecutor::ComputeOrder(buy_negative, ask, MakeConfig()));

  // Degenerate inverted band (limit < limit_down) -> silent, no throw.
  MarketSnapshot inverted = ask;
  inverted.limit_up_price = 10000;
  inverted.limit_down_price = 10200;
  ExpectSilent(SniperExecutor::ComputeOrder(buy, inverted, MakeConfig()));

  const ParentOrder sell = MakeParent(Side::kSell, 1000, 100);
  const MarketSnapshot bid = MakeSellSnapshot(10000, 400);

  // Best bid below limit -> stay silent.
  ParentOrder sell_limited = sell;
  sell_limited.limit_price = 10100;
  ExpectSilent(SniperExecutor::ComputeOrder(sell_limited, bid, MakeConfig()));

  // Best bid equal to limit -> trigger at best bid.
  sell_limited.limit_price = 10000;
  const SniperDecision sell_at_limit =
      SniperExecutor::ComputeOrder(sell_limited, bid, MakeConfig());
  EXPECT_EQ(sell_at_limit.order_qty, 400);
  EXPECT_EQ(sell_at_limit.price, 10000);

  // Limit below best bid fires at the touch.
  sell_limited.limit_price = 9900;
  const SniperDecision sell_below =
      SniperExecutor::ComputeOrder(sell_limited, bid, MakeConfig());
  EXPECT_EQ(sell_below.order_qty, 400);
  EXPECT_EQ(sell_below.price, 10000);

  // Exchange limit_down above best bid -> silent.
  MarketSnapshot bid_floored = bid;
  bid_floored.limit_down_price = 10100;
  ExpectSilent(SniperExecutor::ComputeOrder(sell, bid_floored, MakeConfig()));

  // Exchange limit_down equal to best bid -> trigger.
  bid_floored.limit_down_price = 10000;
  const SniperDecision sell_down =
      SniperExecutor::ComputeOrder(sell, bid_floored, MakeConfig());
  EXPECT_EQ(sell_down.order_qty, 400);
  EXPECT_EQ(sell_down.price, 10000);
}

TEST(SniperExecutorTest, TickAlignmentAndOverflowSafety) {
  const ParentOrder buy = MakeParent(Side::kBuy, 1000, 100);
  const ParentOrder sell = MakeParent(Side::kSell, 1000, 100);

  // Unaligned ask: flooring to tick would miss the touch -> silent.
  ExpectSilent(SniperExecutor::ComputeOrder(
      buy, MakeBuySnapshot(10050, 500), MakeConfig()));

  // Unaligned bid: ceiling to tick would miss the touch -> silent.
  ExpectSilent(SniperExecutor::ComputeOrder(
      sell, MakeSellSnapshot(10050, 400), MakeConfig()));

  // Coarser tick: aligned quote fires, unaligned quote stays silent.
  ParentOrder coarse = buy;
  coarse.tick_size = 500;
  const SniperDecision aligned = SniperExecutor::ComputeOrder(
      coarse, MakeBuySnapshot(10000, 500), MakeConfig());
  EXPECT_EQ(aligned.order_qty, 500);
  EXPECT_EQ(aligned.price, 10000);
  ExpectSilent(SniperExecutor::ComputeOrder(
      coarse, MakeBuySnapshot(10200, 500), MakeConfig()));

  // Sell ceiling overflow at INT64_MAX with even tick -> caught, silent.
  const Price max_price = std::numeric_limits<Price>::max();
  ParentOrder overflow_sell = sell;
  overflow_sell.tick_size = 2;
  ExpectSilent(SniperExecutor::ComputeOrder(
      overflow_sell, MakeSellSnapshot(max_price, 400), MakeConfig()));

  // Huge quantities saturate without overflow.
  const Qty max_qty = std::numeric_limits<Qty>::max();
  const ParentOrder huge = MakeParent(Side::kBuy, max_qty, 100);
  const SniperDecision huge_decision = SniperExecutor::ComputeOrder(
      huge, MakeBuySnapshot(10000, max_qty), MakeConfig());
  EXPECT_EQ(huge_decision.order_qty, max_qty - (max_qty % 100));
}

TEST(SniperExecutorTest, MinTriggerQtyThreshold) {
  const ParentOrder buy = MakeParent(Side::kBuy, 10'000, 100);
  const ParentOrder sell = MakeParent(Side::kSell, 10'000, 100);
  const SniperConfig config = MakeConfig(500);

  ExpectSilent(SniperExecutor::ComputeOrder(
      buy, MakeBuySnapshot(10000, 499), config));
  const SniperDecision at = SniperExecutor::ComputeOrder(
      buy, MakeBuySnapshot(10000, 500), config);
  EXPECT_EQ(at.order_qty, 500);

  ExpectSilent(SniperExecutor::ComputeOrder(
      sell, MakeSellSnapshot(10000, 499), config));
  const SniperDecision sell_at = SniperExecutor::ComputeOrder(
      sell, MakeSellSnapshot(10000, 500), config);
  EXPECT_EQ(sell_at.order_qty, 500);

  // Trigger threshold checks displayed depth, not the max_order_qty cap.
  ExpectSilent(SniperExecutor::ComputeOrder(
      buy, MakeBuySnapshot(10000, 400), MakeConfig(500, 100)));
  const SniperDecision capped = SniperExecutor::ComputeOrder(
      buy, MakeBuySnapshot(10000, 600), MakeConfig(500, 100));
  EXPECT_EQ(capped.order_qty, 100);
}

TEST(SniperExecutorTest, MaxAndMinOrderQtyBehavior) {
  const ParentOrder parent = MakeParent(Side::kBuy, 10'000, 100);
  const MarketSnapshot ask = MakeBuySnapshot(10000, 2000);

  // max caps before lot alignment: 250 -> 200.
  const SniperDecision capped = SniperExecutor::ComputeOrder(
      parent, ask, MakeConfig(0, 250));
  EXPECT_EQ(capped.order_qty, 200);

  // max below one lot -> silent.
  ExpectSilent(SniperExecutor::ComputeOrder(
      parent, ask, MakeConfig(0, 50)));

  // max above available has no effect.
  const SniperDecision uncapped = SniperExecutor::ComputeOrder(
      parent, MakeBuySnapshot(10000, 300), MakeConfig(0, 5000));
  EXPECT_EQ(uncapped.order_qty, 300);

  // min suppresses dust after lot alignment.
  ExpectSilent(SniperExecutor::ComputeOrder(
      parent, MakeBuySnapshot(10000, 200), MakeConfig(0, 0, 300)));
  const SniperDecision allowed = SniperExecutor::ComputeOrder(
      parent, MakeBuySnapshot(10000, 250), MakeConfig(0, 0, 200));
  EXPECT_EQ(allowed.order_qty, 200);

  // min applied after flooring: raw 350 -> 300; min 400 -> silent.
  ExpectSilent(SniperExecutor::ComputeOrder(
      parent, MakeBuySnapshot(10000, 350), MakeConfig(0, 0, 400)));
  // min 300 permits the 300-share slice.
  const SniperDecision min_equal = SniperExecutor::ComputeOrder(
      parent, MakeBuySnapshot(10000, 350), MakeConfig(0, 0, 300));
  EXPECT_EQ(min_equal.order_qty, 300);

  // Sell dust suppression still applies for remaining >= lot.
  const ParentOrder sell = MakeParent(Side::kSell, 10'000, 100);
  ExpectSilent(SniperExecutor::ComputeOrder(
      sell, MakeSellSnapshot(10000, 250), MakeConfig(0, 0, 300)));
  const SniperDecision sell_ok = SniperExecutor::ComputeOrder(
      sell, MakeSellSnapshot(10000, 400), MakeConfig(0, 0, 400));
  EXPECT_EQ(sell_ok.order_qty, 400);
}

TEST(SniperExecutorTest, OppositeSideExchangeBoundsGuard) {
  const ParentOrder buy = MakeParent(Side::kBuy, 1000, 100);
  const ParentOrder sell = MakeParent(Side::kSell, 1000, 100);
  const SniperConfig config = MakeConfig();

  // Buy: best ask below limit_down -> silent, limit_price 0 or positive.
  MarketSnapshot ask = MakeBuySnapshot(10000, 500);
  ask.limit_down_price = 10200;
  ExpectSilent(SniperExecutor::ComputeOrder(buy, ask, config));
  ParentOrder buy_limited = buy;
  buy_limited.limit_price = 10100;
  ExpectSilent(SniperExecutor::ComputeOrder(buy_limited, ask, config));

  // Sell: best bid above limit_up -> silent, limit_price 0 or positive.
  MarketSnapshot bid = MakeSellSnapshot(10000, 400);
  bid.limit_up_price = 9800;
  ExpectSilent(SniperExecutor::ComputeOrder(sell, bid, config));
  ParentOrder sell_limited = sell;
  sell_limited.limit_price = 9900;
  ExpectSilent(SniperExecutor::ComputeOrder(sell_limited, bid, config));

  // Explicit limit_price == 0 sentinel still enforces exchange bounds.
  MarketSnapshot buy_at_down = MakeBuySnapshot(10000, 500);
  buy_at_down.limit_down_price = 10000;
  const SniperDecision buy_ok =
      SniperExecutor::ComputeOrder(buy, buy_at_down, config);
  EXPECT_EQ(buy_ok.order_qty, 500);
  EXPECT_EQ(buy_ok.price, 10000);

  MarketSnapshot sell_at_up = MakeSellSnapshot(10000, 400);
  sell_at_up.limit_up_price = 10000;
  const SniperDecision sell_ok =
      SniperExecutor::ComputeOrder(sell, sell_at_up, config);
  EXPECT_EQ(sell_ok.order_qty, 400);
  EXPECT_EQ(sell_ok.price, 10000);

  // Negative exchange bounds are treated as unknown / no bound.
  MarketSnapshot buy_negative = MakeBuySnapshot(10000, 500);
  buy_negative.limit_up_price = -100;
  buy_negative.limit_down_price = -100;
  const SniperDecision buy_neg =
      SniperExecutor::ComputeOrder(buy, buy_negative, config);
  EXPECT_EQ(buy_neg.order_qty, 500);
  EXPECT_EQ(buy_neg.price, 10000);

  MarketSnapshot sell_negative = MakeSellSnapshot(10000, 400);
  sell_negative.limit_up_price = -100;
  sell_negative.limit_down_price = -100;
  const SniperDecision sell_neg =
      SniperExecutor::ComputeOrder(sell, sell_negative, config);
  EXPECT_EQ(sell_neg.order_qty, 400);
  EXPECT_EQ(sell_neg.price, 10000);
}

TEST(SniperExecutorTest, UnalignedBoundsStillFireAtAlignedTouch) {
  const SniperConfig config = MakeConfig();

  const ParentOrder buy = MakeParent(Side::kBuy, 1000, 100);
  MarketSnapshot buy_up = MakeBuySnapshot(10000, 500);
  buy_up.limit_up_price = 10050;
  const SniperDecision buy_up_d =
      SniperExecutor::ComputeOrder(buy, buy_up, config);
  EXPECT_EQ(buy_up_d.order_qty, 500);
  EXPECT_EQ(buy_up_d.price, 10000);

  ParentOrder buy_limit = buy;
  buy_limit.limit_price = 10050;
  const SniperDecision buy_limit_d =
      SniperExecutor::ComputeOrder(buy_limit, MakeBuySnapshot(10000, 500),
                                   config);
  EXPECT_EQ(buy_limit_d.order_qty, 500);
  EXPECT_EQ(buy_limit_d.price, 10000);

  MarketSnapshot buy_down = MakeBuySnapshot(10000, 500);
  buy_down.limit_down_price = 9950;
  const SniperDecision buy_down_d =
      SniperExecutor::ComputeOrder(buy, buy_down, config);
  EXPECT_EQ(buy_down_d.order_qty, 500);
  EXPECT_EQ(buy_down_d.price, 10000);

  const ParentOrder sell = MakeParent(Side::kSell, 1000, 100);
  MarketSnapshot sell_down = MakeSellSnapshot(10000, 400);
  sell_down.limit_down_price = 9950;
  const SniperDecision sell_down_d =
      SniperExecutor::ComputeOrder(sell, sell_down, config);
  EXPECT_EQ(sell_down_d.order_qty, 400);
  EXPECT_EQ(sell_down_d.price, 10000);

  ParentOrder sell_limit = sell;
  sell_limit.limit_price = 9950;
  const SniperDecision sell_limit_d =
      SniperExecutor::ComputeOrder(sell_limit, MakeSellSnapshot(10000, 400),
                                   config);
  EXPECT_EQ(sell_limit_d.order_qty, 400);
  EXPECT_EQ(sell_limit_d.price, 10000);

  MarketSnapshot sell_up = MakeSellSnapshot(10000, 400);
  sell_up.limit_up_price = 10050;
  const SniperDecision sell_up_d =
      SniperExecutor::ComputeOrder(sell, sell_up, config);
  EXPECT_EQ(sell_up_d.order_qty, 400);
  EXPECT_EQ(sell_up_d.price, 10000);
}

TEST(SniperExecutorTest, ActiveLeavesUseRemainingQtyForSizing) {
  const SniperConfig config = MakeConfig();

  const ParentOrder buy =
      MakeParent(Side::kBuy, 1000, 100, 200, 100, 200, 100);
  ASSERT_EQ(buy.remaining_qty, 400);
  const SniperDecision db = SniperExecutor::ComputeOrder(
      buy, MakeBuySnapshot(10000, 5000), config);
  EXPECT_EQ(db.order_qty, 400);
  EXPECT_EQ(db.price, 10000);

  const ParentOrder sell =
      MakeParent(Side::kSell, 1000, 100, 100, 100, 100, 100);
  ASSERT_EQ(sell.remaining_qty, 600);
  const SniperDecision ds = SniperExecutor::ComputeOrder(
      sell, MakeSellSnapshot(10000, 5000), config);
  EXPECT_EQ(ds.order_qty, 600);
  EXPECT_EQ(ds.price, 10000);

  // Remaining not lot aligned floors to lots.
  const ParentOrder buy_odd =
      MakeParent(Side::kBuy, 1000, 100, 250, 100, 100, 100);
  ASSERT_EQ(buy_odd.remaining_qty, 450);
  const SniperDecision bo = SniperExecutor::ComputeOrder(
      buy_odd, MakeBuySnapshot(10000, 5000), config);
  EXPECT_EQ(bo.order_qty, 400);
}

TEST(SniperExecutorTest, ValidateConfigRejectsInvalidInputs) {
  auto expect_invalid = [](const SniperConfig& config) {
    std::string error = "sentinel";
    EXPECT_FALSE(SniperExecutor::ValidateConfig(config, &error));
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error, "sentinel");
    EXPECT_FALSE(SniperExecutor::ValidateConfig(config));
  };

  expect_invalid(MakeConfig(-1, 0, 0));
  expect_invalid(MakeConfig(0, -1, 0));
  expect_invalid(MakeConfig(0, 0, -1));
  expect_invalid(MakeConfig(0, 10, 20));

  std::string error = "sentinel";
  EXPECT_TRUE(SniperExecutor::ValidateConfig(MakeConfig(), &error));
  EXPECT_TRUE(error.empty());
  EXPECT_TRUE(SniperExecutor::ValidateConfig(MakeConfig()));
  EXPECT_TRUE(SniperExecutor::ValidateConfig(MakeConfig(100)));
  EXPECT_TRUE(SniperExecutor::ValidateConfig(MakeConfig(0, 100, 100)));
  // min > max is allowed when max == 0 (unlimited).
  EXPECT_TRUE(SniperExecutor::ValidateConfig(MakeConfig(0, 0, 500)));
}

TEST(SniperExecutorTest, RejectsInvalidInputsInCalculations) {
  const ParentOrder parent = MakeParent(Side::kBuy, 1000, 100);
  const MarketSnapshot snapshot = MakeBuySnapshot(10000, 500);

  // Illegal configs.
  ExpectSilent(SniperExecutor::ComputeOrder(parent, snapshot,
                                            MakeConfig(-1, 0, 0)));
  ExpectSilent(SniperExecutor::ComputeOrder(parent, snapshot,
                                            MakeConfig(0, -1, 0)));
  ExpectSilent(SniperExecutor::ComputeOrder(parent, snapshot,
                                            MakeConfig(0, 0, -1)));
  ExpectSilent(SniperExecutor::ComputeOrder(parent, snapshot,
                                            MakeConfig(0, 10, 20)));

  // Invalid snapshot.
  MarketSnapshot invalid_snapshot = snapshot;
  invalid_snapshot.valid = false;
  ExpectSilent(SniperExecutor::ComputeOrder(parent, invalid_snapshot,
                                            MakeConfig()));

  // Non-active parent states.
  for (const ParentState state :
       {ParentState::kPending, ParentState::kPaused, ParentState::kCancelling,
        ParentState::kCompleted, ParentState::kCompletedWithResidue,
        ParentState::kCancelled, ParentState::kRejected}) {
    const ParentOrder inactive =
        MakeParent(Side::kBuy, 1000, 100, 0, 0, 0, 0, state);
    ExpectSilent(SniperExecutor::ComputeOrder(inactive, snapshot,
                                              MakeConfig()));
  }

  // Violated parent invariant.
  ParentOrder broken = MakeParent(Side::kBuy, 1000, 100);
  broken.remaining_qty = 900;
  ExpectSilent(SniperExecutor::ComputeOrder(broken, snapshot,
                                            MakeConfig()));

  // remaining_qty <= 0, lot_size <= 0, tick_size <= 0.
  const ParentOrder no_remaining = MakeParent(Side::kBuy, 1000, 100, 1000);
  ASSERT_EQ(no_remaining.remaining_qty, 0);
  ExpectSilent(SniperExecutor::ComputeOrder(no_remaining, snapshot,
                                            MakeConfig()));
  const ParentOrder zero_lot = MakeParent(Side::kBuy, 1000, 0);
  ExpectSilent(SniperExecutor::ComputeOrder(zero_lot, snapshot,
                                            MakeConfig()));
  ParentOrder zero_tick = parent;
  zero_tick.tick_size = 0;
  ExpectSilent(SniperExecutor::ComputeOrder(zero_tick, snapshot,
                                            MakeConfig()));
  ParentOrder negative_tick = parent;
  negative_tick.tick_size = -100;
  ExpectSilent(SniperExecutor::ComputeOrder(negative_tick, snapshot,
                                            MakeConfig()));

  // Non-positive touch quotes.
  ExpectSilent(SniperExecutor::ComputeOrder(
      parent, MakeBuySnapshot(0, 500), MakeConfig()));
  ExpectSilent(SniperExecutor::ComputeOrder(
      parent, MakeBuySnapshot(-100, 500), MakeConfig()));
  ExpectSilent(SniperExecutor::ComputeOrder(
      parent, MakeBuySnapshot(10000, 0), MakeConfig()));
  ExpectSilent(SniperExecutor::ComputeOrder(
      parent, MakeBuySnapshot(10000, -100), MakeConfig()));
  const ParentOrder sell = MakeParent(Side::kSell, 1000, 100);
  ExpectSilent(SniperExecutor::ComputeOrder(
      sell, MakeSellSnapshot(0, 400), MakeConfig()));
  ExpectSilent(SniperExecutor::ComputeOrder(
      sell, MakeSellSnapshot(-100, 400), MakeConfig()));
  ExpectSilent(SniperExecutor::ComputeOrder(
      sell, MakeSellSnapshot(10000, 0), MakeConfig()));
  ExpectSilent(SniperExecutor::ComputeOrder(
      sell, MakeSellSnapshot(10000, -50), MakeConfig()));

  // Touch below one tick cannot be aligned without shifting off the touch.
  ExpectSilent(SniperExecutor::ComputeOrder(
      parent, MakeBuySnapshot(50, 500), MakeConfig()));
  ExpectSilent(SniperExecutor::ComputeOrder(
      sell, MakeSellSnapshot(50, 400), MakeConfig()));
  // A valid ask quote does not trigger a sell (and vice versa).
  ExpectSilent(SniperExecutor::ComputeOrder(
      sell, MakeBuySnapshot(10000, 500, 0, 0), MakeConfig()));
  ExpectSilent(SniperExecutor::ComputeOrder(
      parent, MakeSellSnapshot(10000, 400, 0, 0), MakeConfig()));
}

}  // namespace
