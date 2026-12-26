#include <gtest/gtest.h>

#include <atomic>
#include <bit>
#include <cstdint>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "backtest/parameter_sweep.h"
#include "backtest/portfolio.h"
#include "trading_common/fixed_point.h"
#include "trading_common/types.h"

namespace {

using backtest::Event;
using backtest::EventPayload;
using backtest::EventPriority;
using backtest::FeeConfig;
using backtest::ImmutableDatasetFeed;
using backtest::ImmutableMarketDataset;
using backtest::PortfolioConfig;
using backtest::PreOpenRollEvent;
using backtest::RejectReason;
using backtest::SettlementMode;
using backtest::SimPortfolio;
using backtest::SweepConfig;
using backtest::SweepEventRunner;
using backtest::SweepRunResult;
using backtest::SweepRunner;
using backtest::SweepTaskContext;
using backtest::TimestampNs;
using backtest::RunParameterSweep;
using backtest::RunPortfolioSweep;
using backtest::BarEvent;
using backtest::BookSnapshotEvent;
using backtest::TradeTickEvent;
using backtest::PostCloseEodEvent;
using backtest::FillEvent;
using backtest::OrderRequest;
using backtest::CancelRequest;
using backtest::OrderUpdateEvent;
using trading::Price;
using trading::Qty;
using trading::Side;
using trading::SymbolId;
using trading::ToFixedPrice;

constexpr std::uint64_t kGoldenGamma = 0x9E3779B97F4A7C15ULL;

std::uint64_t MixLocal(std::uint64_t state, std::uint64_t value) noexcept {
  state ^= value + kGoldenGamma + (state << 6) + (state >> 2);
  return state;
}

std::uint64_t SplitMixLocal(std::uint64_t& state) noexcept {
  state += kGoldenGamma;
  std::uint64_t z = state;
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}

Event MakeEvent(TimestampNs ts, EventPriority priority,
                EventPayload payload) {
  Event event;
  event.ts_ns = ts;
  event.priority = priority;
  event.payload = payload;
  return event;
}

ImmutableMarketDataset MakeDataset() {
  std::vector<Event> events;

  PreOpenRollEvent roll;
  roll.trading_day_key = 20240102;
  roll.ts_ns = 1'000;
  events.push_back(
      MakeEvent(roll.ts_ns, EventPriority::kPreOpenRoll, roll));

  TradeTickEvent tick1;
  tick1.symbol = 1;
  tick1.ts_ns = 2'000;
  tick1.price = ToFixedPrice(10.0);
  tick1.qty = 200;
  tick1.aggressor_side = Side::kBuy;
  events.push_back(
      MakeEvent(tick1.ts_ns, EventPriority::kMarketTick, tick1));

  BarEvent bar1;
  bar1.symbol = 1;
  bar1.ts_ns = 3'000;
  bar1.open = ToFixedPrice(10.0);
  bar1.high = ToFixedPrice(10.5);
  bar1.low = ToFixedPrice(9.9);
  bar1.close = ToFixedPrice(10.4);
  bar1.volume = 10'000;
  bar1.vwap = ToFixedPrice(10.2);
  bar1.limit_up = ToFixedPrice(11.0);
  bar1.limit_down = ToFixedPrice(9.0);
  events.push_back(
      MakeEvent(bar1.ts_ns, EventPriority::kMarketTick, bar1));

  TradeTickEvent tick2;
  tick2.symbol = 2;
  tick2.ts_ns = 5'000;
  tick2.price = ToFixedPrice(20.0);
  tick2.qty = 50;
  events.push_back(
      MakeEvent(tick2.ts_ns, EventPriority::kMarketTick, tick2));

  BarEvent bar2;
  bar2.symbol = 1;
  bar2.ts_ns = 6'000;
  bar2.open = ToFixedPrice(10.4);
  bar2.high = ToFixedPrice(10.9);
  bar2.low = ToFixedPrice(10.3);
  bar2.close = ToFixedPrice(10.8);
  bar2.volume = 12'000;
  bar2.vwap = ToFixedPrice(10.6);
  events.push_back(
      MakeEvent(bar2.ts_ns, EventPriority::kMarketTick, bar2));

  PostCloseEodEvent eod;
  eod.trading_day_key = 20240102;
  eod.ts_ns = 9'000;
  events.push_back(
      MakeEvent(eod.ts_ns, EventPriority::kPostCloseEod, eod));

  return ImmutableMarketDataset(std::move(events));
}

struct SweepParam {
  Qty qty{0};
  Price price{0};
  Price cash{0};
  std::int64_t commission_ppm{0};
  bool alternate_mode{false};
};

struct SweepMetric {
  std::size_t param_index{0};
  std::uint64_t seed{0};
  std::size_t events_processed{0};
  Price final_equity{0};
  std::uint64_t checksum{0};
  double rng_sample{0.0};
  bool address_ok{false};
  bool on_caller_thread{false};
  bool invariants_ok{false};
};

struct ProbeResult {
  std::size_t param_index{0};
  int value{0};
  bool on_caller_thread{false};
};

struct ActiveGuard {
  std::atomic<int>& active;
  explicit ActiveGuard(std::atomic<int>& counter) : active(counter) {
    active.fetch_add(1, std::memory_order_relaxed);
  }
  ~ActiveGuard() { active.fetch_sub(1, std::memory_order_relaxed); }
  ActiveGuard(const ActiveGuard&) = delete;
  ActiveGuard& operator=(const ActiveGuard&) = delete;
};

std::vector<SweepParam> MakeParams(std::size_t count) {
  std::vector<SweepParam> params;
  params.reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    SweepParam p;
    p.qty = 100 + static_cast<Qty>(i) * 10;
    p.price = ToFixedPrice(10.0 + static_cast<double>(i) * 0.05);
    p.cash = ToFixedPrice(50'000.0 + static_cast<double>(i) * 1'000.0);
    p.commission_ppm = 100 + static_cast<std::int64_t>(i) * 25;
    p.alternate_mode = (i % 2) == 1;
    params.push_back(p);
  }
  return params;
}

