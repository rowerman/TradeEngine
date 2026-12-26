#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>

#include "algo/executors/pov_executor.h"

namespace {

using algo::MarketSnapshot;
using algo::ParentOrder;
using algo::ParentState;
using algo::PovConfig;
using algo::PovDecision;
using algo::PovExecutor;
using algo::Qty;
using algo::Side;

// Builds a parent whose five buckets satisfy the conservation invariant:
// remaining_qty = total_qty - filled - pending_new/live/pending_cancel.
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

MarketSnapshot MakeSnapshot(Qty cum_other_volume,
                            Qty cum_market_volume = 0) {
  MarketSnapshot snapshot;
  snapshot.valid = true;
  snapshot.cum_other_volume = cum_other_volume;
  snapshot.cum_market_volume = cum_market_volume;
  return snapshot;
}

PovConfig MakeConfig(double rate, Qty max_qty = 0, Qty min_qty = 0) {
  PovConfig config;
  config.participation_rate = rate;
  config.max_order_qty = max_qty;
  config.min_order_qty = min_qty;
  return config;
}

TEST(PovExecutorTest, ExactFormulaMatchesTargetParticipation) {
  // r = 0.2, cum_other_vol = 4000 -> floor(0.2 / 0.8 * 4000) = 1000.
  EXPECT_EQ(PovExecutor::ComputeTargetCumQty(0.2, 4000), 1000);

  // Sanity of the share: own / (other + own) == r.
  const double own = 1000.0;
  const double other = 4000.0;
  EXPECT_DOUBLE_EQ(own / (other + own), 0.2);

  // Non-integer shares floor down.
  EXPECT_EQ(PovExecutor::ComputeTargetCumQty(0.25, 100), 33);
  EXPECT_EQ(PovExecutor::ComputeTargetCumQty(0.1, 105), 11);

  // Zero / negative other volume yields zero.
  EXPECT_EQ(PovExecutor::ComputeTargetCumQty(0.2, 0), 0);
  EXPECT_EQ(PovExecutor::ComputeTargetCumQty(0.2, -100), 0);

  const ParentOrder parent = MakeParent(Side::kBuy, 10'000, 100);
  const PovDecision decision = PovExecutor::ComputeOrderQty(
      parent, MakeSnapshot(4000), MakeConfig(0.2));
  EXPECT_EQ(decision.target_cum_qty, 1000);
  EXPECT_EQ(decision.order_qty, 1000);
}

TEST(PovExecutorTest, SelfTradeFeedbackElimination) {
  const ParentOrder parent = MakeParent(Side::kBuy, 100'000, 100);
  const PovConfig config = MakeConfig(0.2);

  const PovDecision baseline = PovExecutor::ComputeOrderQty(
      parent, MakeSnapshot(4000, 4000), config);
  ASSERT_EQ(baseline.target_cum_qty, 1000);
  ASSERT_EQ(baseline.order_qty, 1000);

  // Massive self-trades inflate cum_market_volume but cum_other_volume stays
  // fixed: the decision must not change (zero positive feedback).
  for (const Qty market_vol :
       {Qty{10'000}, Qty{1'000'000}, Qty{1'000'000'000'000}}) {
    const PovDecision d = PovExecutor::ComputeOrderQty(
        parent, MakeSnapshot(4000, market_vol), config);
    EXPECT_EQ(d.target_cum_qty, 1000);
    EXPECT_EQ(d.order_qty, 1000);
  }

  // Once our target is filled, huge self-trade volume must not trigger more.
  const ParentOrder filled = MakeParent(Side::kBuy, 100'000, 100, 1000);
  const PovDecision after = PovExecutor::ComputeOrderQty(
      filled, MakeSnapshot(4000, 1'000'000'000'000), config);
  EXPECT_EQ(after.target_cum_qty, 1000);
  EXPECT_EQ(after.order_qty, 0);
}

TEST(PovExecutorTest, BurstVolumeDeductsActiveLeaves) {
  const PovConfig config = MakeConfig(0.2);
  const MarketSnapshot burst = MakeSnapshot(4000);

  // First call sees a burst and emits the whole target.
  const ParentOrder fresh = MakeParent(Side::kBuy, 10'000, 100);
  const PovDecision first =
      PovExecutor::ComputeOrderQty(fresh, burst, config);
  ASSERT_EQ(first.target_cum_qty, 1000);
  ASSERT_EQ(first.order_qty, 1000);

  // In-flight leaves in any active bucket suppress duplicate firing.
  const ParentOrder pending_new =
      MakeParent(Side::kBuy, 10'000, 100, 0, 1000, 0, 0);
  const ParentOrder live =
      MakeParent(Side::kBuy, 10'000, 100, 0, 0, 1000, 0);
  const ParentOrder pending_cancel =
      MakeParent(Side::kBuy, 10'000, 100, 0, 0, 0, 1000);
  for (const ParentOrder& p : {pending_new, live, pending_cancel}) {
    const PovDecision d = PovExecutor::ComputeOrderQty(p, burst, config);
    EXPECT_EQ(d.target_cum_qty, 1000);
    EXPECT_EQ(d.order_qty, 0);
  }

  // Partial fills + leaves are subtracted in sequence to find the deficit.
  const ParentOrder partial =
      MakeParent(Side::kBuy, 10'000, 100, 400, 0, 300, 0);
  const PovDecision d =
      PovExecutor::ComputeOrderQty(partial, burst, config);
  EXPECT_EQ(d.target_cum_qty, 1000);
  EXPECT_EQ(d.order_qty, 300);

  // Mixed buckets: 100 filled + 200 + 200 + 200 leaves -> deficit 300.
  const ParentOrder mixed =
      MakeParent(Side::kBuy, 10'000, 100, 100, 200, 200, 200);
  const PovDecision dm =
      PovExecutor::ComputeOrderQty(mixed, burst, config);
  EXPECT_EQ(dm.order_qty, 300);

  // Leaves covering the deficit exactly yield zero.
  const ParentOrder covered =
      MakeParent(Side::kBuy, 10'000, 100, 100, 300, 300, 300);
  EXPECT_EQ(PovExecutor::ComputeOrderQty(covered, burst, config).order_qty,
            0);

  // As the market grows, new target minus filled and leaves emits only the
  // incremental amount.
  const ParentOrder grown =
      MakeParent(Side::kBuy, 100'000, 100, 1000, 0, 500, 0);
  const PovDecision dg =
      PovExecutor::ComputeOrderQty(grown, MakeSnapshot(8000), config);
  EXPECT_EQ(dg.target_cum_qty, 2000);
  EXPECT_EQ(dg.order_qty, 500);
}

TEST(PovExecutorTest, ValidateConfigRejectsInvalidInputs) {
  auto expect_invalid = [](const PovConfig& config) {
    std::string error = "sentinel";
    EXPECT_FALSE(PovExecutor::ValidateConfig(config, &error));
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error, "sentinel");
    EXPECT_FALSE(PovExecutor::ValidateConfig(config));
  };

  expect_invalid(MakeConfig(0.0));
  expect_invalid(MakeConfig(1.0));
  expect_invalid(MakeConfig(1.5));
  expect_invalid(MakeConfig(-0.1));
  expect_invalid(MakeConfig(std::numeric_limits<double>::quiet_NaN()));
  expect_invalid(MakeConfig(std::numeric_limits<double>::infinity()));
  expect_invalid(MakeConfig(-std::numeric_limits<double>::infinity()));
  expect_invalid(MakeConfig(0.2, -1, 0));
  expect_invalid(MakeConfig(0.2, 0, -1));
  expect_invalid(MakeConfig(0.2, 10, 20));

  std::string error = "sentinel";
  EXPECT_TRUE(PovExecutor::ValidateConfig(MakeConfig(0.2), &error));
  EXPECT_TRUE(error.empty());
  EXPECT_TRUE(PovExecutor::ValidateConfig(MakeConfig(0.2)));
  EXPECT_TRUE(PovExecutor::ValidateConfig(MakeConfig(0.5, 100, 100)));
}

TEST(PovExecutorTest, RejectsInvalidInputsInCalculations) {
  const ParentOrder parent = MakeParent(Side::kBuy, 10'000, 100);
  const MarketSnapshot snapshot = MakeSnapshot(4000);

  // ComputeTargetCumQty guards (rate == 1.0 included).
  for (const double bad_rate :
       {0.0, 1.0, 1.5, -0.1, std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity()}) {
    EXPECT_EQ(PovExecutor::ComputeTargetCumQty(bad_rate, 4000), 0);
  }

  auto expect_zero = [&](const ParentOrder& p, const MarketSnapshot& s,
                         const PovConfig& c) {
    const PovDecision d = PovExecutor::ComputeOrderQty(p, s, c);
    EXPECT_EQ(d.target_cum_qty, 0);
    EXPECT_EQ(d.order_qty, 0);
  };

  // Illegal configs.
  expect_zero(parent, snapshot, MakeConfig(0.0));
  expect_zero(parent, snapshot, MakeConfig(1.0));
  expect_zero(parent, snapshot, MakeConfig(-0.2));
  expect_zero(parent, snapshot, MakeConfig(std::numeric_limits<double>::quiet_NaN()));
  expect_zero(parent, snapshot, MakeConfig(std::numeric_limits<double>::infinity()));
  expect_zero(parent, snapshot, MakeConfig(0.2, -1));
  expect_zero(parent, snapshot, MakeConfig(0.2, 0, -1));
  expect_zero(parent, snapshot, MakeConfig(0.2, 10, 20));

  // Invalid snapshot / negative other volume.
  MarketSnapshot invalid_snapshot = snapshot;
  invalid_snapshot.valid = false;
  expect_zero(parent, invalid_snapshot, MakeConfig(0.2));
  expect_zero(parent, MakeSnapshot(-1), MakeConfig(0.2));

  // Non-active parent states.
  for (const ParentState state :
       {ParentState::kPending, ParentState::kPaused, ParentState::kCancelling,
        ParentState::kCompleted, ParentState::kCompletedWithResidue,
        ParentState::kCancelled, ParentState::kRejected}) {
    const ParentOrder inactive =
        MakeParent(Side::kBuy, 10'000, 100, 0, 0, 0, 0, state);
    expect_zero(inactive, snapshot, MakeConfig(0.2));
  }

  // Violated parent invariant (buckets do not sum to total_qty).
  ParentOrder broken = MakeParent(Side::kBuy, 10'000, 100);
  broken.remaining_qty = 9000;
  expect_zero(broken, snapshot, MakeConfig(0.2));

  // remaining_qty <= 0 and lot_size <= 0.
  const ParentOrder no_remaining = MakeParent(Side::kBuy, 1000, 100, 1000);
  ASSERT_EQ(no_remaining.remaining_qty, 0);
  expect_zero(no_remaining, snapshot, MakeConfig(0.2));
  const ParentOrder zero_lot = MakeParent(Side::kBuy, 1000, 0);
  expect_zero(zero_lot, snapshot, MakeConfig(0.2));
}

TEST(PovExecutorTest, BuyLotAlignmentNeverEmitsOddLot) {
  const PovConfig config = MakeConfig(0.5);

  // target = 250 -> floor to 200.
  const ParentOrder buy = MakeParent(Side::kBuy, 10'000, 100);
  const PovDecision d = PovExecutor::ComputeOrderQty(buy,
                                                     MakeSnapshot(250), config);
  EXPECT_EQ(d.target_cum_qty, 250);
  EXPECT_EQ(d.order_qty, 200);

  // Less than one lot -> 0.
  const PovDecision tiny = PovExecutor::ComputeOrderQty(
      buy, MakeSnapshot(50), config);
  EXPECT_EQ(tiny.target_cum_qty, 50);
  EXPECT_EQ(tiny.order_qty, 0);

  // Capped below one lot -> 0.
  const PovDecision capped = PovExecutor::ComputeOrderQty(
      buy, MakeSnapshot(4000), MakeConfig(0.2, 50));
  EXPECT_EQ(capped.order_qty, 0);

  // Different lot size (200): target 900 -> floor to 800.
  const ParentOrder buy200 = MakeParent(Side::kBuy, 10'000, 200);
  EXPECT_EQ(PovExecutor::ComputeOrderQty(buy200, MakeSnapshot(900),
                                         MakeConfig(0.5))
                .order_qty,
            800);

  // Buy remaining tail below one lot is never emitted, even with a large
  // deficit: total 300, filled 250 -> remaining 50 < lot 100 -> 0.
  const ParentOrder buy_tail = MakeParent(Side::kBuy, 300, 100, 250);
  ASSERT_EQ(buy_tail.remaining_qty, 50);
  const PovDecision tail = PovExecutor::ComputeOrderQty(
      buy_tail, MakeSnapshot(4000), MakeConfig(0.2));
  EXPECT_EQ(tail.target_cum_qty, 1000);
  EXPECT_EQ(tail.order_qty, 0);
}

TEST(PovExecutorTest, SellOddLotFinalTail) {
  // Remaining 50 < lot 100 (200 already filled out of 250).
  const ParentOrder sell_tail = MakeParent(Side::kSell, 250, 100, 200);
  ASSERT_EQ(sell_tail.remaining_qty, 50);

  // target 800, deficit 600 covers the 50-share tail in one shot.
  const PovDecision d = PovExecutor::ComputeOrderQty(
      sell_tail, MakeSnapshot(800), MakeConfig(0.5));
  EXPECT_EQ(d.target_cum_qty, 800);
  EXPECT_EQ(d.order_qty, 50);

  // Deficit smaller than tail cannot liquidate it -> 0.
  // target = 220, filled 200, deficit 20 < 50.
  const PovDecision partial = PovExecutor::ComputeOrderQty(
      sell_tail, MakeSnapshot(220), MakeConfig(0.5));
  EXPECT_EQ(partial.target_cum_qty, 220);
  EXPECT_EQ(partial.order_qty, 0);

  // max_order_qty below the tail gives raw < remaining -> 0.
  EXPECT_EQ(PovExecutor::ComputeOrderQty(sell_tail, MakeSnapshot(800),
                                         MakeConfig(0.5, 49))
                .order_qty,
            0);
  // max_order_qty equal to the tail permits it.
  EXPECT_EQ(PovExecutor::ComputeOrderQty(sell_tail, MakeSnapshot(800),
                                         MakeConfig(0.5, 50))
                .order_qty,
            50);

  // Sell with remaining >= lot floors to whole lots.
  const ParentOrder sell_normal = MakeParent(Side::kSell, 1000, 100, 450);
  ASSERT_EQ(sell_normal.remaining_qty, 550);
  // target 1300, deficit 850, min(deficit, remaining)=550 -> floor 500.
  EXPECT_EQ(PovExecutor::ComputeOrderQty(sell_normal, MakeSnapshot(1300),
                                         MakeConfig(0.5))
                .order_qty,
            500);
}

TEST(PovExecutorTest, MaxAndMinOrderQtyBehavior) {
  const ParentOrder parent = MakeParent(Side::kBuy, 10'000, 100);

  // max_order_qty caps before lot alignment: 350 -> 300.
  const PovDecision capped = PovExecutor::ComputeOrderQty(
      parent, MakeSnapshot(4000), MakeConfig(0.2, 350));
  EXPECT_EQ(capped.target_cum_qty, 1000);
  EXPECT_EQ(capped.order_qty, 300);

  // max_order_qty larger than deficit has no effect.
  EXPECT_EQ(PovExecutor::ComputeOrderQty(parent, MakeSnapshot(4000),
                                         MakeConfig(0.2, 5000))
                .order_qty,
            1000);

  // target 150 -> raw 150 -> lot floor 100; min 200 suppresses to 0.
  EXPECT_EQ(PovExecutor::ComputeOrderQty(parent, MakeSnapshot(150),
                                         MakeConfig(0.5, 0, 200))
                .order_qty,
            0);
  // min 100 permits the 100-share slice.
  EXPECT_EQ(PovExecutor::ComputeOrderQty(parent, MakeSnapshot(150),
                                         MakeConfig(0.5, 0, 100))
                .order_qty,
            100);
  // min applies after lot alignment: raw 190 -> 100; min 150 -> 0.
  EXPECT_EQ(PovExecutor::ComputeOrderQty(parent, MakeSnapshot(190),
                                         MakeConfig(0.5, 0, 150))
                .order_qty,
            0);

  // Sell odd-lot tail is exempt from min_order_qty suppression.
  const ParentOrder sell_tail = MakeParent(Side::kSell, 250, 100, 200);
  const PovDecision tail = PovExecutor::ComputeOrderQty(
      sell_tail, MakeSnapshot(800), MakeConfig(0.5, 0, 1000));
  EXPECT_EQ(tail.target_cum_qty, 800);
  EXPECT_EQ(tail.order_qty, 50);
}

TEST(PovExecutorTest, OverflowSafetyWithExtremeVolume) {
  const Qty max_qty = std::numeric_limits<Qty>::max();

  // Extreme volume clamps instead of overflowing.
  EXPECT_EQ(PovExecutor::ComputeTargetCumQty(0.9, max_qty), max_qty);
  EXPECT_EQ(PovExecutor::ComputeTargetCumQty(
                std::nextafter(1.0, 0.0), max_qty),
            max_qty);
  EXPECT_EQ(PovExecutor::ComputeTargetCumQty(0.5, max_qty), max_qty);

  // Tiny rate with extreme volume floors to zero without UB.
  EXPECT_EQ(PovExecutor::ComputeTargetCumQty(1e-300, max_qty), 0);

  // Parent at max quantity: target clamps to max, cap keeps order safe.
  const ParentOrder parent = MakeParent(Side::kBuy, max_qty, 100);
  const PovDecision capped = PovExecutor::ComputeOrderQty(
      parent, MakeSnapshot(max_qty), MakeConfig(0.9, 1000));
  EXPECT_EQ(capped.target_cum_qty, max_qty);
  EXPECT_EQ(capped.order_qty, 1000);

  // Uncapped order aligns max down to lot multiple without overflow.
  const PovDecision full =
      PovExecutor::ComputeOrderQty(parent, MakeSnapshot(max_qty),
                                   MakeConfig(0.9));
  EXPECT_EQ(full.target_cum_qty, max_qty);
  EXPECT_EQ(full.order_qty, max_qty - (max_qty % 100));
  EXPECT_GE(full.order_qty, 0);

  // Large filled quantity subtraction is overflow-safe.
  const ParentOrder mostly_filled =
      MakeParent(Side::kBuy, max_qty, 100, max_qty - 100);
  const PovDecision rest = PovExecutor::ComputeOrderQty(
      mostly_filled, MakeSnapshot(max_qty), MakeConfig(0.9));
  EXPECT_EQ(rest.order_qty, 100);

  // Large active leaves subtract from the deficit without overflow:
  // filled max-1000, live 400, remaining 600; target max-500 -> deficit 500
  // -> after live 400, emit 100.
  const ParentOrder with_leaves =
      MakeParent(Side::kBuy, max_qty, 100, max_qty - 1000, 0, 400, 0);
  const PovDecision leaves_decision = PovExecutor::ComputeOrderQty(
      with_leaves, MakeSnapshot(max_qty - 500), MakeConfig(0.5));
  EXPECT_EQ(leaves_decision.target_cum_qty, max_qty - 500);
  EXPECT_EQ(leaves_decision.order_qty, 100);

  // Leaves covering the whole deficit emit zero.
  const ParentOrder covered =
      MakeParent(Side::kBuy, max_qty, 100, max_qty - 1000, 0, 400, 0);
  EXPECT_EQ(PovExecutor::ComputeOrderQty(covered, MakeSnapshot(max_qty - 600),
                                         MakeConfig(0.5))
                .order_qty,
            0);
}

}  // namespace
