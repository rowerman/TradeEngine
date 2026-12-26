#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "algo/executors/vwap_executor.h"

namespace {

using algo::AlgoType;
using algo::IsInContinuousTrading;
using algo::ParentOrder;
using algo::ParentOrderParams;
using algo::ParentState;
using algo::Qty;
using algo::Side;
using algo::TimestampMs;
using algo::VwapConfig;
using algo::VwapCurve;
using algo::VwapExecutor;
using algo::VwapPlan;
using algo::VwapSlice;
using algo::kAfternoonOpenMs;
using algo::kMorningCloseMs;
using algo::kTotalTradingDurationMs;

TimestampMs WallMs(int h, int m, int s = 0) {
  return static_cast<TimestampMs>(h * 3600 + m * 60 + s) * 1000;
}

ParentOrderParams MakeParams(Side side, Qty total_qty, Qty lot_size,
                             TimestampMs start_ts_ms, TimestampMs end_ts_ms) {
  ParentOrderParams params;
  params.parent_id = 1;
  params.symbol_id = 600'000;
  params.account_id = 7;
  params.algo_type = AlgoType::kVwap;
  params.side = side;
  params.total_qty = total_qty;
  params.lot_size = lot_size;
  params.start_ts_ms = start_ts_ms;
  params.end_ts_ms = end_ts_ms;
  return params;
}

VwapConfig MakeConfig(std::size_t num_slices) {
  VwapConfig config;
  config.num_slices = num_slices;
  config.use_trading_calendar = true;
  return config;
}

Qty SumTargets(const VwapPlan& plan) {
  Qty sum = 0;
  for (const VwapSlice& slice : plan.slices) {
    sum += slice.target_qty;
  }
  return sum;
}

ParentOrder MakeActiveParent(Side side, Qty total_qty, Qty lot_size,
                             Qty filled, Qty pending_new, Qty live,
                             Qty pending_cancel) {
  ParentOrder parent;
  parent.side = side;
  parent.total_qty = total_qty;
  parent.lot_size = lot_size;
  parent.state = ParentState::kActive;
  parent.filled_qty = filled;
  parent.pending_new_leaves = pending_new;
  parent.live_leaves = live;
  parent.pending_cancel_leaves = pending_cancel;
  parent.remaining_qty =
      total_qty - filled - pending_new - live - pending_cancel;
  return parent;
}

VwapPlan MakeSingleSlicePlan(Side side, Qty total_qty, Qty lot_size,
                             TimestampMs fire_ts_ms) {
  VwapPlan plan;
  plan.total_qty = total_qty;
  plan.lot_size = lot_size;
  plan.side = side;
  plan.slices.push_back(
      VwapSlice{0, fire_ts_ms, 1.0, total_qty, total_qty});
  return plan;
}

TEST(VwapCurveTest, DefaultUShapeCurveIsNormalizedUShape) {
  const VwapCurve curve = VwapCurve::DefaultUShapeCurve();
  const std::vector<double>& weights = curve.Weights();
  ASSERT_EQ(weights.size(), 16u);

  double sum = 0.0;
  for (double w : weights) {
    EXPECT_TRUE(std::isfinite(w));
    EXPECT_GT(w, 0.0);
    sum += w;
  }
  EXPECT_NEAR(sum, 1.0, 1e-12);

  const double opening = weights.front();
  const double closing = weights.back();
  const double midday_min =
      *std::min_element(weights.begin() + 4, weights.end() - 4);
  const double midday_max =
      *std::max_element(weights.begin() + 4, weights.end() - 4);
  EXPECT_GT(opening, midday_max);
  EXPECT_GT(closing, midday_max);
  EXPECT_GT(opening, midday_min);
  EXPECT_GT(closing, midday_min);
  EXPECT_LT(midday_min, midday_max);
}

TEST(VwapCurveTest, FromWeightsRejectsInvalidInputs) {
  auto expect_rejected = [](std::vector<double> weights) {
    std::string error = "sentinel";
    const auto curve = VwapCurve::FromWeights(std::move(weights), &error);
    EXPECT_FALSE(curve.has_value());
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error, "sentinel");
  };