std::vector<PortfolioConfig> MakePortfolioConfigs(std::size_t count) {
  std::vector<PortfolioConfig> configs;
  configs.reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    PortfolioConfig pc;
    pc.initial_cash =
        ToFixedPrice(50'000.0 + static_cast<double>(i) * 1'000.0);
    pc.settlement_mode = (i % 2 == 0) ? SettlementMode::kTPlus1
                                       : SettlementMode::kTPlus0;
    pc.allow_short = (i % 3 == 0);
    pc.fee_config.commission_ppm =
        100 + static_cast<std::int64_t>(i) * 10;
    configs.push_back(pc);
  }
  return configs;
}

SweepMetric RunCustomTask(const SweepTaskContext& ctx,
                          const SweepParam& param,
                          const ImmutableMarketDataset& dataset,
                          std::thread::id caller_id) {
  SweepMetric metric;
  metric.param_index = ctx.param_index;
  metric.seed = ctx.seed;
  metric.address_ok = (&ctx.dataset == &dataset);
  metric.on_caller_thread = (std::this_thread::get_id() == caller_id);

  PortfolioConfig pc;
  pc.initial_cash = param.cash;
  pc.settlement_mode = ((ctx.param_index % 2) == 0)
                           ? SettlementMode::kTPlus1
                           : SettlementMode::kTPlus0;
  pc.allow_short = (ctx.param_index % 3) == 0;
  pc.fee_config.commission_ppm = param.commission_ppm;
  SimPortfolio portfolio(pc);

  ImmutableDatasetFeed feed(ctx.dataset);
  std::uint64_t rng = ctx.seed;
  Event event{};
  while (feed.Next(&event)) {
    ++metric.events_processed;
    metric.checksum = MixLocal(
        metric.checksum, static_cast<std::uint64_t>(event.ts_ns));
    metric.checksum = MixLocal(metric.checksum, event.seq);
    metric.checksum =
        MixLocal(metric.checksum,
                 static_cast<std::uint64_t>(event.priority));
    (void)SplitMixLocal(rng);

    if (std::holds_alternative<PreOpenRollEvent>(event.payload)) {
      portfolio.OnPreOpenRoll();
    }
    if (const auto* bar = std::get_if<BarEvent>(&event.payload)) {
      portfolio.UpdateMarkPrice(bar->symbol, bar->close);
    }
    if (const auto* tick =
            std::get_if<TradeTickEvent>(&event.payload);
        tick != nullptr && tick->symbol == 1) {
      const auto order_id = static_cast<trading::OrderId>(
          ctx.param_index * 1000 + metric.events_processed);
      if (portfolio.ReserveForOrder(order_id, tick->symbol, Side::kBuy,
                                    tick->price,
                                    param.qty) == RejectReason::kNone) {
        portfolio.ApplyFill(order_id, tick->price, param.qty);
      }
    }
  }

  metric.rng_sample = static_cast<double>(rng >> 11) *
                      (1.0 / 9007199254740992.0);
  metric.final_equity = portfolio.TotalEquity();
  metric.checksum = MixLocal(
      metric.checksum, static_cast<std::uint64_t>(metric.final_equity));
  metric.checksum = MixLocal(metric.checksum, ctx.seed);
  metric.invariants_ok = portfolio.CheckInvariants();
  return metric;
}

