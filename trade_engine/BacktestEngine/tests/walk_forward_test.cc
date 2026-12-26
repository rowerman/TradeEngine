#include <gtest/gtest.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <utility>
#include <vector>

#include "backtest/dataset.h"
#include "backtest/events.h"
#include "backtest/walk_forward.h"

namespace {

using backtest::Event;
using backtest::FoldEvaluation;
using backtest::ImmutableMarketDataset;
using backtest::TimeWindow;
using backtest::TimestampNs;
using backtest::WalkForwardConfig;
using backtest::WalkForwardSplit;
using backtest::WalkForwardSummary;
using backtest::WalkForwardWindow;

Event MakeEvent(TimestampNs ts) {
  Event event;
  event.ts_ns = ts;
  return event;
}

ImmutableMarketDataset MakeDatasetFromTimestamps(
    const std::vector<TimestampNs>& timestamps) {
  std::vector<Event> events;
  events.reserve(timestamps.size());
  for (TimestampNs ts : timestamps) {
    events.push_back(MakeEvent(ts));
  }
  return ImmutableMarketDataset(std::move(events));
}

ImmutableMarketDataset MakeRangeDataset(TimestampNs first,
                                        std::size_t count) {
  std::vector<Event> events;
  events.reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    events.push_back(MakeEvent(first + static_cast<TimestampNs>(i)));
  }
  return ImmutableMarketDataset(std::move(events));
}

void ExpectWindowInvariants(const WalkForwardWindow& window,
                            const WalkForwardConfig& config,
                            TimestampNs span_end) {
  const TimeWindow& is = window.in_sample;
  const TimeWindow& oos = window.out_of_sample;
  EXPECT_LT(is.start_ts_ns, is.end_ts_ns);
  EXPECT_LT(oos.start_ts_ns, oos.end_ts_ns);
  EXPECT_GE(oos.start_ts_ns, is.end_ts_ns + config.embargo_ns);
  EXPECT_FALSE(is.Overlaps(oos));
  EXPECT_LE(oos.end_ts_ns, span_end);
}

TEST(WalkForwardSplitTest, RollingWindowsDefaultStepWithEmbargo) {
  WalkForwardConfig config;
  config.is_duration_ns = 100;
  config.oos_duration_ns = 50;
  config.step_ns = 0;  // defaults to oos_duration_ns
  config.embargo_ns = 10;
  config.anchored = false;

  const std::vector<WalkForwardWindow> windows =
      WalkForwardSplit::GenerateWindows(1000, 1400, config);

  ASSERT_EQ(windows.size(), 5u);
  EXPECT_EQ(windows[0].in_sample.start_ts_ns, 1000u);
  EXPECT_EQ(windows[0].in_sample.end_ts_ns, 1100u);
  EXPECT_EQ(windows[0].out_of_sample.start_ts_ns, 1110u);
  EXPECT_EQ(windows[0].out_of_sample.end_ts_ns, 1160u);

  for (std::size_t i = 0; i < windows.size(); ++i) {
    const WalkForwardWindow& window = windows[i];
    EXPECT_EQ(window.fold_index, i);
    ExpectWindowInvariants(window, config, 1400);
    EXPECT_EQ(window.out_of_sample.start_ts_ns,
              window.in_sample.end_ts_ns + config.embargo_ns);
    EXPECT_EQ(window.in_sample.end_ts_ns -
                  window.in_sample.start_ts_ns,
              config.is_duration_ns);
    EXPECT_EQ(window.out_of_sample.end_ts_ns -
                  window.out_of_sample.start_ts_ns,
              config.oos_duration_ns);
    if (i > 0) {
      // Consecutive OOS windows are non-overlapping under the default step.
      EXPECT_LE(windows[i - 1].out_of_sample.end_ts_ns,
                window.out_of_sample.start_ts_ns);
      EXPECT_FALSE(windows[i - 1].out_of_sample.Overlaps(
          window.out_of_sample));
    }
  }
}

TEST(WalkForwardSplitTest, AnchoredWindowsExpandFromStart) {
  WalkForwardConfig config;
  config.is_duration_ns = 100;
  config.oos_duration_ns = 50;
  config.step_ns = 0;  // defaults to oos_duration_ns
  config.embargo_ns = 0;
  config.anchored = true;

  const std::vector<WalkForwardWindow> windows =
      WalkForwardSplit::GenerateWindows(1000, 1400, config);

  ASSERT_EQ(windows.size(), 6u);
  for (std::size_t i = 0; i < windows.size(); ++i) {
    const WalkForwardWindow& window = windows[i];
    EXPECT_EQ(window.fold_index, i);
    ExpectWindowInvariants(window, config, 1400);
    // Anchored IS always starts at the dataset start and expands each fold.
    EXPECT_EQ(window.in_sample.start_ts_ns, 1000u);
    const TimestampNs expected_is_end =
        1000u + 100u + static_cast<TimestampNs>(i) * 50u;
    EXPECT_EQ(window.in_sample.end_ts_ns, expected_is_end);
    EXPECT_EQ(window.out_of_sample.start_ts_ns, expected_is_end);
    if (i > 0) {
      EXPECT_GT(window.in_sample.end_ts_ns,
                windows[i - 1].in_sample.end_ts_ns);
    }
  }
}

