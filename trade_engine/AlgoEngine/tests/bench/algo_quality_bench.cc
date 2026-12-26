#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <random>
#include <vector>

#include "algo/algo_engine.h"
#include "algo/execution_metrics.h"
#include "algo/executors/iceberg_executor.h"
#include "algo/executors/pov_executor.h"
#include "algo/executors/sniper_executor.h"
#include "algo/executors/twap_executor.h"
#include "algo/executors/vwap_executor.h"

namespace {

using namespace algo;

constexpr int kSteps = 240;
constexpr TimestampMs kStepMs = 1'000;
constexpr TimestampMs kSessionMs = static_cast<TimestampMs>(kSteps) * kStepMs;
constexpr std::uint64_t kBaseSeed = 0xF4B20A11CEULL;
constexpr std::uint64_t kGolden = 0x9E3779B97F4A7C15ULL;
constexpr SymbolId kSymbol = 600'000;
constexpr AccountId kAccount = 42;
constexpr Qty kLot = 100;
constexpr Price kTick = kPriceTick;
constexpr Qty kParentQty = 20'000;
constexpr Price kStartBid = 100'000;
constexpr Price kLimitUp = 110'000;
constexpr Price kLimitDown = 90'000;
constexpr Price kReferencePrice = 100'050;
constexpr Qty kPovCompareParentQty = 60'000;
constexpr double kPovCompareRate = 0.2;
constexpr double kVwapCatchupRate = 0.25;

enum class Regime : std::uint8_t { kChoppy, kUptrend, kDowntrend };

constexpr std::array<Regime, 3> kRegimes = {
    Regime::kChoppy, Regime::kUptrend, Regime::kDowntrend};
constexpr std::array<AlgoType, 5> kAlgos = {
    AlgoType::kTwap, AlgoType::kVwap, AlgoType::kPov, AlgoType::kIceberg,
    AlgoType::kSniperSweep};

const char* RegimeName(Regime regime) {
  switch (regime) {
    case Regime::kChoppy:
      return "Choppy";
    case Regime::kUptrend:
      return "Uptrend";
    case Regime::kDowntrend:
      return "Downtrend";
  }
  return "Unknown";
}

const char* AlgoName(AlgoType algo) {
  switch (algo) {
    case AlgoType::kTwap:
      return "TWAP";
    case AlgoType::kVwap:
      return "VWAP";
    case AlgoType::kPov:
      return "POV";
    case AlgoType::kIceberg:
      return "Iceberg";
    case AlgoType::kSniperSweep:
      return "Sniper";
  }
  return "Unknown";
}

struct MarketStep {
  Price best_bid{0};
  Price best_ask{0};
  Qty bid_qty{0};
  Qty ask_qty{0};
  Price trade_price{0};
  Qty trade_qty{0};
  Qty cum_volume{0};
};

std::vector<MarketStep> BuildMarketPath(Regime regime) {
  const std::uint64_t seed =
      kBaseSeed ^ (static_cast<std::uint64_t>(regime) + 1) * kGolden;
  std::mt19937_64 rng(seed);
  std::uniform_int_distribution<int> noise(-80, 80);
  std::uniform_int_distribution<int> depth_lots(5, 40);
  std::uniform_int_distribution<int> trade_lots(1, 9);
  std::bernoulli_distribution at_ask(0.5);
  constexpr double kPi = 3.14159265358979323846;
  const VwapCurve volume_curve = VwapCurve::DefaultUShapeCurve();

  std::vector<MarketStep> path;
  path.reserve(kSteps);
  Qty cum_volume = 0;
  for (int t = 0; t < kSteps; ++t) {
    Price raw = kStartBid;
    if (regime == Regime::kChoppy) {
      raw += static_cast<Price>(std::llround(
          1'200.0 * std::sin(2.0 * kPi * static_cast<double>(t) / 40.0)));
    } else if (regime == Regime::kUptrend) {
      raw += static_cast<Price>(t) * 12;
    } else {
      raw -= static_cast<Price>(t) * 12;
    }
    raw += static_cast<Price>(noise(rng));
    const Price bid = ((raw + kTick / 2) / kTick) * kTick;
    MarketStep step;
    step.best_bid = bid;
    step.best_ask = bid + kTick;
    step.bid_qty = static_cast<Qty>(depth_lots(rng)) * kLot;
    step.ask_qty = static_cast<Qty>(depth_lots(rng)) * kLot;
    step.trade_price = at_ask(rng) ? step.best_ask : step.best_bid;
    // U-shaped intraday volume: scale the uniform draw by the local curve
    // density relative to a flat distribution (mean density multiplier = 1).
    const double start_weight =
        volume_curve.WeightFractionBetween(
            static_cast<double>(t) / static_cast<double>(kSteps),
            static_cast<double>(t + 1) / static_cast<double>(kSteps));
    const double intensity = start_weight * static_cast<double>(kSteps);
    const int base_lots = trade_lots(rng);
    const int scaled_lots = std::max(
        1, static_cast<int>(std::llround(
               static_cast<double>(base_lots) * intensity)));
    step.trade_qty = static_cast<Qty>(scaled_lots) * kLot;
    cum_volume += step.trade_qty;
    step.cum_volume = cum_volume;
    path.push_back(step);
  }
  return path;
}

struct BenchSender : IOrderSender {
  std::size_t orders_sent{0};
  Qty qty_sent{0};

  bool SendNewOrder(const ChildOrderRequest& req) override {
    ++orders_sent;
    qty_sent += req.qty;
    return true;
  }
  bool SendCancelOrder(const CancelChildRequest&) override { return true; }
  bool IsConnected() const noexcept override { return true; }
};

struct BenchMarketData : IMarketDataView {
  MarketStep step{};
  Qty cum_exog_volume{0};
  Qty self_volume{0};
  Qty recorded_self_qty{0};
  std::size_t own_fill_calls{0};
  bool exclude_self{true};

  void LoadStep(const MarketStep& next) noexcept {
    step = next;
    cum_exog_volume = next.cum_volume;
  }

  bool GetSnapshot(SymbolId, MarketSnapshot& out) const noexcept override {
    out = {};
    out.best_bid = step.best_bid;
    out.best_ask = step.best_ask;
    out.bid_qty = step.bid_qty;
    out.ask_qty = step.ask_qty;
    out.limit_up_price = kLimitUp;
    out.limit_down_price = kLimitDown;
    out.reference_price = kReferencePrice;
    out.cum_market_volume = cum_exog_volume + self_volume;
    out.cum_other_volume =
        exclude_self ? cum_exog_volume : (cum_exog_volume + self_volume);
    out.valid = true;
    return true;
  }

  void RecordOwnFill(SymbolId, Qty fill_qty) noexcept override {
    ++own_fill_calls;
    recorded_self_qty += fill_qty;
    self_volume += fill_qty;
  }
};

struct BenchClock : IClock {
  TimestampMs now_ms{0};
  TimestampMs NowMs() const noexcept override { return now_ms; }
};

struct SimConfig {
  Regime regime{Regime::kChoppy};
  AlgoType algo{AlgoType::kTwap};
  Qty total_qty{kParentQty};
  double pov_rate{0.1};
  bool exclude_self{true};
};

struct RunResult {
  Regime regime{Regime::kChoppy};
  AlgoType algo{AlgoType::kTwap};
  TcaSnapshot tca{};
  Qty ordered_qty{0};
  Qty filled_qty{0};
  Qty exog_market_volume{0};
  Qty recorded_self_qty{0};
  Qty parent_filled_qty{0};
  std::size_t own_fill_calls{0};
  std::size_t events_processed{0};
  std::size_t report_failures{0};
  double ns_per_event{0.0};
  bool invariants_ok{true};
};

struct SimPass {
  bool setup_ok{false};
  bool invariants_ok{false};
  TcaSnapshot tca{};
  Qty ordered_qty{0};
  Qty exog_market_volume{0};
  Qty recorded_self_qty{0};
  Qty parent_filled_qty{0};
  std::size_t own_fill_calls{0};
  std::size_t events_processed{0};
  std::size_t report_failures{0};
  std::uint64_t elapsed_ns{0};
};

SimPass ExecutePass(const SimConfig& cfg,
                    const std::vector<MarketStep>& path) {
  SimPass pass;
  BenchSender sender;
  BenchMarketData market;
  market.exclude_self = cfg.exclude_self;
  BenchClock clock;
  AlgoEngine engine(sender, market, clock);
  constexpr ParentOrderId kParent = 1;

  ParentSubmitRequest req;
  req.parent_id = kParent;
  req.symbol_id = kSymbol;
  req.account_id = kAccount;
  req.algo_type = cfg.algo;
  req.side = Side::kBuy;
  req.total_qty = cfg.total_qty;
  req.lot_size = kLot;
  req.limit_price = 0;
  req.tick_size = kTick;
  req.participation_rate =
      cfg.algo == AlgoType::kPov ? cfg.pov_rate : 0.0;
  req.start_ts_ms = 0;
  req.end_ts_ms = kSessionMs;
  if (engine.SubmitParent(req).status != SubmitStatus::kAccepted) {
    return pass;
  }
  const ParentOrder* initial_parent = engine.FindParent(kParent);
  if (initial_parent == nullptr) {
    return pass;
  }

  ParentOrderParams params;
  params.parent_id = initial_parent->parent_id;
  params.symbol_id = initial_parent->symbol_id;
  params.account_id = initial_parent->account_id;
  params.algo_type = initial_parent->algo_type;
  params.side = initial_parent->side;
  params.total_qty = initial_parent->total_qty;
  params.lot_size = initial_parent->lot_size;
  params.limit_price = initial_parent->limit_price;
  params.tick_size = initial_parent->tick_size;
  params.start_ts_ms = initial_parent->start_ts_ms;
  params.end_ts_ms = initial_parent->end_ts_ms;

  std::optional<TwapPlan> twap_plan;
  std::optional<VwapPlan> vwap_plan;
  std::unique_ptr<IcebergExecutor> iceberg;
  if (cfg.algo == AlgoType::kTwap) {
    TwapConfig twap_cfg;
    twap_cfg.num_slices = 24;
    twap_cfg.time_jitter_ratio = 0.05;
    twap_cfg.qty_jitter_ratio = 0.1;
    twap_cfg.seed = kBaseSeed ^ 0x7A19ULL;
    twap_cfg.use_trading_calendar = false;
    twap_plan = TwapExecutor::BuildPlan(params, twap_cfg);
    if (!twap_plan.has_value()) {
      return pass;
    }
  } else if (cfg.algo == AlgoType::kVwap) {
    VwapConfig vwap_cfg;
    vwap_cfg.num_slices = 24;
    vwap_cfg.max_catchup_participation = kVwapCatchupRate;
    vwap_cfg.use_trading_calendar = false;
    vwap_plan = VwapExecutor::BuildPlan(params, vwap_cfg);
    if (!vwap_plan.has_value()) {
      return pass;
    }
  } else if (cfg.algo == AlgoType::kIceberg) {
    IcebergConfig iceberg_cfg;
    iceberg_cfg.display_qty = 1'000;
    iceberg_cfg.display_jitter_ratio = 0.2;
    iceberg_cfg.max_replenish_rounds = 0;
    iceberg_cfg.seed = kBaseSeed ^ 0x1CE8ULL;
    iceberg = std::make_unique<IcebergExecutor>(iceberg_cfg);
  }

  const PovConfig pov_cfg{cfg.pov_rate, 1'000, 100};
  const SniperConfig sniper_cfg{500, 1'000, 100};
  ExecutionMetrics metrics(Side::kBuy, cfg.total_qty);
  market.LoadStep(path[0]);
  MarketSnapshot arrival_snapshot;
  if (!market.GetSnapshot(kSymbol, arrival_snapshot)) {
    return pass;
  }
  metrics.SetArrivalPrice(arrival_snapshot);

  OrderId next_exchange_id = 10'000;
  TradeId next_trade_id = 1;
  std::size_t next_slice = 0;
  std::size_t next_vwap_slice = 0;
  Qty vwap_vol_since_last_slice = 0;

  const auto start = std::chrono::steady_clock::now();
  for (int t = 0; t < kSteps; ++t) {
    const MarketStep& step = path[static_cast<std::size_t>(t)];
    clock.now_ms = static_cast<TimestampMs>(t) * kStepMs;
    market.LoadStep(step);
    metrics.RecordMarketTrade(step.trade_price, step.trade_qty);
    ++pass.events_processed;
    const ParentOrder* parent = engine.FindParent(kParent);

    auto send_child = [&](Qty qty, Price price, OrderType type,
                          bool passive) -> bool {
      if (qty <= 0 || parent == nullptr ||
          parent->state != ParentState::kActive) {
        return false;
      }
      if (qty > parent->remaining_qty) {
        qty = parent->remaining_qty;
      }
      ChildOrderId child_id = 0;
      ++pass.events_processed;
      if (!engine.SubmitChildOrder(kParent, qty, price, type, &child_id)) {
        return false;
      }
      ExecutionReport ack;
      ack.child_id = child_id;
      ack.exchange_order_id = next_exchange_id++;
      ack.kind = ReportKind::kAck;
      ack.report_ts_ms = clock.now_ms;
      ack.leaves_qty = qty;
      ++pass.events_processed;
      if (engine.OnOrderReport(ack).outcome != ReportOutcome::kApplied) {
        ++pass.report_failures;
      }

      Qty available = 0;
      if (passive) {
        const bool buy = parent->side == Side::kBuy;
        const bool trade_hits =
            buy ? (step.trade_price <= price) : (step.trade_price >= price);
        if (trade_hits) {
          available = step.trade_qty;
        }
      } else {
        available = parent->side == Side::kBuy ? step.ask_qty : step.bid_qty;
      }
      const Qty fill = std::clamp<Qty>(available, 0, qty);
      if (fill > 0) {
        ExecutionReport fill_report;
        fill_report.child_id = child_id;
        fill_report.exchange_order_id = ack.exchange_order_id;
        fill_report.trade_id = next_trade_id++;
        fill_report.kind = ReportKind::kFill;
        fill_report.exec_price = price;
        fill_report.exec_qty = fill;
        fill_report.leaves_qty = qty - fill;
        fill_report.report_ts_ms = clock.now_ms;
        ++pass.events_processed;
        if (engine.OnOrderReport(fill_report).outcome !=
            ReportOutcome::kApplied) {
          ++pass.report_failures;
        }
        metrics.RecordFill(fill_report.exec_price, fill);
      }
      if (fill < qty) {
        ExecutionReport cancel_report;
        cancel_report.child_id = child_id;
        cancel_report.exchange_order_id = ack.exchange_order_id;
        cancel_report.kind = ReportKind::kCanceled;
        cancel_report.report_ts_ms = clock.now_ms;
        ++pass.events_processed;
        if (engine.OnOrderReport(cancel_report).outcome !=
            ReportOutcome::kApplied) {
          ++pass.report_failures;
        }
      }
      return true;
    };

    switch (cfg.algo) {
      case AlgoType::kTwap: {
        if (!twap_plan || parent == nullptr ||
            parent->state != ParentState::kActive) {
          break;
        }
        while (next_slice < twap_plan->slices.size() &&
               twap_plan->slices[next_slice].fire_ts_ms <= clock.now_ms) {
          const TwapSlice& slice = twap_plan->slices[next_slice++];
          if (slice.target_qty > 0) {
            send_child(slice.target_qty, step.best_ask, OrderType::kLimit,
                       false);
          }
        }
        break;
      }
      case AlgoType::kVwap: {
        if (!vwap_plan || parent == nullptr ||
            parent->state != ParentState::kActive) {
          break;
        }
        while (next_vwap_slice < vwap_plan->slices.size() &&
               vwap_plan->slices[next_vwap_slice].fire_ts_ms <=
                   clock.now_ms) {
          ++next_vwap_slice;
          vwap_vol_since_last_slice = 0;
        }
        vwap_vol_since_last_slice += step.trade_qty;
        const Qty qty = VwapExecutor::ComputeCatchupOrderQty(
            *parent, *vwap_plan, clock.now_ms, vwap_vol_since_last_slice,
            kVwapCatchupRate, false);
        if (qty > 0) {
          if (send_child(qty, step.best_ask, OrderType::kLimit, false)) {
            vwap_vol_since_last_slice = 0;
          }
        }
        break;
      }
      case AlgoType::kPov: {
        if (parent == nullptr || parent->state != ParentState::kActive) {
          break;
        }
        MarketSnapshot snapshot;
        if (!market.GetSnapshot(kSymbol, snapshot)) {
          break;
        }
        const PovDecision decision =
            PovExecutor::ComputeOrderQty(*parent, snapshot, pov_cfg);
        if (decision.order_qty > 0) {
          send_child(decision.order_qty, step.best_ask, OrderType::kLimit,
                     false);
        }
        break;
      }
      case AlgoType::kIceberg: {
        if (!iceberg || parent == nullptr ||
            parent->state != ParentState::kActive) {
          break;
        }
        const IcebergDecision decision = iceberg->NextOrderQty(*parent);
        if (decision.order_qty > 0) {
          if (!send_child(decision.order_qty, step.best_bid,
                          OrderType::kLimit, true)) {
            iceberg->RollbackRound();
          }
        }
        break;
      }
      case AlgoType::kSniperSweep: {
        if (parent == nullptr || parent->state != ParentState::kActive) {
          break;
        }
        MarketSnapshot snapshot;
        if (!market.GetSnapshot(kSymbol, snapshot)) {
          break;
        }
        const SniperDecision decision =
            SniperExecutor::ComputeOrder(*parent, snapshot, sniper_cfg);
        if (decision.order_qty > 0) {
          send_child(decision.order_qty, decision.price, decision.order_type,
                     false);
        }
        break;
      }
    }
  }
  const auto end = std::chrono::steady_clock::now();
  pass.elapsed_ns = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(end - start)
          .count());

  const MarketStep& last = path.back();
  metrics.SetClosePrice(last.best_bid + (last.best_ask - last.best_bid) / 2);

  pass.tca = metrics.Compute();
  pass.ordered_qty = sender.qty_sent;
  pass.exog_market_volume = last.cum_volume;
  pass.recorded_self_qty = market.recorded_self_qty;
  pass.own_fill_calls = market.own_fill_calls;
  const ParentOrder* final_parent = engine.FindParent(kParent);
  if (final_parent != nullptr) {
    pass.parent_filled_qty = final_parent->filled_qty;
  }
  pass.invariants_ok = engine.VerifyAllInvariants();
  pass.setup_ok = true;
  return pass;
}

RunResult RunSimulation(const SimConfig& cfg) {
  const std::vector<MarketStep> path = BuildMarketPath(cfg.regime);
  // One untimed warmup pass stabilizes caches before timing the measured pass.
  ExecutePass(cfg, path);
  const SimPass pass = ExecutePass(cfg, path);

  RunResult result;
  result.regime = cfg.regime;
  result.algo = cfg.algo;
  result.tca = pass.tca;
  result.ordered_qty = pass.ordered_qty;
  result.filled_qty = result.tca.filled_qty;
  result.exog_market_volume = pass.exog_market_volume;
  result.recorded_self_qty = pass.recorded_self_qty;
  result.parent_filled_qty = pass.parent_filled_qty;
  result.own_fill_calls = pass.own_fill_calls;
  result.events_processed = pass.events_processed;
  result.report_failures = pass.report_failures;
  result.ns_per_event =
      pass.events_processed > 0
          ? static_cast<double>(pass.elapsed_ns) /
                static_cast<double>(pass.events_processed)
          : 0.0;
  result.invariants_ok = pass.invariants_ok;

  EXPECT_TRUE(pass.setup_ok);
  if (!pass.setup_ok) {
    return result;
  }
  EXPECT_EQ(result.report_failures, 0U);
  EXPECT_GT(result.events_processed, 0U);
  EXPECT_EQ(result.tca.total_qty, cfg.total_qty);
  EXPECT_GE(result.ordered_qty, result.filled_qty);
  EXPECT_EQ(result.parent_filled_qty, result.filled_qty);
  return result;
}

void ExpectValidRun(const RunResult& result) {
  const TcaSnapshot& tca = result.tca;
  EXPECT_TRUE(std::isfinite(tca.fill_rate));
  EXPECT_TRUE(std::isfinite(tca.avg_fill_price));
  EXPECT_TRUE(std::isfinite(tca.arrival_price));
  EXPECT_TRUE(std::isfinite(tca.market_vwap));
  EXPECT_TRUE(std::isfinite(tca.arrival_slippage_bps));
  EXPECT_TRUE(std::isfinite(tca.vwap_slippage_bps));
  EXPECT_TRUE(std::isfinite(tca.is_total_bps));
  EXPECT_TRUE(std::isfinite(tca.is_execution_bps));
  EXPECT_TRUE(std::isfinite(tca.is_opportunity_bps));
  EXPECT_TRUE(std::isfinite(tca.is_cost_notional));
  EXPECT_GE(tca.fill_rate, 0.0);
  EXPECT_LE(tca.fill_rate, 1.0);
  EXPECT_GT(tca.filled_qty, 0);
  EXPECT_GT(tca.arrival_price, 0.0);
  EXPECT_GT(tca.market_vwap, 0.0);
  EXPECT_TRUE(tca.has_arrival_slippage);
  EXPECT_TRUE(tca.has_vwap_slippage);
  EXPECT_TRUE(tca.has_implementation_shortfall);
  EXPECT_LT(std::abs(tca.is_total_bps -
                     (tca.is_execution_bps + tca.is_opportunity_bps)),
            1e-6);
  EXPECT_TRUE(result.invariants_ok);
  EXPECT_GT(result.own_fill_calls, 0U);
  EXPECT_EQ(result.recorded_self_qty, result.filled_qty);
  EXPECT_TRUE(std::isfinite(result.ns_per_event));
  EXPECT_GE(result.ns_per_event, 0.0);
}

TEST(AlgoQualityBench, SyntheticRegimesAndPovSelfTradeExclusion) {
  std::vector<RunResult> results;
  for (const Regime regime : kRegimes) {
    for (const AlgoType algo : kAlgos) {
      SimConfig cfg;
      cfg.regime = regime;
      cfg.algo = algo;
      cfg.total_qty = kParentQty;
      cfg.pov_rate = 0.1;
      cfg.exclude_self = true;
      RunResult result = RunSimulation(cfg);
      ExpectValidRun(result);
      if (algo == AlgoType::kSniperSweep) {
        if (regime == Regime::kUptrend) {
          EXPECT_LT(result.tca.vwap_slippage_bps, 0.0);
        } else if (regime == Regime::kDowntrend) {
          EXPECT_GT(result.tca.vwap_slippage_bps, 0.0);
        }
      }
      results.push_back(result);
    }
  }

  SimConfig proper_cfg;
  proper_cfg.regime = Regime::kChoppy;
  proper_cfg.algo = AlgoType::kPov;
  proper_cfg.total_qty = kPovCompareParentQty;
  proper_cfg.pov_rate = kPovCompareRate;
  proper_cfg.exclude_self = true;
  const RunResult proper = RunSimulation(proper_cfg);
  SimConfig naive_cfg = proper_cfg;
  naive_cfg.exclude_self = false;
  const RunResult naive = RunSimulation(naive_cfg);
  ExpectValidRun(proper);
  ExpectValidRun(naive);

  const Qty excluded_target = PovExecutor::ComputeTargetCumQty(
      kPovCompareRate, proper.exog_market_volume);
  EXPECT_EQ(proper.exog_market_volume, naive.exog_market_volume);
  EXPECT_GT(proper.filled_qty, 0);
  // Self-trade exclusion: fills track only OTHER participants' volume.
  EXPECT_LE(proper.filled_qty, excluded_target);
  EXPECT_GE(proper.filled_qty, excluded_target - kLot);
  // Naive feedback loop: own fills inflate the target and oversize.
  EXPECT_GT(naive.filled_qty, proper.filled_qty);
  EXPECT_GT(naive.filled_qty, excluded_target);

  std::printf(
      "\n### F4.2 Synthetic Execution Quality Benchmark "
      "(side=Buy, %d steps/regime, total_qty=%lld)\n\n",
      kSteps, static_cast<long long>(kParentQty));
  std::printf(
      "| Regime    | Algorithm | Fill Rate | Arrival Slip (bps) | "
      "VWAP Slip (bps) | IS Total (bps) | Latency (ns/event) |\n");
  std::printf(
      "|-----------|-----------|----------:|-------------------:|"
      "----------------:|---------------:|-------------------:|\n");
  for (const RunResult& result : results) {
    std::printf(
        "| %-9s | %-9s | %8.2f%% | %+18.2f | %+15.2f | %+14.2f | %18.1f |\n",
        RegimeName(result.regime), AlgoName(result.algo),
        result.tca.fill_rate * 100.0, result.tca.arrival_slippage_bps,
        result.tca.vwap_slippage_bps, result.tca.is_total_bps,
        result.ns_per_event);
  }
  std::printf(
      "\n#### POV self-trade exclusion comparison "
      "(Choppy, rate=%.0f%%, total_qty=%lld)\n\n",
      kPovCompareRate * 100.0, static_cast<long long>(kPovCompareParentQty));
  std::printf(
      "| Mode                       | Filled Qty | vs Excluded Target |\n");
  std::printf(
      "|----------------------------|-----------:|-------------------:|\n");
  const double proper_ratio = excluded_target > 0
      ? static_cast<double>(proper.filled_qty) /
            static_cast<double>(excluded_target)
      : 0.0;
  const double naive_ratio = excluded_target > 0
      ? static_cast<double>(naive.filled_qty) /
            static_cast<double>(excluded_target)
      : 0.0;
  std::printf(
      "| cum_other_volume (excluded) | %10lld | %+16.2f%% |\n",
      static_cast<long long>(proper.filled_qty), (proper_ratio - 1.0) * 100.0);
  std::printf(
      "| cum_market_volume (naive)   | %10lld | %+16.2f%% |\n",
      static_cast<long long>(naive.filled_qty), (naive_ratio - 1.0) * 100.0);
  std::printf("| Self-excluded target        | %10lld |              - |\n",
              static_cast<long long>(excluded_target));
}

}  // namespace
