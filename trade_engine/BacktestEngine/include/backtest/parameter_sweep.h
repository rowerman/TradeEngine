#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include "backtest/dataset.h"
#include "backtest/portfolio.h"
#include "trading_common/types.h"

namespace backtest {

struct SweepConfig {
  // Worker count; 0 is treated as 1 (single-threaded serial on caller).
  std::size_t num_threads{1};
  // Base seed; each task derives its own deterministic seed from
  // (base_seed, param_index).
  std::uint64_t base_seed{0};
};

// Worker-local task context passed to a sweep runner. No field is shared
// mutable state; every worker receives its own context. The dataset is shared
// read-only zero-copy by reference.
struct SweepTaskContext {
  std::size_t param_index{0};
  std::uint64_t seed{0};
  const ImmutableMarketDataset& dataset;
};

// Deterministic SplitMix64-based seed derivation keyed by base seed and
// parameter index. Distinct for adjacent indices and identical across runs.
std::uint64_t DeriveSweepSeed(std::uint64_t base_seed,
                              std::size_t param_index) noexcept;

// Executes runner(ctx, params[i]) for every parameter set and returns results
// strictly ordered by param_index (results[i] corresponds to params[i]).
//
// - Serial path when num_threads <= 1 or params.size() <= 1: runs inline on
//   the calling thread in index order.
// - Parallel path: spawns min(num_threads, params.size()) workers total
//   (including the calling thread). Workers claim indices via an atomic
//   fetch_add and each writes only its own disjoint result slot.
// - Exception safety: the first exception is captured under a mutex, all
//   workers are joined, then the exception is rethrown on the calling thread.
template <typename Param, typename Result, typename RunnerFn>
std::vector<Result> RunParameterSweep(const ImmutableMarketDataset& dataset,
                                      const std::vector<Param>& params,
                                      const SweepConfig& config,
                                      RunnerFn&& runner) {
  const std::size_t count = params.size();
  if (count == 0) {
    return {};
  }

  auto invoke_task = [&](std::size_t idx) -> Result {
    const SweepTaskContext ctx{
        idx,
        DeriveSweepSeed(config.base_seed, idx),
        dataset,
    };
    return std::invoke(runner, ctx, params[idx]);
  };

  if (config.num_threads <= 1 || count <= 1) {
    std::vector<Result> results;
    results.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
      results.push_back(invoke_task(i));
    }
    return results;
  }

  const std::size_t worker_count = std::min(config.num_threads, count);
  std::vector<std::optional<Result>> slots(count);
  std::atomic<std::size_t> next_index{0};
  std::atomic<bool> failed{false};
  std::mutex error_mutex;
  std::exception_ptr first_error;

  auto worker = [&]() {
    for (;;) {
      if (failed.load(std::memory_order_relaxed)) {
        return;
      }
      const std::size_t idx =
          next_index.fetch_add(1, std::memory_order_relaxed);
      if (idx >= count) {
        return;
      }
      try {
        slots[idx].emplace(invoke_task(idx));
      } catch (...) {
        {
          std::lock_guard<std::mutex> lock(error_mutex);
          if (!first_error) {
            first_error = std::current_exception();
          }
        }
        failed.store(true, std::memory_order_relaxed);
        return;
      }
    }
  };

  std::vector<std::jthread> workers;
  workers.reserve(worker_count - 1);
  try {
    for (std::size_t t = 0; t + 1 < worker_count; ++t) {
      workers.emplace_back(worker);
    }
  } catch (...) {
    // Signal already-started workers to exit promptly before unwinding;
    // jthread destruction joins them.
    failed.store(true, std::memory_order_relaxed);
    throw;
  }
  worker();
  for (auto& thread : workers) {
    thread.join();
  }

  if (first_error) {
    std::rethrow_exception(first_error);
  }

  std::vector<Result> results;
  results.reserve(count);
  for (auto& slot : slots) {
    results.push_back(std::move(*slot));
  }
  return results;
}

struct SweepRunResult {
  std::size_t param_index{0};
  std::uint64_t seed{0};
  std::size_t events_processed{0};
  trading::Price final_equity{0};
  // Deterministic digest covering the event stream, seed, and final equity.
  std::uint64_t checksum{0};
};

// Single-shot runner invoked once per task with a fresh SimPortfolio.
using SweepRunner = std::function<void(const SweepTaskContext&,
                                       const PortfolioConfig&, SimPortfolio*)>;

// Event-driven runner invoked for every event consumed from an independent
// ImmutableDatasetFeed cursor.
using SweepEventRunner = std::function<void(const SweepTaskContext&,
                                            const PortfolioConfig&,
                                            const Event&, SimPortfolio*)>;

// Runs a vector of PortfolioConfig over a shared dataset, creating an isolated
// SimPortfolio and ImmutableDatasetFeed per task. Results are strictly ordered
// by param_index and deterministic for a given (base_seed, config set).
std::vector<SweepRunResult> RunPortfolioSweep(
    const ImmutableMarketDataset& dataset,
    const std::vector<PortfolioConfig>& configs,
    const SweepConfig& config, const SweepEventRunner& runner);

// Single-shot variant: invokes runner once with an isolated SimPortfolio and
// accounts the dataset event stream through an ImmutableDatasetFeed.
std::vector<SweepRunResult> RunPortfolioSweep(
    const ImmutableMarketDataset& dataset,
    const std::vector<PortfolioConfig>& configs,
    const SweepConfig& config, const SweepRunner& runner);

}  // namespace backtest