TEST(WalkForwardSplitTest, SliceByWindowHalfOpenBoundaries) {
  const ImmutableMarketDataset dataset =
      MakeDatasetFromTimestamps({5, 10, 15, 20, 25, 30});

  const TimeWindow is_window{10, 20};
  const ImmutableMarketDataset is_slice =
      WalkForwardSplit::SliceByWindow(dataset, is_window);
  ASSERT_EQ(is_slice.Size(), 2u);
  EXPECT_EQ(is_slice[0].ts_ns, 10u);  // start included
  EXPECT_EQ(is_slice[1].ts_ns, 15u);
  EXPECT_EQ(is_slice[0].seq, 0u);
  EXPECT_EQ(is_slice[1].seq, 1u);

  const TimeWindow oos_window{20, 30};
  const ImmutableMarketDataset oos_slice =
      WalkForwardSplit::SliceByWindow(dataset, oos_window);
  ASSERT_EQ(oos_slice.Size(), 2u);
  EXPECT_EQ(oos_slice[0].ts_ns, 20u);  // start included
  EXPECT_EQ(oos_slice[1].ts_ns, 25u);
  EXPECT_EQ(oos_slice[0].seq, 0u);
  EXPECT_EQ(oos_slice[1].seq, 1u);

  // End boundary is excluded from the IS slice and 30 excluded from OOS.
  for (const Event& event : is_slice) {
    EXPECT_NE(event.ts_ns, 20u);
  }
  for (const Event& event : oos_slice) {
    EXPECT_NE(event.ts_ns, 30u);
  }
  EXPECT_LT(is_slice.LastTsNs(), oos_slice.FirstTsNs());

  // Empty windows around boundary points.
  EXPECT_TRUE(WalkForwardSplit::SliceByWindow(dataset, {31, 40}).Empty());
  EXPECT_TRUE(WalkForwardSplit::SliceByWindow(dataset, {0, 5}).Empty());
  const ImmutableMarketDataset point_slice =
      WalkForwardSplit::SliceByWindow(dataset, {5, 6});
  ASSERT_EQ(point_slice.Size(), 1u);
  EXPECT_EQ(point_slice[0].ts_ns, 5u);
}

TEST(WalkForwardSplitTest, InvalidConfigAndOverflowGuards) {
  constexpr TimestampNs kMax = std::numeric_limits<TimestampNs>::max();
  WalkForwardConfig config;

  config.is_duration_ns = 0;
  config.oos_duration_ns = 10;
  EXPECT_TRUE(WalkForwardSplit::GenerateWindows(0, 100, config).empty());

  config.is_duration_ns = 10;
  config.oos_duration_ns = 0;
  EXPECT_TRUE(WalkForwardSplit::GenerateWindows(0, 100, config).empty());

  config.is_duration_ns = 10;
  config.oos_duration_ns = 10;
  EXPECT_TRUE(WalkForwardSplit::GenerateWindows(100, 100, config).empty());
  EXPECT_TRUE(WalkForwardSplit::GenerateWindows(100, 50, config).empty());
  // Insufficient span for even one fold (needs 10 + 10).
  EXPECT_TRUE(WalkForwardSplit::GenerateWindows(0, 15, config).empty());

  // Huge durations must not wrap.
  config.is_duration_ns = kMax;
  config.oos_duration_ns = kMax;
  EXPECT_TRUE(WalkForwardSplit::GenerateWindows(0, kMax, config).empty());

  config.is_duration_ns = 10;
  config.oos_duration_ns = 10;
  // start + is_duration overflows uint64.
  EXPECT_TRUE(
      WalkForwardSplit::GenerateWindows(kMax - 2, kMax, config).empty());

  config.is_duration_ns = 1;
  config.oos_duration_ns = 1;
  config.embargo_ns = kMax;
  EXPECT_TRUE(WalkForwardSplit::GenerateWindows(0, kMax, config).empty());

  config.embargo_ns = 0;
  config.step_ns = kMax;
  const std::vector<WalkForwardWindow> huge_step =
      WalkForwardSplit::GenerateWindows(0, 100, config);
  ASSERT_EQ(huge_step.size(), 1u);
  EXPECT_EQ(huge_step[0].in_sample.start_ts_ns, 0u);
  EXPECT_EQ(huge_step[0].out_of_sample.end_ts_ns, 2u);

  config.step_ns = 0;
  const std::vector<WalkForwardWindow> near_max =
      WalkForwardSplit::GenerateWindows(kMax - 5, kMax, config);
  ASSERT_EQ(near_max.size(), 4u);
  for (std::size_t i = 0; i < near_max.size(); ++i) {
    const WalkForwardWindow& window = near_max[i];
    ExpectWindowInvariants(window, config, kMax);
    EXPECT_EQ(window.fold_index, i);
  }
  EXPECT_EQ(near_max.back().out_of_sample.end_ts_ns, kMax);
}

