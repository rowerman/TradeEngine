#pragma once

#include <cmath>
#include <cstddef>
#include <functional>
#include <limits>
#include <utility>
#include <vector>

#include "backtest/dataset.h"
#include "backtest/events.h"

namespace backtest {

// Half-open interval [start_ts_ns, end_ts_ns).
struct TimeWindow {
  TimestampNs start_ts_ns{0};  // inclusive
  TimestampNs end_ts_ns{0};    // exclusive

  bool Contains(TimestampNs ts_ns) const noexcept {
    return ts_ns >= start_ts_ns && ts_ns < end_ts_ns;
  }

  bool Overlaps(const TimeWindow& other) const noexcept {
    return start_ts_ns < end_ts_ns && other.start_ts_ns < other.end_ts_ns &&
           start_ts_ns < other.end_ts_ns && other.start_ts_ns < end_ts_ns;
  }
};

struct WalkForwardWindow {
  std::size_t fold_index{0};
  TimeWindow in_sample{};
  // Strictly disjoint from in_sample:
  // out_of_sample.start_ts_ns >= in_sample.end_ts_ns.
  TimeWindow out_of_sample{};
};

struct WalkForwardConfig {
  TimestampNs is_duration_ns{0};   // must be > 0
  TimestampNs oos_duration_ns{0};  // must be > 0
  // Step between consecutive folds. 0 defaults to oos_duration_ns for
  // non-overlapping OOS windows.
  TimestampNs step_ns{0};
  // Optional gap between in_sample.end_ts_ns and out_of_sample.start_ts_ns.
  TimestampNs embargo_ns{0};
  // false = rolling IS window, true = expanding/anchored IS starting at
  // dataset start.
  bool anchored{false};
};

struct FoldEvaluation {
  std::size_t fold_index{0};
  std::size_t best_param_index{0};
  double best_is_score{0.0};
  double oos_score{0.0};
  // oos_score / best_is_score when best_is_score > 0.0 and finite; otherwise
  // 0.0. Never NaN or infinity, even when the division overflows.
  double decay_ratio{0.0};
};

struct WalkForwardSummary {
  std::vector<FoldEvaluation> folds{};
  double mean_is_score{0.0};
  double mean_oos_score{0.0};
  // Mean over folds, or 0.0 when folds is empty.
  double mean_decay_ratio{0.0};
};

class WalkForwardSplit {
 public:
  // Generates half-open [start_ts_ns, end_ts_ns) walk-forward folds. Uses
  // strict overflow-checked uint64 arithmetic and never wraps. Returns an
  // empty vector when the config is invalid (zero durations, end <= start)
  // or the span cannot fit even one fold.
  static std::vector<WalkForwardWindow> GenerateWindows(
      TimestampNs start_ts_ns, TimestampNs end_ts_ns,
      const WalkForwardConfig& config);

  // Returns a new dataset containing only events with
  // window.Contains(event.ts_ns), preserving relative order and normalizing
  // Event::seq to 0..N-1.
  static ImmutableMarketDataset SliceByWindow(
      const ImmutableMarketDataset& dataset, const TimeWindow& window);

  // Returns oos_score / is_score when both inputs are finite and
  // is_score > 0.0; otherwise 0.0. Never returns NaN or infinity.
  static double ComputeDecayRatio(double is_score, double oos_score) noexcept;

  // Evaluates every generated fold. For each fold, the best parameter is
  // chosen by maximizing eval_fn(is_slice, param) over the in-sample slice
  // (non-finite scores are ignored; ties break to the smallest index). Only
  // the winning parameter is then evaluated on the out-of-sample slice, so
  // eval_fn never sees OOS data during IS selection.
  //
  // When dataset.LastTsNs() == UINT64_MAX the final event at UINT64_MAX is
  // excluded because the half-open end bound cannot represent UINT64_MAX + 1.
  // Folds with empty IS/OOS slices or with all-non-finite IS scores are
  // skipped and excluded from the summary means.
  template <typename Param, typename EvalFn>
  static WalkForwardSummary Evaluate(const ImmutableMarketDataset& dataset,
                                     const std::vector<Param>& params,
                                     const WalkForwardConfig& config,
                                     EvalFn&& eval_fn) {
    WalkForwardSummary summary;
    if (params.empty() || dataset.Empty()) {
      return summary;
    }

    constexpr TimestampNs kMaxTs =
        std::numeric_limits<TimestampNs>::max();
    const TimestampNs start_ts = dataset.FirstTsNs();
    const TimestampNs last_ts = dataset.LastTsNs();
    // Exclusive upper bound so the final event is included in the half-open
    // span; clamp at kMaxTs to avoid uint64 wraparound.
    const TimestampNs end_ts = last_ts == kMaxTs ? kMaxTs : last_ts + 1;

    const std::vector<WalkForwardWindow> windows =
        GenerateWindows(start_ts, end_ts, config);

    for (const WalkForwardWindow& window : windows) {
      ImmutableMarketDataset is_data =
          SliceByWindow(dataset, window.in_sample);
      if (is_data.Empty()) {
        continue;
      }
      ImmutableMarketDataset oos_data =
          SliceByWindow(dataset, window.out_of_sample);
      if (oos_data.Empty()) {
        continue;
      }

      std::size_t best_param_index = 0;
      double best_is_score = 0.0;
      bool found_finite = false;
      for (std::size_t i = 0; i < params.size(); ++i) {
        const double score = static_cast<double>(
            std::invoke(eval_fn, std::as_const(is_data), params[i]));
        if (!std::isfinite(score)) {
          continue;
        }
        if (!found_finite || score > best_is_score) {
          found_finite = true;
          best_is_score = score;
          best_param_index = i;
        }
      }
      if (!found_finite) {
        continue;
      }

      const double raw_oos_score = static_cast<double>(
          std::invoke(eval_fn, std::as_const(oos_data),
                      params[best_param_index]));
      const double oos_score =
          std::isfinite(raw_oos_score) ? raw_oos_score : 0.0;

      FoldEvaluation evaluation;
      evaluation.fold_index = window.fold_index;
      evaluation.best_param_index = best_param_index;
      evaluation.best_is_score = best_is_score;
      evaluation.oos_score = oos_score;
      evaluation.decay_ratio =
          ComputeDecayRatio(best_is_score, oos_score);
      summary.folds.push_back(evaluation);
    }

    if (!summary.folds.empty()) {
      // Sum each value already divided by the fold count so the accumulation
      // cannot overflow to infinity for large finite scores.
      const double count = static_cast<double>(summary.folds.size());
      double mean_is = 0.0;
      double mean_oos = 0.0;
      double mean_decay = 0.0;
      for (const FoldEvaluation& fold : summary.folds) {
        mean_is += fold.best_is_score / count;
        mean_oos += fold.oos_score / count;
        mean_decay += fold.decay_ratio / count;
      }
      summary.mean_is_score = mean_is;
      summary.mean_oos_score = mean_oos;
      summary.mean_decay_ratio = mean_decay;
    }

    return summary;
  }
};

}  // namespace backtest
