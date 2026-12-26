#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "algo/executors/twap_executor.h"

namespace {

using algo::AlgoEngine;
using algo::AlgoType;
using algo::ChildOrderRequest;
using algo::IClock;
using algo::IMarketDataView;
using algo::IOrderSender;
using algo::IsInContinuousTrading;
using algo::MarketSnapshot;
using algo::OrderType;
using algo::ParentOrderId;
using algo::ParentOrderParams;
using algo::ParentSubmitRequest;
using algo::Price;
using algo::Qty;
using algo::Side;
using algo::SubmitStatus;
using algo::SymbolId;
using algo::TimestampMs;
using algo::TwapConfig;
using algo::TwapExecutor;
using algo::TwapPlan;
using algo::TwapSlice;
using algo::kAfternoonOpenMs;
using algo::kMorningCloseMs;
using algo::kPriceTick;

TimestampMs WallMs(int h, int m, int s = 0) {
  return static_cast<TimestampMs>(h * 3600 + m * 60 + s) * 1000;
}

ParentOrderParams MakeParams(Side side, Qty total_qty, Qty lot_size,
                             TimestampMs start_ts_ms, TimestampMs end_ts_ms) {
  ParentOrderParams params;
  params.parent_id = 1;
  params.symbol_id = 600'000;
  params.account_id = 7;
  params.algo_type = AlgoType::kTwap;
  params.side = side;
  params.total_qty = total_qty;
  params.lot_size = lot_size;
  params.start_ts_ms = start_ts_ms;
  params.end_ts_ms = end_ts_ms;
  return params;
}

TwapConfig MakeConfig(std::size_t num_slices) {
  TwapConfig config;
  config.num_slices = num_slices;
  config.use_trading_calendar = true;
  return config;
}

Qty SumTargets(const TwapPlan& plan) {
  Qty sum = 0;
  for (const TwapSlice& slice : plan.slices) {
    sum += slice.target_qty;
  }
  return sum;
}

class MockSender : public IOrderSender {
 public:
  std::vector<ChildOrderRequest> new_orders;

  bool SendNewOrder(const ChildOrderRequest& req) override {
    new_orders.push_back(req);
    return true;
  }

  bool SendCancelOrder(const algo::CancelChildRequest&) override {
    return true;
  }

  bool IsConnected() const noexcept override { return true; }
};

class MockMarketData : public IMarketDataView {
 public:
  bool GetSnapshot(SymbolId, MarketSnapshot&) const noexcept override {
    return false;
  }

  void RecordOwnFill(SymbolId, Qty) noexcept override {}
};

class MockClock : public IClock {
 public:
  TimestampMs now_ms{0};