TEST(WalkForwardSplitTest, EvaluateEndToEndAndZeroLeakage) {
  const ImmutableMarketDataset dataset =
      MakeRangeDataset(0, 12);  // timestamps 0..11

  WalkForwardConfig config;
  config.is_duration_ns = 6;
  config.oos_duration_ns = 3;
  config.step_ns = 0;  // 3
  config.embargo_ns = 0;
  config.anchored = false;

  struct RecordedCall {
    int param;
    TimestampNs first_ts;
    TimestampNs last_ts;
    std::size_t size;
  };
  std::vector<RecordedCall> calls;

  auto eval_fn = [&calls](const ImmutableMarketDataset& slice,
                          int param) -> double {
    const TimestampNs first = slice.FirstTsNs();
    const TimestampNs last = slice.LastTsNs();

    TimeWindow allowed{};
    bool is_phase = false;
    if (first == 0 && last == 5 && slice.Size() == 6) {
      allowed = {0, 6};  // fold 0 IS
      is_phase = true;
    } else if (first == 6 && last == 8 && slice.Size() == 3) {
      allowed = {6, 9};  // fold 0 OOS
      is_phase = false;
    } else if (first == 3 && last == 8 && slice.Size() == 6) {
      allowed = {3, 9};  // fold 1 IS
      is_phase = true;
    } else if (first == 9 && last == 11 && slice.Size() == 3) {
      allowed = {9, 12};  // fold 1 OOS
      is_phase = false;
    } else {
      ADD_FAILURE() << "unexpected slice [" << first << ", " << last
                    << "] size=" << slice.Size();
      return std::numeric_limits<double>::quiet_NaN();
    }

    // Every timestamp in the slice must belong to the expected phase window;
    // IS slices must never contain OOS timestamps.
    for (const Event& event : slice.Events()) {
      EXPECT_TRUE(allowed.Contains(event.ts_ns));
    }
    calls.push_back({param, first, last, slice.Size()});

    if (is_phase) {
      return param == 0 ? 8.0 : 5.0;
    }
    // Only the IS winner may ever be evaluated on OOS data.
    EXPECT_EQ(param, 0);
    return param == 0 ? 4.0 : 9.0;
  };

  const std::vector<int> params = {0, 1};
  const WalkForwardSummary summary =
      WalkForwardSplit::Evaluate(dataset, params, config, eval_fn);

  ASSERT_EQ(calls.size(), 6u);
  EXPECT_EQ(calls[0].param, 0);
  EXPECT_EQ(calls[0].first_ts, 0u);
  EXPECT_EQ(calls[0].last_ts, 5u);
  EXPECT_EQ(calls[1].param, 1);
  EXPECT_EQ(calls[1].first_ts, 0u);
  EXPECT_EQ(calls[1].last_ts, 5u);
  EXPECT_EQ(calls[2].param, 0);
  EXPECT_EQ(calls[2].first_ts, 6u);
  EXPECT_EQ(calls[2].last_ts, 8u);
  EXPECT_EQ(calls[3].param, 0);
  EXPECT_EQ(calls[3].first_ts, 3u);
  EXPECT_EQ(calls[3].last_ts, 8u);
  EXPECT_EQ(calls[4].param, 1);
  EXPECT_EQ(calls[4].first_ts, 3u);
  EXPECT_EQ(calls[4].last_ts, 8u);
  EXPECT_EQ(calls[5].param, 0);
  EXPECT_EQ(calls[5].first_ts, 9u);
  EXPECT_EQ(calls[5].last_ts, 11u);

  ASSERT_EQ(summary.folds.size(), 2u);
  for (std::size_t i = 0; i < summary.folds.size(); ++i) {
    const FoldEvaluation& fold = summary.folds[i];
    EXPECT_EQ(fold.fold_index, i);
    EXPECT_EQ(fold.best_param_index, 0u);
    EXPECT_EQ(fold.best_is_score, 8.0);
    EXPECT_EQ(fold.oos_score, 4.0);
    EXPECT_EQ(fold.decay_ratio, 0.5);
  }
  EXPECT_EQ(summary.mean_is_score, 8.0);
  EXPECT_EQ(summary.mean_oos_score, 4.0);
  EXPECT_EQ(summary.mean_decay_ratio, 0.5);
}