  expect_rejected({});
  expect_rejected({1.0, -0.5, 1.0});
  expect_rejected(
      {1.0, std::numeric_limits<double>::quiet_NaN(), 1.0});
  expect_rejected(
      {1.0, std::numeric_limits<double>::infinity(), 1.0});
  expect_rejected(
      {1.0, -std::numeric_limits<double>::infinity(), 1.0});
  expect_rejected({0.0, 0.0, 0.0});
  expect_rejected({std::numeric_limits<double>::max(),
                   std::numeric_limits<double>::max()});

  // nullptr error path.
  EXPECT_FALSE(VwapCurve::FromWeights({}).has_value());
  EXPECT_FALSE(VwapCurve::FromWeights({0.0, 0.0}).has_value());
}

TEST(VwapCurveTest, FromWeightsNormalizesAndPreservesZeros) {
  std::string error = "sentinel";
  const auto curve = VwapCurve::FromWeights({1.0, 0.0, 3.0}, &error);
  ASSERT_TRUE(curve.has_value()) << error;
  EXPECT_TRUE(error.empty());
  const std::vector<double>& weights = curve->Weights();
  ASSERT_EQ(weights.size(), 3u);
  EXPECT_NEAR(weights[0], 0.25, 1e-12);
  EXPECT_DOUBLE_EQ(weights[1], 0.0);
  EXPECT_NEAR(weights[2], 0.75, 1e-12);
  EXPECT_NEAR(weights[0] + weights[1] + weights[2], 1.0, 1e-12);
}

TEST(VwapCurveTest, CdfIsPiecewiseLinearAndClamped) {
  const auto uniform = VwapCurve::FromWeights({1.0, 1.0, 1.0, 1.0});
  ASSERT_TRUE(uniform.has_value());

  EXPECT_DOUBLE_EQ(uniform->CumulativeFractionAt(-1.0), 0.0);
  EXPECT_DOUBLE_EQ(uniform->CumulativeFractionAt(0.0), 0.0);
  EXPECT_NEAR(uniform->CumulativeFractionAt(0.125), 0.125, 1e-12);
  EXPECT_NEAR(uniform->CumulativeFractionAt(0.25), 0.25, 1e-12);
  EXPECT_NEAR(uniform->CumulativeFractionAt(0.5), 0.5, 1e-12);
  EXPECT_NEAR(uniform->CumulativeFractionAt(0.75), 0.75, 1e-12);
  EXPECT_DOUBLE_EQ(uniform->CumulativeFractionAt(1.0), 1.0);
  EXPECT_DOUBLE_EQ(uniform->CumulativeFractionAt(2.0), 1.0);
  EXPECT_DOUBLE_EQ(
      uniform->CumulativeFractionAt(std::numeric_limits<double>::quiet_NaN()),
      0.0);

  EXPECT_DOUBLE_EQ(uniform->WeightFractionBetween(0.0, 1.0), 1.0);
  EXPECT_NEAR(uniform->WeightFractionBetween(0.25, 0.5), 0.25, 1e-12);
  EXPECT_DOUBLE_EQ(uniform->WeightFractionBetween(0.5, 0.25), 0.0);
  EXPECT_DOUBLE_EQ(uniform->WeightFractionBetween(0.0, 0.0), 0.0);

  const VwapCurve u_shape = VwapCurve::DefaultUShapeCurve();
  EXPECT_DOUBLE_EQ(u_shape.CumulativeFractionAt(0.0), 0.0);
  EXPECT_DOUBLE_EQ(u_shape.CumulativeFractionAt(1.0), 1.0);
  double prev = 0.0;
  for (int i = 1; i <= 100; ++i) {
    const double cdf = u_shape.CumulativeFractionAt(static_cast<double>(i) /
                                                    100.0);
    EXPECT_GE(cdf, prev);
    prev = cdf;
  }
  const double open_bucket =
      u_shape.CumulativeFractionAt(1.0 / 16.0);
  const double midday_bucket =
      u_shape.WeightFractionBetween(8.0 / 16.0, 9.0 / 16.0);
  EXPECT_GT(open_bucket, midday_bucket);
}