  TimestampMs NowMs() const noexcept override { return now_ms; }
};

TEST(TwapExecutorTest, LunchBreakSpanningSlices) {
  const ParentOrderParams params =
      MakeParams(Side::kBuy, 600, 100, WallMs(11, 0), WallMs(13, 30));
  const TwapConfig config = MakeConfig(6);

  std::string error = "sentinel";
  const auto plan = TwapExecutor::BuildPlan(params, config, &error);
  ASSERT_TRUE(plan.has_value()) << error;
  EXPECT_TRUE(error.empty());
  EXPECT_TRUE(plan->Valid());
  ASSERT_EQ(plan->slices.size(), 6u);

  const std::vector<TimestampMs> expected = {
      WallMs(11, 0),  WallMs(11, 10), WallMs(11, 20),
      WallMs(13, 0),  WallMs(13, 10), WallMs(13, 20)};
  for (std::size_t i = 0; i < expected.size(); ++i) {
    EXPECT_EQ(plan->slices[i].index, i);
    EXPECT_EQ(plan->slices[i].fire_ts_ms, expected[i]);
    EXPECT_EQ(plan->slices[i].target_qty, 100);
    EXPECT_TRUE(IsInContinuousTrading(plan->slices[i].fire_ts_ms));
    EXPECT_FALSE(plan->slices[i].fire_ts_ms >= kMorningCloseMs &&
                 plan->slices[i].fire_ts_ms < kAfternoonOpenMs);
  }

  std::size_t at_afternoon_open = 0;
  for (const TwapSlice& slice : plan->slices) {
    if (slice.fire_ts_ms == kAfternoonOpenMs) {
      ++at_afternoon_open;
    }
  }
  EXPECT_EQ(at_afternoon_open, 1u);
  EXPECT_EQ(plan->total_qty, 600);
  EXPECT_EQ(SumTargets(*plan), 600);
}

TEST(TwapExecutorTest, SameSeedIsDeterministicAndDifferentSeedDiffers) {
  const ParentOrderParams params =
      MakeParams(Side::kBuy, 10'000, 100, WallMs(9, 30), WallMs(15, 0));
  TwapConfig config = MakeConfig(10);
  config.time_jitter_ratio = 0.25;
  config.qty_jitter_ratio = 0.25;
  config.seed = 0x123456789abcdefULL;

  const auto plan_a = TwapExecutor::BuildPlan(params, config);
  const auto plan_b = TwapExecutor::BuildPlan(params, config);
  ASSERT_TRUE(plan_a.has_value());
  ASSERT_TRUE(plan_b.has_value());
  EXPECT_TRUE(plan_a->Valid());
  EXPECT_TRUE(plan_b->Valid());
  ASSERT_EQ(plan_a->slices.size(), plan_b->slices.size());
  for (std::size_t i = 0; i < plan_a->slices.size(); ++i) {
    EXPECT_EQ(plan_a->slices[i].index, plan_b->slices[i].index);
    EXPECT_EQ(plan_a->slices[i].fire_ts_ms, plan_b->slices[i].fire_ts_ms);
    EXPECT_EQ(plan_a->slices[i].target_qty, plan_b->slices[i].target_qty);
  }

  TwapConfig other = config;
  other.seed = 0xfedcba987654321ULL;
  const auto plan_c = TwapExecutor::BuildPlan(params, other);
  ASSERT_TRUE(plan_c.has_value());
  EXPECT_TRUE(plan_c->Valid());
  ASSERT_EQ(plan_c->slices.size(), plan_a->slices.size());
  bool differs = false;
  for (std::size_t i = 0; i < plan_c->slices.size(); ++i) {
    if (plan_c->slices[i].fire_ts_ms != plan_a->slices[i].fire_ts_ms ||
        plan_c->slices[i].target_qty != plan_a->slices[i].target_qty) {
      differs = true;
      break;
    }
  }
  EXPECT_TRUE(differs);
}

TEST(TwapExecutorTest, QuantityConservationEvenAndOddSlices) {
  {
    const ParentOrderParams params =
        MakeParams(Side::kBuy, 1000, 100, WallMs(9, 30), WallMs(15, 0));
    const auto plan = TwapExecutor::BuildPlan(params, MakeConfig(4));
    ASSERT_TRUE(plan.has_value());
    EXPECT_TRUE(plan->Valid());
    ASSERT_EQ(plan->slices.size(), 4u);
    EXPECT_EQ(SumTargets(*plan), 1000);
    const std::vector<Qty> expected = {300, 300, 200, 200};
    for (std::size_t i = 0; i < expected.size(); ++i) {
      EXPECT_EQ(plan->slices[i].target_qty, expected[i]);
      EXPECT_EQ(plan->slices[i].target_qty % 100, 0);
    }
  }
  {
    const ParentOrderParams params =
        MakeParams(Side::kBuy, 1000, 100, WallMs(9, 30), WallMs(15, 0));
    const auto plan = TwapExecutor::BuildPlan(params, MakeConfig(3));
    ASSERT_TRUE(plan.has_value());
    EXPECT_TRUE(plan->Valid());
    ASSERT_EQ(plan->slices.size(), 3u);
    EXPECT_EQ(SumTargets(*plan), 1000);
    for (const TwapSlice& slice : plan->slices) {
      EXPECT_EQ(slice.target_qty % 100, 0);
    }
    EXPECT_EQ(plan->slices[0].target_qty, 400);
    EXPECT_EQ(plan->slices[1].target_qty, 300);
    EXPECT_EQ(plan->slices[2].target_qty, 300);
  }
}

TEST(TwapExecutorTest, BuyOddLotRejected) {
  const ParentOrderParams params =
      MakeParams(Side::kBuy, 1050, 100, WallMs(9, 30), WallMs(15, 0));
  std::string error;
  const auto plan = TwapExecutor::BuildPlan(params, MakeConfig(3), &error);
  EXPECT_FALSE(plan.has_value());
  EXPECT_FALSE(error.empty());
}

TEST(TwapExecutorTest, SellOddLotTailOnLastSlice) {
  {
    const ParentOrderParams params =
        MakeParams(Side::kSell, 1050, 100, WallMs(9, 30), WallMs(15, 0));
    const auto plan = TwapExecutor::BuildPlan(params, MakeConfig(3));
    ASSERT_TRUE(plan.has_value());
    EXPECT_TRUE(plan->Valid());
    ASSERT_EQ(plan->slices.size(), 3u);
    EXPECT_EQ(SumTargets(*plan), 1050);
    EXPECT_EQ(plan->slices[0].target_qty, 400);
    EXPECT_EQ(plan->slices[1].target_qty, 300);
    EXPECT_EQ(plan->slices[2].target_qty, 350);
    EXPECT_EQ(plan->slices[0].target_qty % 100, 0);
    EXPECT_EQ(plan->slices[1].target_qty % 100, 0);
    EXPECT_EQ(plan->slices[2].target_qty % 100, 50);
  }
  {
    const ParentOrderParams params =
        MakeParams(Side::kSell, 1050, 100, WallMs(9, 30), WallMs(15, 0));
    TwapConfig config = MakeConfig(3);
    config.time_jitter_ratio = 0.2;
    config.qty_jitter_ratio = 0.4;
    config.seed = 77;
    const auto plan = TwapExecutor::BuildPlan(params, config);
    ASSERT_TRUE(plan.has_value());
    EXPECT_TRUE(plan->Valid());
    ASSERT_EQ(plan->slices.size(), 3u);
    EXPECT_EQ(SumTargets(*plan), 1050);
    EXPECT_EQ(plan->slices[0].target_qty % 100, 0);
    EXPECT_EQ(plan->slices[1].target_qty % 100, 0);
    EXPECT_EQ(plan->slices[2].target_qty % 100, 50);
  }
}

TEST(TwapExecutorTest, FewerLotsThanSlicesConservesTotal) {
  {
    const ParentOrderParams params =
        MakeParams(Side::kBuy, 200, 100, WallMs(9, 30), WallMs(15, 0));
    TwapConfig config = MakeConfig(5);
    config.time_jitter_ratio = 0.2;
    config.qty_jitter_ratio = 0.4;
    config.seed = 11;
    const auto plan = TwapExecutor::BuildPlan(params, config);
    ASSERT_TRUE(plan.has_value());
    EXPECT_TRUE(plan->Valid());
    ASSERT_EQ(plan->slices.size(), 5u);
    EXPECT_EQ(SumTargets(*plan), 200);
    std::size_t nonzero = 0;
    for (const TwapSlice& slice : plan->slices) {
      EXPECT_GE(slice.target_qty, 0);
      EXPECT_EQ(slice.target_qty % 100, 0);
      if (slice.target_qty > 0) {
        ++nonzero;
      }
    }
    EXPECT_EQ(nonzero, 2u);
  }
  {
    const ParentOrderParams params =
        MakeParams(Side::kSell, 250, 100, WallMs(9, 30), WallMs(15, 0));
    const auto plan = TwapExecutor::BuildPlan(params, MakeConfig(5));
    ASSERT_TRUE(plan.has_value());
    EXPECT_TRUE(plan->Valid());
    ASSERT_EQ(plan->slices.size(), 5u);
    EXPECT_EQ(SumTargets(*plan), 250);
    const std::vector<Qty> expected = {100, 100, 0, 0, 50};
    for (std::size_t i = 0; i < expected.size(); ++i) {
      EXPECT_EQ(plan->slices[i].target_qty, expected[i]);
    }
  }
}

TEST(TwapExecutorTest, RejectsInvalidInputs) {
  const TimestampMs start = WallMs(9, 30);
  const TimestampMs end = WallMs(15, 0);
  const ParentOrderParams valid_params =
      MakeParams(Side::kBuy, 1000, 100, start, end);
  const TwapConfig valid_config = MakeConfig(4);
  ASSERT_TRUE(TwapExecutor::BuildPlan(valid_params, valid_config).has_value());

  auto expect_rejected = [](const ParentOrderParams& params,
                            const TwapConfig& config) {
    std::string error = "sentinel";
    const auto plan = TwapExecutor::BuildPlan(params, config, &error);
    EXPECT_FALSE(plan.has_value());
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error, "sentinel");
    EXPECT_FALSE(
        TwapExecutor::BuildPlan(params, config, nullptr).has_value());
  };

  {
    TwapConfig config = valid_config;
    config.num_slices = 0;
    expect_rejected(valid_params, config);
  }
  {
    TwapConfig config = valid_config;
    config.time_jitter_ratio = 0.5;
    expect_rejected(valid_params, config);
  }
  {
    TwapConfig config = valid_config;
    config.time_jitter_ratio = -0.01;
    expect_rejected(valid_params, config);
  }
  {
    TwapConfig config = valid_config;
    config.time_jitter_ratio = std::numeric_limits<double>::quiet_NaN();
    expect_rejected(valid_params, config);
  }
  {
    TwapConfig config = valid_config;
    config.time_jitter_ratio = std::numeric_limits<double>::infinity();
    expect_rejected(valid_params, config);
  }
  {
    TwapConfig config = valid_config;
    config.qty_jitter_ratio = 0.5;
    expect_rejected(valid_params, config);
  }
  {
    TwapConfig config = valid_config;
    config.qty_jitter_ratio = -0.01;
    expect_rejected(valid_params, config);
  }
  {
    TwapConfig config = valid_config;
    config.qty_jitter_ratio = std::numeric_limits<double>::quiet_NaN();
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
    ParentOrderParams params = MakeParams(Side::kBuy, 1000, 0, start, end);
    expect_rejected(params, valid_config);
  }
}

TEST(TwapExecutorTest, MonotonicAndInWindowAtMaxJitter) {
  const ParentOrderParams params =
      MakeParams(Side::kBuy, 50'000, 100, WallMs(9, 30), WallMs(15, 0));
  for (std::uint64_t seed = 0; seed < 100; ++seed) {
    TwapConfig config = MakeConfig(37);
    config.time_jitter_ratio = 0.49;
    config.qty_jitter_ratio = 0.49;
    config.seed = seed;
    const auto plan = TwapExecutor::BuildPlan(params, config);
    ASSERT_TRUE(plan.has_value());
    ASSERT_TRUE(plan->Valid());
    ASSERT_EQ(plan->slices.size(), 37u);
    EXPECT_EQ(SumTargets(*plan), 50'000);
    for (std::size_t i = 0; i < plan->slices.size(); ++i) {
      const TwapSlice& slice = plan->slices[i];
      EXPECT_EQ(slice.target_qty % 100, 0);
      EXPECT_GE(slice.fire_ts_ms, WallMs(9, 30));
      EXPECT_LE(slice.fire_ts_ms, WallMs(15, 0));
      EXPECT_TRUE(IsInContinuousTrading(slice.fire_ts_ms));
      EXPECT_FALSE(slice.fire_ts_ms >= kMorningCloseMs &&
                   slice.fire_ts_ms < kAfternoonOpenMs);
      if (i > 0) {
        EXPECT_GE(slice.fire_ts_ms, plan->slices[i - 1].fire_ts_ms);
      }
    }
  }

  const ParentOrderParams raw_params =
      MakeParams(Side::kBuy, 50'000, 100, 1'000'000, 5'000'000);
  for (std::uint64_t seed = 0; seed < 50; ++seed) {
    TwapConfig config = MakeConfig(23);
    config.time_jitter_ratio = 0.49;
    config.qty_jitter_ratio = 0.49;
    config.seed = seed;
    config.use_trading_calendar = false;
    const auto plan = TwapExecutor::BuildPlan(raw_params, config);
    ASSERT_TRUE(plan.has_value());
    ASSERT_TRUE(plan->Valid());
    ASSERT_EQ(plan->slices.size(), 23u);
    EXPECT_EQ(SumTargets(*plan), 50'000);
    for (std::size_t i = 0; i < plan->slices.size(); ++i) {
      const TwapSlice& slice = plan->slices[i];
      EXPECT_GE(slice.fire_ts_ms, 1'000'000);
      EXPECT_LE(slice.fire_ts_ms, 5'000'000);
      if (i > 0) {
        EXPECT_GE(slice.fire_ts_ms, plan->slices[i - 1].fire_ts_ms);
      }
    }
  }
}

TEST(TwapExecutorTest, ZeroDurationWindowConservesTotal) {
  {
    const ParentOrderParams params =
        MakeParams(Side::kBuy, 500, 100, WallMs(10, 0), WallMs(10, 0));
    TwapConfig config = MakeConfig(5);
    config.time_jitter_ratio = 0.4;
    config.qty_jitter_ratio = 0.4;
    config.seed = 9;
    const auto plan = TwapExecutor::BuildPlan(params, config);
    ASSERT_TRUE(plan.has_value());
    EXPECT_TRUE(plan->Valid());
    ASSERT_EQ(plan->slices.size(), 5u);
    EXPECT_EQ(SumTargets(*plan), 500);
    for (const TwapSlice& slice : plan->slices) {
      EXPECT_EQ(slice.fire_ts_ms, WallMs(10, 0));
      EXPECT_EQ(slice.target_qty % 100, 0);
    }
  }
  {
    // Order window entirely inside the lunch break collapses to afternoon open.
    const ParentOrderParams params =
        MakeParams(Side::kBuy, 400, 100, WallMs(12, 0), WallMs(12, 30));
    const auto plan = TwapExecutor::BuildPlan(params, MakeConfig(4));
    ASSERT_TRUE(plan.has_value());
    EXPECT_TRUE(plan->Valid());
    ASSERT_EQ(plan->slices.size(), 4u);
    EXPECT_EQ(SumTargets(*plan), 400);
    for (const TwapSlice& slice : plan->slices) {
      EXPECT_EQ(slice.fire_ts_ms, kAfternoonOpenMs);
    }
  }
  {
    const ParentOrderParams params =
        MakeParams(Side::kBuy, 300, 100, 123'456, 123'456);
    TwapConfig config = MakeConfig(3);
    config.use_trading_calendar = false;
    const auto plan = TwapExecutor::BuildPlan(params, config);
    ASSERT_TRUE(plan.has_value());
    EXPECT_TRUE(plan->Valid());
    ASSERT_EQ(plan->slices.size(), 3u);
    EXPECT_EQ(SumTargets(*plan), 300);
    for (const TwapSlice& slice : plan->slices) {
      EXPECT_EQ(slice.fire_ts_ms, 123'456);
    }
  }
}

TEST(TwapExecutorTest, RawModeDoesNotSkipLunchBreak) {
  const ParentOrderParams params =
      MakeParams(Side::kBuy, 400, 100, WallMs(11, 0), WallMs(12, 0));
  TwapConfig config = MakeConfig(4);
  config.use_trading_calendar = false;
  const auto plan = TwapExecutor::BuildPlan(params, config);
  ASSERT_TRUE(plan.has_value());
  EXPECT_TRUE(plan->Valid());
  ASSERT_EQ(plan->slices.size(), 4u);
  const std::vector<TimestampMs> expected = {
      WallMs(11, 0), WallMs(11, 15), WallMs(11, 30), WallMs(11, 45)};
  for (std::size_t i = 0; i < expected.size(); ++i) {
    EXPECT_EQ(plan->slices[i].fire_ts_ms, expected[i]);
  }
}

TEST(TwapPlanTest, ValidChecksInvariants) {
  TwapPlan plan;
  EXPECT_TRUE(plan.Valid());

  plan.total_qty = 200;
  plan.lot_size = 100;
  plan.side = Side::kBuy;
  plan.slices = {{0, 1000, 100}};
  EXPECT_FALSE(plan.Valid());

  plan.slices = {{0, 1000, 100}, {1, 900, 100}};
  EXPECT_FALSE(plan.Valid());

  plan.slices = {{0, 1000, 50}, {1, 2000, 150}};
  EXPECT_FALSE(plan.Valid());

  plan.slices = {{0, 1000, 100}, {1, 2000, 100}};
  EXPECT_TRUE(plan.Valid());

  plan.slices = {{0, 1000, 100}, {1, 2000, -100}};
  EXPECT_FALSE(plan.Valid());

  plan.slices.clear();
  EXPECT_FALSE(plan.Valid());
}

TEST(TwapExecutorTest, ScheduleOnEngineFiresSlices) {
  MockSender sender;
  MockMarketData market_data;
  MockClock clock;
  AlgoEngine engine(sender, market_data, clock);

  ParentSubmitRequest req;
  req.parent_id = 42;
  req.symbol_id = 600'000;
  req.account_id = 7;
  req.algo_type = AlgoType::kTwap;
  req.side = Side::kBuy;
  req.total_qty = 300;
  req.lot_size = 100;
  req.limit_price = 0;
  req.tick_size = kPriceTick;
  req.start_ts_ms = 0;
  req.end_ts_ms = 60'000;
  const algo::SubmitResult submitted = engine.SubmitParent(req);
  ASSERT_EQ(submitted.status, SubmitStatus::kAccepted);

  const ParentOrderParams params =
      MakeParams(Side::kBuy, 300, 100, 0, 60'000);
  TwapConfig config = MakeConfig(3);
  config.use_trading_calendar = false;
  const auto plan = TwapExecutor::BuildPlan(params, config);
  ASSERT_TRUE(plan.has_value());
  ASSERT_TRUE(plan->Valid());

  const std::size_t scheduled = TwapExecutor::ScheduleOnEngine(
      engine, 42, *plan, OrderType::kLimit, 1000);
  EXPECT_EQ(scheduled, 3u);
  EXPECT_EQ(engine.TimerWheel().ActiveCount(), 3u);

  engine.OnTimerAdvanceTo(0);
  EXPECT_EQ(sender.new_orders.size(), 1u);
  engine.OnTimerAdvanceTo(20'000);
  EXPECT_EQ(sender.new_orders.size(), 2u);
  engine.OnTimerAdvanceTo(40'000);
  ASSERT_EQ(sender.new_orders.size(), 3u);
  for (const ChildOrderRequest& order : sender.new_orders) {
    EXPECT_EQ(order.parent_id, 42u);
    EXPECT_EQ(order.qty, 100);
    EXPECT_EQ(order.price, 1000);
    EXPECT_EQ(order.order_type, OrderType::kLimit);
    EXPECT_EQ(order.side, Side::kBuy);
  }
  EXPECT_TRUE(engine.VerifyAllInvariants());

  TwapPlan invalid_plan;
  invalid_plan.total_qty = 100;
  EXPECT_EQ(TwapExecutor::ScheduleOnEngine(engine, 42, invalid_plan,
                                           OrderType::kLimit, 1000),
            0u);
}

TEST(TwapExecutorTest, RawModeCrossingZeroDoesNotCollapse) {
  const ParentOrderParams params =
      MakeParams(Side::kBuy, 500, 100, -1000, 1000);
  for (std::uint64_t seed = 0; seed < 50; ++seed) {
    TwapConfig config = MakeConfig(5);
    config.time_jitter_ratio = 0.49;
    config.qty_jitter_ratio = 0.49;
    config.seed = seed;
    config.use_trading_calendar = false;
    const auto plan = TwapExecutor::BuildPlan(params, config);
    ASSERT_TRUE(plan.has_value());
    ASSERT_TRUE(plan->Valid());
    ASSERT_EQ(plan->slices.size(), 5u);
    EXPECT_EQ(SumTargets(*plan), 500);
    for (std::size_t i = 0; i < plan->slices.size(); ++i) {
      const TwapSlice& slice = plan->slices[i];
      EXPECT_GE(slice.fire_ts_ms, -1000);
      EXPECT_LE(slice.fire_ts_ms, 1000);
      if (i > 0) {
        EXPECT_GE(slice.fire_ts_ms, plan->slices[i - 1].fire_ts_ms);
      }
    }
    EXPECT_LT(plan->slices.front().fire_ts_ms, 0);
    EXPECT_GT(plan->slices.back().fire_ts_ms, 0);
    bool has_negative = false;
    bool has_non_negative = false;
    for (const TwapSlice& slice : plan->slices) {
      if (slice.fire_ts_ms < 0) {
        has_negative = true;
      } else {
        has_non_negative = true;
      }
    }
    EXPECT_TRUE(has_negative);
    EXPECT_TRUE(has_non_negative);
  }
}

TEST(TwapExecutorTest, SingleSliceAtMaxJitter) {
  {
    const ParentOrderParams params =
        MakeParams(Side::kBuy, 1000, 100, WallMs(9, 30), WallMs(15, 0));
    TwapConfig config = MakeConfig(1);
    config.time_jitter_ratio = 0.49;
    config.qty_jitter_ratio = 0.49;
    config.seed = 123;
    const auto plan = TwapExecutor::BuildPlan(params, config);
    ASSERT_TRUE(plan.has_value());
    EXPECT_TRUE(plan->Valid());
    ASSERT_EQ(plan->slices.size(), 1u);
    EXPECT_EQ(SumTargets(*plan), 1000);
    EXPECT_EQ(plan->slices[0].target_qty, 1000);
    EXPECT_GE(plan->slices[0].fire_ts_ms, WallMs(9, 30));
    EXPECT_LE(plan->slices[0].fire_ts_ms, WallMs(15, 0));
    EXPECT_TRUE(IsInContinuousTrading(plan->slices[0].fire_ts_ms));
  }
  {
    const ParentOrderParams params =
        MakeParams(Side::kSell, 1050, 100, WallMs(9, 30), WallMs(15, 0));
    TwapConfig config = MakeConfig(1);
    config.time_jitter_ratio = 0.49;
    config.qty_jitter_ratio = 0.49;
    config.seed = 456;
    const auto plan = TwapExecutor::BuildPlan(params, config);
    ASSERT_TRUE(plan.has_value());
    EXPECT_TRUE(plan->Valid());
    ASSERT_EQ(plan->slices.size(), 1u);
    EXPECT_EQ(SumTargets(*plan), 1050);
    EXPECT_EQ(plan->slices[0].target_qty, 1050);
    EXPECT_GE(plan->slices[0].fire_ts_ms, WallMs(9, 30));
    EXPECT_LE(plan->slices[0].fire_ts_ms, WallMs(15, 0));
    EXPECT_TRUE(IsInContinuousTrading(plan->slices[0].fire_ts_ms));
  }
}

TEST(TwapExecutorTest, LunchBoundaryWindowAtMaxJitter) {
  const ParentOrderParams params =
      MakeParams(Side::kBuy, 1000, 100, WallMs(11, 25), WallMs(13, 5));
  for (std::uint64_t seed = 0; seed < 50; ++seed) {
    TwapConfig config = MakeConfig(10);
    config.time_jitter_ratio = 0.49;
    config.qty_jitter_ratio = 0.49;
    config.seed = seed;
    const auto plan = TwapExecutor::BuildPlan(params, config);
    ASSERT_TRUE(plan.has_value());
    ASSERT_TRUE(plan->Valid());
    ASSERT_EQ(plan->slices.size(), 10u);
    EXPECT_EQ(SumTargets(*plan), 1000);
    for (std::size_t i = 0; i < plan->slices.size(); ++i) {
      const TwapSlice& slice = plan->slices[i];
      EXPECT_GE(slice.fire_ts_ms, WallMs(11, 25));
      EXPECT_LE(slice.fire_ts_ms, WallMs(13, 5));
      EXPECT_FALSE(slice.fire_ts_ms >= kMorningCloseMs &&
                   slice.fire_ts_ms < kAfternoonOpenMs);
      EXPECT_TRUE(IsInContinuousTrading(slice.fire_ts_ms));
      if (i > 0) {
        EXPECT_GE(slice.fire_ts_ms, plan->slices[i - 1].fire_ts_ms);
      }
    }
  }
}

TEST(TwapExecutorTest, ScheduleOnEngineValidatesParentAndReportsTimers) {
  MockSender sender;
  MockMarketData market_data;
  MockClock clock;
  AlgoEngine engine(sender, market_data, clock);

  auto submit_parent = [&](ParentOrderId id, Side side, Qty total_qty,
                           Qty lot_size, AlgoType algo_type) {
    ParentSubmitRequest req;
    req.parent_id = id;
    req.symbol_id = 600'000;
    req.account_id = 7;
    req.algo_type = algo_type;
    req.side = side;
    req.total_qty = total_qty;
    req.lot_size = lot_size;
    req.limit_price = 0;
    req.tick_size = kPriceTick;
    req.start_ts_ms = 0;
    req.end_ts_ms = 60'000;
    ASSERT_EQ(engine.SubmitParent(req).status, SubmitStatus::kAccepted);
  };

  submit_parent(10, Side::kBuy, 300, 100, AlgoType::kTwap);
  submit_parent(11, Side::kSell, 300, 100, AlgoType::kTwap);
  submit_parent(12, Side::kBuy, 300, 100, AlgoType::kTwap);
  ASSERT_TRUE(engine.PauseParent(12));

  const ParentOrderParams params =
      MakeParams(Side::kBuy, 300, 100, 0, 60'000);
  TwapConfig config = MakeConfig(3);
  config.use_trading_calendar = false;
  const auto plan = TwapExecutor::BuildPlan(params, config);
  ASSERT_TRUE(plan.has_value());
  ASSERT_TRUE(plan->Valid());

  // Unknown parent.
  std::vector<algo::TimerId> ids;
  EXPECT_EQ(TwapExecutor::ScheduleOnEngine(engine, 999, *plan,
                                           OrderType::kLimit, 1000, &ids),
            0u);
  EXPECT_TRUE(ids.empty());

  // Paused parent.
  EXPECT_EQ(TwapExecutor::ScheduleOnEngine(engine, 12, *plan,
                                           OrderType::kLimit, 1000, &ids),
            0u);
  EXPECT_TRUE(ids.empty());

  // Mismatched side / qty.
  EXPECT_EQ(TwapExecutor::ScheduleOnEngine(engine, 11, *plan,
                                           OrderType::kLimit, 1000, &ids),
            0u);
  EXPECT_TRUE(ids.empty());

  ParentOrderParams other_params = params;
  other_params.total_qty = 400;
  const auto other_plan = TwapExecutor::BuildPlan(other_params, config);
  ASSERT_TRUE(other_plan.has_value());
  EXPECT_EQ(TwapExecutor::ScheduleOnEngine(engine, 10, *other_plan,
                                           OrderType::kLimit, 1000, &ids),
            0u);
  EXPECT_TRUE(ids.empty());

  ParentOrderParams lot_params = params;
  lot_params.lot_size = 200;
  lot_params.total_qty = 400;
  const auto lot_plan = TwapExecutor::BuildPlan(lot_params, config);
  ASSERT_TRUE(lot_plan.has_value());
  EXPECT_EQ(TwapExecutor::ScheduleOnEngine(engine, 10, *lot_plan,
                                           OrderType::kLimit, 1000, &ids),
            0u);
  EXPECT_TRUE(ids.empty());

  // Matching parent: timers scheduled and ids populated.
  EXPECT_EQ(TwapExecutor::ScheduleOnEngine(engine, 10, *plan,
                                           OrderType::kLimit, 1000, &ids),
            3u);
  EXPECT_EQ(ids.size(), 3u);
  EXPECT_EQ(engine.TimerWheel().ActiveCount(), 3u);

  // Slices with target_qty == 0 are skipped.
  const ParentOrderParams zero_params =
      MakeParams(Side::kBuy, 200, 100, 0, 60'000);
  TwapConfig zero_config = MakeConfig(4);
  zero_config.use_trading_calendar = false;
  const auto zero_plan = TwapExecutor::BuildPlan(zero_params, zero_config);
  ASSERT_TRUE(zero_plan.has_value());
  ASSERT_TRUE(zero_plan->Valid());
  bool has_zero_slice = false;
  for (const TwapSlice& slice : zero_plan->slices) {
    if (slice.target_qty == 0) {
      has_zero_slice = true;
    }
  }
  ASSERT_TRUE(has_zero_slice);

  submit_parent(13, Side::kBuy, 200, 100, AlgoType::kTwap);
  std::vector<algo::TimerId> zero_ids;
  EXPECT_EQ(TwapExecutor::ScheduleOnEngine(engine, 13, *zero_plan,
                                           OrderType::kLimit, 1000, &zero_ids),
            2u);
  EXPECT_EQ(zero_ids.size(), 2u);
}

}  // namespace