TEST(ParameterSweepTest, DeriveSweepSeedDistinctAndDeterministic) {
  std::set<std::uint64_t> seeds;
  for (std::size_t i = 0; i < 24; ++i) {
    const std::uint64_t seed_a = backtest::DeriveSweepSeed(0x12345678ULL, i);
    const std::uint64_t seed_b = backtest::DeriveSweepSeed(0x12345678ULL, i);
    EXPECT_EQ(seed_a, seed_b);
    EXPECT_TRUE(seeds.insert(seed_a).second)
        << "duplicate seed at index " << i;
    const std::uint64_t other_base =
        backtest::DeriveSweepSeed(0x87654321ULL, i);
    EXPECT_NE(seed_a, other_base);
  }
  EXPECT_EQ(seeds.size(), 24U);
}

TEST(ParameterSweepTest, ParallelMatchesSerialBitForBit) {
  const ImmutableMarketDataset dataset = MakeDataset();
  const std::vector<SweepParam> params = MakeParams(24);
  const std::thread::id caller_id = std::this_thread::get_id();

  auto runner = [&dataset, caller_id](const SweepTaskContext& ctx,
                                      const SweepParam& param) {
    return RunCustomTask(ctx, param, dataset, caller_id);
  };

  SweepConfig serial_cfg;
  serial_cfg.num_threads = 1;
  serial_cfg.base_seed = 0xABCDEF0123456789ULL;

  SweepConfig parallel_cfg;
  parallel_cfg.num_threads = 4;
  parallel_cfg.base_seed = serial_cfg.base_seed;

  const auto serial = RunParameterSweep<SweepParam, SweepMetric>(
      dataset, params, serial_cfg, runner);
  const auto parallel = RunParameterSweep<SweepParam, SweepMetric>(
      dataset, params, parallel_cfg, runner);

  ASSERT_EQ(serial.size(), 24U);
  ASSERT_EQ(parallel.size(), 24U);

  for (std::size_t i = 0; i < 24; ++i) {
    const SweepMetric& s = serial[i];
    const SweepMetric& p = parallel[i];
    EXPECT_EQ(p.param_index, i);
    EXPECT_EQ(p.param_index, s.param_index);
    EXPECT_EQ(p.seed, s.seed);
    EXPECT_EQ(p.seed,
              backtest::DeriveSweepSeed(serial_cfg.base_seed, i));
    EXPECT_TRUE(p.address_ok);
    EXPECT_TRUE(s.address_ok);
    EXPECT_TRUE(p.invariants_ok);
    EXPECT_EQ(p.events_processed, s.events_processed);
    EXPECT_EQ(p.events_processed, dataset.Size());
    EXPECT_EQ(p.final_equity, s.final_equity);
    EXPECT_EQ(p.checksum, s.checksum);
    EXPECT_EQ(std::bit_cast<std::uint64_t>(p.rng_sample),
              std::bit_cast<std::uint64_t>(s.rng_sample));
  }
  // Serial path executes inline on the calling thread.
  for (const SweepMetric& s : serial) {
    EXPECT_TRUE(s.on_caller_thread);
  }
}

TEST(ParameterSweepTest, EmptyParamsReturnsEmpty) {
  const ImmutableMarketDataset dataset = MakeDataset();
  SweepConfig cfg;
  cfg.num_threads = 4;

  int calls = 0;
  const auto results = RunParameterSweep<int, int>(
      dataset, std::vector<int>{}, cfg,
      [&calls](const SweepTaskContext&, const int& value) {
        ++calls;
        return value * 2;
      });
  EXPECT_TRUE(results.empty());
  EXPECT_EQ(calls, 0);

  const SweepEventRunner event_runner = nullptr;
  const auto portfolio_results = RunPortfolioSweep(
      dataset, std::vector<PortfolioConfig>{}, cfg, event_runner);
  EXPECT_TRUE(portfolio_results.empty());
}

TEST(ParameterSweepTest, ZeroThreadsFallsBackToSerialAndKeepsOrder) {
  const ImmutableMarketDataset dataset = MakeDataset();
  const std::vector<int> params{3, 1, 4, 1, 5, 9};
  const std::thread::id caller_id = std::this_thread::get_id();

  SweepConfig cfg;
  cfg.num_threads = 0;
  cfg.base_seed = 42;

  auto runner = [caller_id](const SweepTaskContext& ctx,
                            const int& value) {
    ProbeResult result;
    result.param_index = ctx.param_index;
    result.value = value;
    result.on_caller_thread =
        (std::this_thread::get_id() == caller_id);
    return result;
  };

  const auto results = RunParameterSweep<int, ProbeResult>(
      dataset, params, cfg, runner);
  ASSERT_EQ(results.size(), params.size());
  for (std::size_t i = 0; i < params.size(); ++i) {
    EXPECT_EQ(results[i].param_index, i);
    EXPECT_EQ(results[i].value, params[i]);
    EXPECT_TRUE(results[i].on_caller_thread);
  }
}

