#include "backtest/walk_forward.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <span>
#include <utility>
#include <vector>

namespace backtest {
namespace {

bool CheckedAdd(TimestampNs lhs, TimestampNs rhs,
                TimestampNs* out) noexcept {
  if (lhs > std::numeric_limits<TimestampNs>::max() - rhs) {
    return false;
  }
  *out = lhs + rhs;
  return true;
}

}  // namespace

std::vector<WalkForwardWindow> WalkForwardSplit::GenerateWindows(
    TimestampNs start_ts_ns, TimestampNs end_ts_ns,
    const WalkForwardConfig& config) {
  std::vector<WalkForwardWindow> windows;
  const TimestampNs is_duration = config.is_duration_ns;
  const TimestampNs oos_duration = config.oos_duration_ns;
  if (is_duration == 0 || oos_duration == 0 ||
      end_ts_ns <= start_ts_ns) {
    return windows;
  }

  const TimestampNs step =
      config.step_ns == 0 ? oos_duration : config.step_ns;

  TimestampNs in_start = start_ts_ns;
  TimestampNs in_end = 0;
  if (!CheckedAdd(start_ts_ns, is_duration, &in_end)) {
    return windows;
  }

  std::size_t fold_index = 0;
  while (true) {
    TimestampNs oos_start = 0;
    if (!CheckedAdd(in_end, config.embargo_ns, &oos_start)) {
      break;
    }
    TimestampNs oos_end = 0;
    if (!CheckedAdd(oos_start, oos_duration, &oos_end)) {
      break;
    }
    if (oos_end > end_ts_ns) {
      break;
    }

    WalkForwardWindow window;
    window.fold_index = fold_index;
    window.in_sample.start_ts_ns = in_start;
    window.in_sample.end_ts_ns = in_end;
    window.out_of_sample.start_ts_ns = oos_start;
    window.out_of_sample.end_ts_ns = oos_end;
    windows.push_back(window);

    ++fold_index;

    TimestampNs next_in_end = 0;
    if (!CheckedAdd(in_end, step, &next_in_end)) {
      break;
    }
    TimestampNs next_in_start = in_start;
    if (!config.anchored) {
      if (!CheckedAdd(in_start, step, &next_in_start)) {
        break;
      }
    }
    in_start = next_in_start;
    in_end = next_in_end;
  }

  return windows;
}

ImmutableMarketDataset WalkForwardSplit::SliceByWindow(
    const ImmutableMarketDataset& dataset, const TimeWindow& window) {
  const std::span<const Event> all = dataset.Events();
  const auto by_ts = [](const Event& event, TimestampNs ts) {
    return event.ts_ns < ts;
  };
  const auto first =
      std::lower_bound(all.begin(), all.end(), window.start_ts_ns, by_ts);
  const auto last =
      std::lower_bound(first, all.end(), window.end_ts_ns, by_ts);
  std::vector<Event> events;
  events.reserve(static_cast<std::size_t>(last - first));
  events.insert(events.end(), first, last);
  return ImmutableMarketDataset(std::move(events));
}

double WalkForwardSplit::ComputeDecayRatio(double is_score,
                                           double oos_score) noexcept {
  if (!std::isfinite(is_score) || !std::isfinite(oos_score) ||
      is_score <= 0.0) {
    return 0.0;
  }
  const double ratio = oos_score / is_score;
  return std::isfinite(ratio) ? ratio : 0.0;
}

}  // namespace backtest