TEST(VwapExecutorTest, PlanMatchesUShapeProportionsTightly) {
  const ParentOrderParams params =
      MakeParams(Side::kBuy, 100'000, 100, WallMs(9, 30), WallMs(15, 0));
  const VwapConfig config = MakeConfig(16);
  std::string error = "sentinel";
  const auto plan = VwapExecutor::BuildPlan(params, config, &error);
  ASSERT_TRUE(plan.has_value()) << error;
  EXPECT_TRUE(error.empty());
  EXPECT_TRUE(plan->Valid());
  ASSERT_EQ(plan->slices.size(), 16u);
  EXPECT_EQ(SumTargets(*plan), 100'000);

  const std::vector<double>& curve_weights = config.curve.Weights();
  ASSERT_EQ(curve_weights.size(), 16u);

  Qty running_sum = 0;
  double running_weight = 0.0;
  for (std::size_t i = 0; i < plan->slices.size(); ++i) {
    const VwapSlice& slice = plan->slices[i];
    EXPECT_EQ(slice.index, i);
    EXPECT_EQ(slice.target_qty % 100, 0);
    const double expected_qty = curve_weights[i] * 100'000.0;
    const double diff =
        std::abs(static_cast<double>(slice.target_qty) - expected_qty);
    EXPECT_LE(diff, 100.0);
    running_sum += slice.target_qty;
    EXPECT_EQ(slice.target_cum_qty, running_sum);
    running_weight += curve_weights[i];
    EXPECT_NEAR(slice.cumulative_weight, running_weight, 1e-9);
    if (i > 0) {
      EXPECT_GE(slice.fire_ts_ms, plan->slices[i - 1].fire_ts_ms);
    }
  }
  EXPECT_DOUBLE_EQ(plan->slices.back().cumulative_weight, 1.0);

  // U-shape: open and close slices receive strictly more than midday slices.
  const Qty open_qty = plan->slices.front().target_qty;
  const Qty close_qty = plan->slices.back().target_qty;
  for (std::size_t i = 4; i < 12; ++i) {
    EXPECT_GT(open_qty, plan->slices[i].target_qty);
    EXPECT_GT(close_qty, plan->slices[i].target_qty);
  }
}

TEST(VwapExecutorTest, LunchBreakSpanningSkipsLunchWindow) {
  const ParentOrderParams params =
      MakeParams(Side::kBuy, 6000, 100, WallMs(11, 0), WallMs(13, 30));
  const VwapConfig config = MakeConfig(6);
  const auto plan = VwapExecutor::BuildPlan(params, config);
  ASSERT_TRUE(plan.has_value());
  EXPECT_TRUE(plan->Valid());
  ASSERT_EQ(plan->slices.size(), 6u);
  EXPECT_EQ(SumTargets(*plan), 6000);

  const std::vector<TimestampMs> expected = {
      WallMs(11, 0),  WallMs(11, 10), WallMs(11, 20),
      WallMs(13, 0),  WallMs(13, 10), WallMs(13, 20)};
  for (std::size_t i = 0; i < expected.size(); ++i) {
    const VwapSlice& slice = plan->slices[i];
    EXPECT_EQ(slice.index, i);
    EXPECT_EQ(slice.fire_ts_ms, expected[i]);
    EXPECT_TRUE(IsInContinuousTrading(slice.fire_ts_ms));
    EXPECT_FALSE(slice.fire_ts_ms >= kMorningCloseMs &&
                 slice.fire_ts_ms < kAfternoonOpenMs);
    if (i > 0) {
      EXPECT_GE(slice.fire_ts_ms, plan->slices[i - 1].fire_ts_ms);
    }
  }
  EXPECT_DOUBLE_EQ(plan->slices.back().cumulative_weight, 1.0);
  EXPECT_EQ(plan->slices.back().target_cum_qty, 6000);
}

TEST(VwapExecutorTest, BuyOddLotRejectedSellOddLotTailOnLastSlice) {
  {
    const ParentOrderParams params =
        MakeParams(Side::kBuy, 1050, 100, WallMs(9, 30), WallMs(15, 0));
    std::string error = "sentinel";
    const auto plan =
        VwapExecutor::BuildPlan(params, MakeConfig(8), &error);
    EXPECT_FALSE(plan.has_value());
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error, "sentinel");
    EXPECT_FALSE(VwapExecutor::BuildPlan(params, MakeConfig(8), nullptr)
                     .has_value());
  }
  {
    const ParentOrderParams params =
        MakeParams(Side::kSell, 1050, 100, WallMs(9, 30), WallMs(15, 0));
    const auto plan = VwapExecutor::BuildPlan(params, MakeConfig(16));
    ASSERT_TRUE(plan.has_value());
    EXPECT_TRUE(plan->Valid());
    ASSERT_EQ(plan->slices.size(), 16u);
    EXPECT_EQ(SumTargets(*plan), 1050);
    EXPECT_EQ(plan->slices.back().target_qty % 100, 50);
    EXPECT_EQ(plan->slices.back().target_cum_qty, 1050);
    for (std::size_t i = 0; i + 1 < plan->slices.size(); ++i) {
      EXPECT_EQ(plan->slices[i].target_qty % 100, 0);
    }
  }
}

TEST(VwapExecutorTest, RawModeAndZeroDuration) {
  {
    const ParentOrderParams params =
        MakeParams(Side::kBuy, 1000, 100, 1'000, 5'000);
    VwapConfig config = MakeConfig(8);
    config.use_trading_calendar = false;
    const auto plan = VwapExecutor::BuildPlan(params, config);
    ASSERT_TRUE(plan.has_value());
    EXPECT_TRUE(plan->Valid());
    ASSERT_EQ(plan->slices.size(), 8u);
    EXPECT_EQ(SumTargets(*plan), 1000);
    EXPECT_EQ(plan->slices.front().fire_ts_ms, 1'000);
    EXPECT_EQ(plan->slices.back().fire_ts_ms, 4'500);
    for (std::size_t i = 0; i < plan->slices.size(); ++i) {
      EXPECT_GE(plan->slices[i].fire_ts_ms, 1'000);
      EXPECT_LE(plan->slices[i].fire_ts_ms, 5'000);
      if (i > 0) {
        EXPECT_GE(plan->slices[i].fire_ts_ms,
                  plan->slices[i - 1].fire_ts_ms);
      }
    }
    EXPECT_GT(plan->slices.front().target_qty, plan->slices[3].target_qty);
  }
  {
    const ParentOrderParams params =
        MakeParams(Side::kBuy, 400, 100, WallMs(10, 0), WallMs(10, 0));
    const auto plan = VwapExecutor::BuildPlan(params, MakeConfig(4));
    ASSERT_TRUE(plan.has_value());
    EXPECT_TRUE(plan->Valid());
    ASSERT_EQ(plan->slices.size(), 4u);
    EXPECT_EQ(SumTargets(*plan), 400);
    for (const VwapSlice& slice : plan->slices) {
      EXPECT_EQ(slice.fire_ts_ms, WallMs(10, 0));
      EXPECT_EQ(slice.target_qty % 100, 0);
    }
  }
  {
    // Window entirely inside lunch collapses to afternoon open.
    const ParentOrderParams params =
        MakeParams(Side::kBuy, 400, 100, WallMs(12, 0), WallMs(12, 30));
    const auto plan = VwapExecutor::BuildPlan(params, MakeConfig(4));
    ASSERT_TRUE(plan.has_value());
    EXPECT_TRUE(plan->Valid());
    ASSERT_EQ(plan->slices.size(), 4u);
    EXPECT_EQ(SumTargets(*plan), 400);
    for (const VwapSlice& slice : plan->slices) {
      EXPECT_EQ(slice.fire_ts_ms, kAfternoonOpenMs);
    }
  }
}

TEST(VwapExecutorTest, RejectsInvalidInputs) {
  const TimestampMs start = WallMs(9, 30);
  const TimestampMs end = WallMs(15, 0);
  const ParentOrderParams valid_params =
      MakeParams(Side::kBuy, 1000, 100, start, end);
  const VwapConfig valid_config = MakeConfig(8);
  ASSERT_TRUE(
      VwapExecutor::BuildPlan(valid_params, valid_config).has_value());

  auto expect_rejected = [](const ParentOrderParams& params,
                            const VwapConfig& config) {
    std::string error = "sentinel";
    const auto plan = VwapExecutor::BuildPlan(params, config, &error);
    EXPECT_FALSE(plan.has_value());
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error, "sentinel");
    EXPECT_FALSE(
        VwapExecutor::BuildPlan(params, config, nullptr).has_value());
  };

  {
    VwapConfig config = valid_config;
    config.num_slices = 0;
    expect_rejected(valid_params, config);
  }
  const std::vector<double> bad_participation = {
      0.0,
      1.0,
      1.5,
      -0.1,
      std::numeric_limits<double>::quiet_NaN(),
      std::numeric_limits<double>::infinity(),
      -std::numeric_limits<double>::infinity()};
  for (double p : bad_participation) {
    VwapConfig config = valid_config;
    config.max_catchup_participation = p;
    expect_rejected(valid_params, config);
  }
  {
    ParentOrderParams params =
        MakeParams(Side::kBuy, 1000, 100, end, start);
    expect_rejected(params, valid_config);
  }
  {
    ParentOrderParams params =
        MakeParams(Side::kBuy, 1050, 100, start, end);
    expect_rejected(params, valid_config);
  }
  {
    ParentOrderParams params = MakeParams(Side::kBuy, 0, 100, start, end);
    expect_rejected(params, valid_config);
  }
  {
    ParentOrderParams params = MakeParams(Side::kBuy, -100, 100, start, end);
    expect_rejected(params, valid_config);
  }
  {
    ParentOrderParams params = MakeParams(Side::kBuy, 1000, 0, start, end);
    expect_rejected(params, valid_config);
  }
}

TEST(VwapExecutorTest, CatchupSevereUnderExecutionIsStrictlyCapped) {
  const VwapPlan plan =
      MakeSingleSlicePlan(Side::kBuy, 5000, 100, /*fire_ts_ms=*/1000);
  ASSERT_TRUE(plan.Valid());
  const ParentOrder parent =
      MakeActiveParent(Side::kBuy, 5000, 100, 0, 0, 0, 0);

  // deficit = 5000, market_vol = 2000, participation = 0.25 -> cap = 500.
  const Qty qty = VwapExecutor::ComputeCatchupOrderQty(
      parent, plan, /*now_ms=*/1000, /*market_vol_since_last_slice=*/2000, 0.25);
  EXPECT_EQ(qty, 500);
  EXPECT_NE(qty, 5000);
}

TEST(VwapExecutorTest, CatchupZeroVolumeAndBeforeFirstSliceReturnZero) {
  const VwapPlan plan =
      MakeSingleSlicePlan(Side::kBuy, 5000, 100, /*fire_ts_ms=*/1000);
  const ParentOrder parent =
      MakeActiveParent(Side::kBuy, 5000, 100, 0, 0, 0, 0);

  EXPECT_EQ(VwapExecutor::ComputeCatchupOrderQty(parent, plan, 1000, 0, 0.25),
            0);
  EXPECT_EQ(VwapExecutor::ComputeCatchupOrderQty(parent, plan, 1000, -10, 0.25),
            0);
  // Before the first slice the target cumulative quantity is 0.
  EXPECT_EQ(
      VwapExecutor::ComputeCatchupOrderQty(parent, plan, 999, 100'000, 0.25),
      0);
}

TEST(VwapExecutorTest, CatchupDeductsFilledAndActiveLeaves) {
  VwapPlan plan;
  plan.total_qty = 1000;
  plan.lot_size = 100;
  plan.side = Side::kBuy;
  plan.slices = {
      VwapSlice{0, 1000, 0.2, 200, 200},
      VwapSlice{1, 2000, 0.6, 600, 400},
      VwapSlice{2, 3000, 1.0, 1000, 400},
  };
  ASSERT_TRUE(plan.Valid());

  // filled=100, active leaves=150 (50 pending_new + 100 live), remaining=750.
  // At t=2500 target_cum=600 -> deficit=600-100-150=350. Cap=1000. Buy lot
  // alignment floors 350 -> 300. Without the ActiveLeaves deduction the result
  // would have been 500.
  const ParentOrder parent =
      MakeActiveParent(Side::kBuy, 1000, 100, 100, 50, 100, 0);
  const Qty qty = VwapExecutor::ComputeCatchupOrderQty(
      parent, plan, /*now_ms=*/2500, /*market_vol=*/4000, 0.25);
  EXPECT_EQ(qty, 300);

  // Active leaves alone cover the deficit -> no duplicate catch-up order.
  const ParentOrder covered =
      MakeActiveParent(Side::kBuy, 1000, 100, 100, 0, 500, 0);
  EXPECT_EQ(VwapExecutor::ComputeCatchupOrderQty(covered, plan, 2500, 4000,
                                                 0.25),
            0);

  // Already filled up to the target -> zero deficit.
  const ParentOrder filled_up =
      MakeActiveParent(Side::kBuy, 1000, 100, 600, 0, 0, 0);
  EXPECT_EQ(VwapExecutor::ComputeCatchupOrderQty(filled_up, plan, 2500, 4000,
                                                 0.25),
            0);
}

TEST(VwapExecutorTest, CatchupBuyRespectsLotAlignment) {
  const VwapPlan plan =
      MakeSingleSlicePlan(Side::kBuy, 1000, 100, /*fire_ts_ms=*/1000);
  const ParentOrder parent =
      MakeActiveParent(Side::kBuy, 1000, 100, 0, 0, 0, 0);

  // 0.25 * 2200 = 550 -> floor to lot_size 100 = 500.
  EXPECT_EQ(VwapExecutor::ComputeCatchupOrderQty(parent, plan, 1000, 2200,
                                                 0.25),
            500);
  // 0.25 * 2400 = 600 -> exact lot multiple.
  EXPECT_EQ(VwapExecutor::ComputeCatchupOrderQty(parent, plan, 1000, 2400,
                                                 0.25),
            600);
  // Cap below one lot yields zero.
  EXPECT_EQ(VwapExecutor::ComputeCatchupOrderQty(parent, plan, 1000, 200,
                                                 0.25),
            0);
}

TEST(VwapExecutorTest, CatchupSellOddLotTailNeverExceedsCap) {
  const ParentOrderParams params =
      MakeParams(Side::kSell, 1050, 100, WallMs(9, 30), WallMs(15, 0));
  const auto plan = VwapExecutor::BuildPlan(params, MakeConfig(4));
  ASSERT_TRUE(plan.has_value());
  ASSERT_TRUE(plan->Valid());
  const TimestampMs last_fire = plan->slices.back().fire_ts_ms;

  // Filled 1000, remaining odd-lot tail 50. Cap 250 >= 50 -> sell 50 at once.
  const ParentOrder tail_parent =
      MakeActiveParent(Side::kSell, 1050, 100, 1000, 0, 0, 0);
  EXPECT_EQ(VwapExecutor::ComputeCatchupOrderQty(tail_parent, *plan, last_fire,
                                                 1000, 0.25),
            50);

  // Cap 25 < 50 -> cannot dump the odd-lot tail past the catch-up cap.
  EXPECT_EQ(VwapExecutor::ComputeCatchupOrderQty(tail_parent, *plan, last_fire,
                                                 100, 0.25),
            0);

  // Remaining 1050 >= lot_size -> whole lots only (odd tail deferred until
  // remaining drops below lot_size).
  const ParentOrder full_parent =
      MakeActiveParent(Side::kSell, 1050, 100, 0, 0, 0, 0);
  EXPECT_EQ(VwapExecutor::ComputeCatchupOrderQty(full_parent, *plan, last_fire,
                                                 10'000, 0.25),
            1000);
}

TEST(VwapExecutorTest, CatchupRejectsInvalidParticipationAndStates) {
  const VwapPlan plan =
      MakeSingleSlicePlan(Side::kBuy, 1000, 100, /*fire_ts_ms=*/1000);
  const ParentOrder active_parent =
      MakeActiveParent(Side::kBuy, 1000, 100, 0, 0, 0, 0);

  const std::vector<double> bad_participation = {
      0.0,
      1.0,
      1.5,
      -0.1,
      std::numeric_limits<double>::quiet_NaN(),
      std::numeric_limits<double>::infinity(),
      -std::numeric_limits<double>::infinity()};
  for (double p : bad_participation) {
    EXPECT_EQ(VwapExecutor::ComputeCatchupOrderQty(active_parent, plan, 1000,
                                                   10'000, p),
              0);
  }

  const std::vector<ParentState> inactive_states = {
      ParentState::kPending,   ParentState::kPaused,
      ParentState::kCancelling, ParentState::kCompleted,
      ParentState::kCompletedWithResidue, ParentState::kCancelled,
      ParentState::kRejected};
  for (ParentState state : inactive_states) {
    ParentOrder parent = active_parent;
    parent.state = state;
    EXPECT_EQ(
        VwapExecutor::ComputeCatchupOrderQty(parent, plan, 1000, 10'000, 0.25),
        0);
  }

  ParentOrder no_remaining = active_parent;
  no_remaining.remaining_qty = 0;
  EXPECT_EQ(VwapExecutor::ComputeCatchupOrderQty(no_remaining, plan, 1000,
                                                 10'000, 0.25),
            0);

  VwapPlan invalid_plan;
  invalid_plan.total_qty = 1000;
  invalid_plan.lot_size = 100;
  invalid_plan.side = Side::kBuy;
  EXPECT_FALSE(invalid_plan.Valid());
  EXPECT_EQ(VwapExecutor::ComputeCatchupOrderQty(active_parent, invalid_plan,
                                                 1000, 10'000, 0.25),
            0);
}

TEST(VwapPlanTest, ValidChecksInvariants) {
  VwapPlan plan;
  EXPECT_TRUE(plan.Valid());

  plan.total_qty = 200;
  plan.lot_size = 100;
  plan.side = Side::kBuy;
  plan.slices = {VwapSlice{0, 1000, 0.5, 100, 100}};
  EXPECT_FALSE(plan.Valid());

  plan.slices = {VwapSlice{0, 1000, 0.5, 100, 100},
                 VwapSlice{1, 900, 1.0, 200, 100}};
  EXPECT_FALSE(plan.Valid());

  plan.slices = {VwapSlice{0, 1000, 1.2, 100, 100},
                 VwapSlice{1, 2000, 1.0, 200, 100}};
  EXPECT_FALSE(plan.Valid());

  plan.slices = {VwapSlice{0, 1000, 0.5, 100, 50},
                 VwapSlice{1, 2000, 1.0, 200, 150}};
  EXPECT_FALSE(plan.Valid());

  plan.slices = {VwapSlice{0, 1000, 0.5, 100, 100},
                 VwapSlice{1, 2000, 1.0, 200, 100}};
  EXPECT_TRUE(plan.Valid());

  plan.slices = {VwapSlice{0, 1000, 0.5, 100, 100},
                 VwapSlice{1, 2000, 1.0, 200, -100}};
  EXPECT_FALSE(plan.Valid());

  plan.slices.clear();
  EXPECT_FALSE(plan.Valid());
}

TEST(VwapPlanTest, ValidRejectsTargetCumMismatch) {
  VwapPlan plan;
  plan.total_qty = 200;
  plan.lot_size = 100;
  plan.side = Side::kBuy;
  plan.slices = {VwapSlice{0, 1000, 0.5, 100, 100},
                 VwapSlice{1, 2000, 1.0, 200, 100}};
  ASSERT_TRUE(plan.Valid());

  plan.slices[0].target_cum_qty = 50;
  EXPECT_FALSE(plan.Valid());
  plan.slices[0].target_cum_qty = 100;

  plan.slices[1].target_cum_qty = 150;
  EXPECT_FALSE(plan.Valid());
  plan.slices[1].target_cum_qty = 250;
  EXPECT_FALSE(plan.Valid());
}

TEST(VwapCurveTest, ZeroWeightMiddayWindowFallsBackToUniform) {
  const auto curve = VwapCurve::FromWeights({1.0, 0.0, 0.0, 1.0});
  ASSERT_TRUE(curve.has_value());
  VwapConfig config;
  config.curve = *curve;
  config.num_slices = 4;
  config.use_trading_calendar = true;

  // 10:30-14:00 maps onto continuous progress [0.25, 0.75], where the curve
  // weight is identically zero.
  const ParentOrderParams params =
      MakeParams(Side::kBuy, 400, 100, WallMs(10, 30), WallMs(14, 0));
  const auto plan = VwapExecutor::BuildPlan(params, config);
  ASSERT_TRUE(plan.has_value());
  EXPECT_TRUE(plan->Valid());
  ASSERT_EQ(plan->slices.size(), 4u);
  EXPECT_EQ(SumTargets(*plan), 400);
  for (std::size_t i = 0; i < plan->slices.size(); ++i) {
    EXPECT_EQ(plan->slices[i].target_qty, 100);
    EXPECT_NEAR(plan->slices[i].cumulative_weight,
                static_cast<double>(i + 1) / 4.0, 1e-12);
  }
  EXPECT_DOUBLE_EQ(plan->slices.back().cumulative_weight, 1.0);
}

TEST(VwapExecutorTest, NegativeRawTimestampsPreserveMonotonicity) {
  for (const auto& [start, end] :
       std::vector<std::pair<TimestampMs, TimestampMs>>{
           {-5000, -1000}, {-3000, 3000}, {-10000, -9000}}) {
    const ParentOrderParams params =
        MakeParams(Side::kBuy, 800, 100, start, end);
    VwapConfig config = MakeConfig(8);
    config.use_trading_calendar = false;
    const auto plan = VwapExecutor::BuildPlan(params, config);
    ASSERT_TRUE(plan.has_value());
    EXPECT_TRUE(plan->Valid());
    ASSERT_EQ(plan->slices.size(), 8u);
    EXPECT_EQ(SumTargets(*plan), 800);
    EXPECT_EQ(plan->slices.front().fire_ts_ms, start);
    for (std::size_t i = 0; i < plan->slices.size(); ++i) {
      EXPECT_GE(plan->slices[i].fire_ts_ms, start);
      EXPECT_LT(plan->slices[i].fire_ts_ms, end);
      if (i > 0) {
        EXPECT_GE(plan->slices[i].fire_ts_ms,
                  plan->slices[i - 1].fire_ts_ms);
      }
    }
  }
}

TEST(VwapExecutorTest, CatchupDuringLunchUsesPreLunchSlice) {
  const ParentOrderParams params =
      MakeParams(Side::kBuy, 6000, 100, WallMs(11, 0), WallMs(13, 30));
  const VwapConfig config = MakeConfig(6);
  const auto plan = VwapExecutor::BuildPlan(params, config);
  ASSERT_TRUE(plan.has_value());
  ASSERT_TRUE(plan->Valid());
  ASSERT_EQ(plan->slices.size(), 6u);
  ASSERT_EQ(plan->slices[2].fire_ts_ms, WallMs(11, 20));
  ASSERT_EQ(plan->slices[3].fire_ts_ms, WallMs(13, 0));
  ASSERT_GT(plan->slices[2].target_cum_qty, 0);
  ASSERT_GT(plan->slices[3].target_cum_qty, plan->slices[2].target_cum_qty);

  const ParentOrder parent =
      MakeActiveParent(Side::kBuy, 6000, 100, 0, 0, 0, 0);
  const auto at = [&plan, &parent](TimestampMs now_ms) {
    return VwapExecutor::ComputeCatchupOrderQty(
        parent, *plan, now_ms, /*market_vol_since_last_slice=*/1'000'000,
        0.25);
  };

  EXPECT_EQ(at(kMorningCloseMs), plan->slices[2].target_cum_qty);
  EXPECT_EQ(at(WallMs(12, 0)), plan->slices[2].target_cum_qty);
  EXPECT_EQ(at(kAfternoonOpenMs - 1), plan->slices[2].target_cum_qty);
  EXPECT_EQ(at(kAfternoonOpenMs), plan->slices[3].target_cum_qty);
}

TEST(VwapExecutorTest, CatchupRejectsInvalidParentAndPlanMismatch) {
  const VwapPlan plan =
      MakeSingleSlicePlan(Side::kBuy, 1000, 100, /*fire_ts_ms=*/1000);
  const ParentOrder base = MakeActiveParent(Side::kBuy, 1000, 100, 0, 0, 0, 0);
  const auto eval = [&plan](const ParentOrder& parent) {
    return VwapExecutor::ComputeCatchupOrderQty(parent, plan, 1000, 10'000,
                                                0.25);
  };
  ASSERT_EQ(eval(base), 1000);

  {
    ParentOrder negative_leaf = base;
    negative_leaf.pending_new_leaves = -1;
    EXPECT_EQ(eval(negative_leaf), 0);
  }
  {
    ParentOrder negative_live = base;
    negative_live.live_leaves = -100;
    negative_live.remaining_qty = 1100;
    EXPECT_EQ(eval(negative_live), 0);
  }
  {
    ParentOrder negative_cancel = base;
    negative_cancel.pending_cancel_leaves = -1;
    negative_cancel.remaining_qty = 1001;
    EXPECT_EQ(eval(negative_cancel), 0);
  }
  {
    ParentOrder overflowing = base;
    overflowing.pending_new_leaves = std::numeric_limits<Qty>::max();
    overflowing.live_leaves = std::numeric_limits<Qty>::max();
    overflowing.pending_cancel_leaves = std::numeric_limits<Qty>::max();
    overflowing.remaining_qty = 0;
    EXPECT_EQ(eval(overflowing), 0);
  }
  {
    ParentOrder mismatched_side =
        MakeActiveParent(Side::kSell, 1000, 100, 0, 0, 0, 0);
    EXPECT_EQ(eval(mismatched_side), 0);
  }
  {
    ParentOrder mismatched_lot =
        MakeActiveParent(Side::kBuy, 1000, 50, 0, 0, 0, 0);
    EXPECT_EQ(eval(mismatched_lot), 0);
  }
  {
    ParentOrder mismatched_total =
        MakeActiveParent(Side::kBuy, 2000, 100, 0, 0, 0, 0);
    EXPECT_EQ(eval(mismatched_total), 0);
  }
}

}  // namespace