TEST(ParameterSweepTest, SingleParamRunsWithoutSpawningThreads) {
  const ImmutableMarketDataset dataset = MakeDataset();
  const std::vector<int> params{7};
  const std::thread::id caller_id = std::this_thread::get_id();

  SweepConfig cfg;
  cfg.num_threads = 4;
  cfg.base_seed = 0;

  const auto results = RunParameterSweep<int, ProbeResult>(
      dataset, params, cfg,
      [caller_id](const SweepTaskContext& ctx, const int& value) {
        ProbeResult result;
        result.param_index = ctx.param_index;
        result.value = value;
        result.on_caller_thread =
            (std::this_thread::get_id() == caller_id);
        return result;
      });
  ASSERT_EQ(results.size(), 1U);
  EXPECT_EQ(results[0].param_index, 0U);
  EXPECT_EQ(results[0].value, 7);
  EXPECT_TRUE(results[0].on_caller_thread);
}

TEST(ParameterSweepTest, WorkerExceptionPropagatesAfterJoin) {
  const ImmutableMarketDataset dataset = MakeDataset();
  std::vector<int> params;
  for (int i = 0; i < 16; ++i) {
    params.push_back(i);
  }
  SweepConfig cfg;
  cfg.num_threads = 4;
  cfg.base_seed = 7;

  std::atomic<int> active{0};
  bool threw = false;
  std::string message;
  try {
    (void)RunParameterSweep<int, int>(
        dataset, params, cfg, [&active](const SweepTaskContext&,
                                        const int& value) -> int {
          ActiveGuard guard(active);
          if (value == 5) {
            throw std::runtime_error("sweep boom");
          }
          // Deterministic work so other workers are active alongside the
          // throwing one.
          std::uint64_t acc = static_cast<std::uint64_t>(value);
          for (int i = 0; i < 1000; ++i) {
            acc = MixLocal(acc, static_cast<std::uint64_t>(i));
          }
          return static_cast<int>(acc & 0xFF);
        });
  } catch (const std::runtime_error& error) {
    threw = true;
    message = error.what();
  }

  EXPECT_TRUE(threw);
  EXPECT_EQ(message, "sweep boom");
  EXPECT_EQ(active.load(), 0);

  // Sweep remains usable after a failed run.
  const auto results = RunParameterSweep<int, int>(
      dataset, std::vector<int>{1, 2}, cfg,
      [](const SweepTaskContext&, const int& value) { return value; });
  ASSERT_EQ(results.size(), 2U);
  EXPECT_EQ(results[0], 1);
  EXPECT_EQ(results[1], 2);
}