TEST(WalkForwardSplitTest, EvaluateNanScoresDoNotPoisonSelection) {
  const ImmutableMarketDataset dataset =
      MakeRangeDataset(0, 12);  // timestamps 0..11

  WalkForwardConfig config;
  config.is_duration_ns = 6;
  config.oos_duration_ns = 3;
  config.step_ns = 0;
  config.embargo_ns = 0;
  config.anchored = false;

  struct RecordedCall {
    int param;
  };
  std::vector<RecordedCall> calls;

  auto eval_fn = [&calls](const ImmutableMarketDataset& slice,
                          int param) -> double {
    const std::size_t slot = calls.size();
    calls.push_back({param});
    // Calls are ordered per fold: 4 IS calls then 1 OOS call.
    const bool is_oos = (slot % 5u) == 4u;
    if (is_oos) {
      return 2.0;
    }
    EXPECT_FALSE(slice.Empty());
    if (param == 0) {
      return std::numeric_limits<double>::quiet_NaN();
    }
    if (param == 1) {
      return -std::numeric_limits<double>::infinity();
    }
    return 5.0;  // params 2 and 3 tie; smallest index must win.
  };

  const std::vector<int> params = {0, 1, 2, 3};
  const WalkForwardSummary summary =
      WalkForwardSplit::Evaluate(dataset, params, config, eval_fn);

  ASSERT_EQ(calls.size(), 10u);
  EXPECT_EQ(calls[4].param, 2);
  EXPECT_EQ(calls[9].param, 2);

  ASSERT_EQ(summary.folds.size(), 2u);
  for (std::size_t i = 0; i < summary.folds.size(); ++i) {
    const FoldEvaluation& fold = summary.folds[i];
    EXPECT_EQ(fold.fold_index, i);
    EXPECT_EQ(fold.best_param_index, 2u);
    EXPECT_EQ(fold.best_is_score, 5.0);
    EXPECT_EQ(fold.oos_score, 2.0);
    EXPECT_DOUBLE_EQ(fold.decay_ratio, 0.4);
  }
  EXPECT_EQ(summary.mean_is_score, 5.0);
  EXPECT_EQ(summary.mean_oos_score, 2.0);
  EXPECT_DOUBLE_EQ(summary.mean_decay_ratio, 0.4);
}

TEST(WalkForwardSplitTest, ComputeDecayRatioGuards) {
  EXPECT_EQ(WalkForwardSplit::ComputeDecayRatio(10.0, 5.0), 0.5);
  EXPECT_EQ(WalkForwardSplit::ComputeDecayRatio(10.0, -5.0), -0.5);
  EXPECT_EQ(WalkForwardSplit::ComputeDecayRatio(0.0, 5.0), 0.0);
  EXPECT_EQ(WalkForwardSplit::ComputeDecayRatio(-1.0, 5.0), 0.0);

  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double inf = std::numeric_limits<double>::infinity();
  const double max = std::numeric_limits<double>::max();
  const double denorm = std::numeric_limits<double>::denorm_min();

  EXPECT_EQ(WalkForwardSplit::ComputeDecayRatio(nan, 1.0), 0.0);
  EXPECT_EQ(WalkForwardSplit::ComputeDecayRatio(inf, 1.0), 0.0);
  EXPECT_EQ(WalkForwardSplit::ComputeDecayRatio(1.0, nan), 0.0);
  EXPECT_EQ(WalkForwardSplit::ComputeDecayRatio(1.0, inf), 0.0);
  EXPECT_EQ(WalkForwardSplit::ComputeDecayRatio(1.0, -inf), 0.0);
  EXPECT_EQ(WalkForwardSplit::ComputeDecayRatio(denorm, max), 0.0);

  for (double is_score : {nan, inf, -inf, 0.0, -1.0, 2.0}) {
    for (double oos_score : {nan, inf, -inf, 0.0, -1.0, 2.0, max}) {
      const double ratio = WalkForwardSplit::ComputeDecayRatio(
          is_score, oos_score);
      EXPECT_TRUE(std::isfinite(ratio));
    }
  }
}

}  // namespace