TEST(ParameterSweepTest, PortfolioSweepMatchesSerialBitForBit) {
  const ImmutableMarketDataset dataset = MakeDataset();
  const std::vector<PortfolioConfig> configs =
      MakePortfolioConfigs(24);

  std::atomic<int> address_mismatches{0};
  std::atomic<int> invariant_failures{0};

  const SweepEventRunner event_runner =
      [&dataset, &address_mismatches, &invariant_failures](
          const SweepTaskContext& ctx, const PortfolioConfig& pc,
          const Event& event, SimPortfolio* portfolio) {
        if (&ctx.dataset != &dataset) {
          address_mismatches.fetch_add(1, std::memory_order_relaxed);
        }
        if (std::holds_alternative<PreOpenRollEvent>(event.payload)) {
          portfolio->OnPreOpenRoll();
        }
        if (const auto* bar = std::get_if<BarEvent>(&event.payload)) {
          portfolio->UpdateMarkPrice(bar->symbol, bar->close);
          const Qty qty =
              100 + static_cast<Qty>(ctx.param_index) * 5;
          const auto order_id = static_cast<trading::OrderId>(
              ctx.param_index * 100 + event.seq + 1);
          if (event.seq == 2) {
            if (portfolio->ReserveForOrder(order_id, bar->symbol,
                                           Side::kBuy, bar->close,
                                           qty) == RejectReason::kNone) {
              portfolio->ApplyFill(order_id, bar->close, qty);
            }
          } else if (event.seq == 4) {
            const Qty sellable =
                portfolio->SellableQty(bar->symbol);
            const bool can_sell =
                (ctx.seed & 1ULL) == 0 ||
                pc.settlement_mode == SettlementMode::kTPlus0;
            if (can_sell && sellable > 0) {
              const Qty sell_qty = sellable / 2;
              if (sell_qty > 0 &&
                  portfolio->ReserveForOrder(
                      order_id, bar->symbol, Side::kSell,
                      bar->close,
                      sell_qty) == RejectReason::kNone) {
                portfolio->ApplyFill(order_id, bar->close, sell_qty);
              }
            }
          }
        }
        if (!portfolio->CheckInvariants()) {
          invariant_failures.fetch_add(1, std::memory_order_relaxed);
        }
      };

  SweepConfig serial_cfg;
  serial_cfg.num_threads = 1;
  serial_cfg.base_seed = 0x5EED5EEDULL;

  SweepConfig parallel_cfg;
  parallel_cfg.num_threads = 4;
  parallel_cfg.base_seed = serial_cfg.base_seed;

  const auto serial = RunPortfolioSweep(
      dataset, configs, serial_cfg, event_runner);
  const auto parallel = RunPortfolioSweep(
      dataset, configs, parallel_cfg, event_runner);

  ASSERT_EQ(serial.size(), 24U);
  ASSERT_EQ(parallel.size(), 24U);
  EXPECT_EQ(address_mismatches.load(), 0);
  EXPECT_EQ(invariant_failures.load(), 0);

  for (std::size_t i = 0; i < 24; ++i) {
    const SweepRunResult& s = serial[i];
    const SweepRunResult& p = parallel[i];
    EXPECT_EQ(p.param_index, i);
    EXPECT_EQ(p.param_index, s.param_index);
    EXPECT_EQ(p.seed, s.seed);
    EXPECT_EQ(p.seed,
              backtest::DeriveSweepSeed(serial_cfg.base_seed, i));
    EXPECT_EQ(p.events_processed, s.events_processed);
    EXPECT_EQ(p.events_processed, dataset.Size());
    EXPECT_EQ(p.final_equity, s.final_equity);
    EXPECT_EQ(p.checksum, s.checksum);
  }
}

TEST(ParameterSweepTest, SingleShotPortfolioRunnerMatchesSerial) {
  const ImmutableMarketDataset dataset = MakeDataset();
  const std::vector<PortfolioConfig> configs =
      MakePortfolioConfigs(8);

  std::atomic<int> address_mismatches{0};
  const SweepRunner runner =
      [&dataset, &address_mismatches](
          const SweepTaskContext& ctx, const PortfolioConfig&,
          SimPortfolio* portfolio) {
        if (&ctx.dataset != &dataset) {
          address_mismatches.fetch_add(1, std::memory_order_relaxed);
        }
        const Qty qty =
            50 + static_cast<Qty>(ctx.param_index) * 10;
        const Price px = ToFixedPrice(10.0);
        const auto order_id = static_cast<trading::OrderId>(
            ctx.param_index + 1);
        if (portfolio->ReserveForOrder(order_id, 1, Side::kBuy, px,
                                       qty) == RejectReason::kNone) {
          portfolio->ApplyFill(order_id, px, qty);
        }
        portfolio->UpdateMarkPrice(1, px + ToFixedPrice(0.5));
      };

  SweepConfig serial_cfg;
  serial_cfg.num_threads = 1;
  serial_cfg.base_seed = 99;

  SweepConfig parallel_cfg;
  parallel_cfg.num_threads = 4;
  parallel_cfg.base_seed = serial_cfg.base_seed;

  const auto serial = RunPortfolioSweep(
      dataset, configs, serial_cfg, runner);
  const auto parallel = RunPortfolioSweep(
      dataset, configs, parallel_cfg, runner);

  ASSERT_EQ(serial.size(), 8U);
  ASSERT_EQ(parallel.size(), 8U);
  EXPECT_EQ(address_mismatches.load(), 0);
  for (std::size_t i = 0; i < 8U; ++i) {
    EXPECT_EQ(parallel[i].param_index, i);
    EXPECT_EQ(parallel[i].param_index, serial[i].param_index);
    EXPECT_EQ(parallel[i].seed, serial[i].seed);
    EXPECT_EQ(parallel[i].events_processed,
              serial[i].events_processed);
    EXPECT_EQ(parallel[i].events_processed, dataset.Size());
    EXPECT_EQ(parallel[i].final_equity, serial[i].final_equity);
    EXPECT_EQ(parallel[i].checksum, serial[i].checksum);
  }
}

}  // namespace
