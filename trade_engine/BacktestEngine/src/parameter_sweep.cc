#include "backtest/parameter_sweep.h"

#include <variant>

namespace backtest {
namespace {

constexpr std::uint64_t kGoldenGamma = 0x9E3779B97F4A7C15ULL;

std::uint64_t SplitMix64Finalizer(std::uint64_t z) noexcept {
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}

std::uint64_t MixHash(std::uint64_t state, std::uint64_t value) noexcept {
  state ^= value + kGoldenGamma + (state << 6) + (state >> 2);
  return state;
}

std::uint64_t HashPayload(std::uint64_t s,
                          const PreOpenRollEvent& e) noexcept {
  s = MixHash(s, static_cast<std::uint64_t>(e.trading_day_key));
  return MixHash(s, static_cast<std::uint64_t>(e.ts_ns));
}

std::uint64_t HashPayload(std::uint64_t s,
                          const OrderUpdateEvent& e) noexcept {
  s = MixHash(s, static_cast<std::uint64_t>(e.client_order_id));
  s = MixHash(s, static_cast<std::uint64_t>(e.symbol));
  s = MixHash(s, static_cast<std::uint64_t>(e.status));
  s = MixHash(s, static_cast<std::uint64_t>(e.leaves_qty));
  s = MixHash(s, static_cast<std::uint64_t>(e.cum_qty));
  s = MixHash(s, static_cast<std::uint64_t>(e.reject_reason));
  return MixHash(s, static_cast<std::uint64_t>(e.ts_ns));
}

std::uint64_t HashPayload(std::uint64_t s, const FillEvent& e) noexcept {
  s = MixHash(s, static_cast<std::uint64_t>(e.client_order_id));
  s = MixHash(s, static_cast<std::uint64_t>(e.trade_id));
  s = MixHash(s, static_cast<std::uint64_t>(e.symbol));
  s = MixHash(s, static_cast<std::uint64_t>(e.side));
  s = MixHash(s, static_cast<std::uint64_t>(e.fill_price));
  s = MixHash(s, static_cast<std::uint64_t>(e.fill_qty));
  s = MixHash(s, static_cast<std::uint64_t>(e.fee));
  s = MixHash(s, static_cast<std::uint64_t>(e.stamp_tax));
  return MixHash(s, static_cast<std::uint64_t>(e.ts_ns));
}

std::uint64_t HashPayload(std::uint64_t s, const CancelRequest& e) noexcept {
  s = MixHash(s, static_cast<std::uint64_t>(e.client_order_id));
  s = MixHash(s, static_cast<std::uint64_t>(e.symbol));
  return MixHash(s, static_cast<std::uint64_t>(e.submit_ts_ns));
}

std::uint64_t HashPayload(std::uint64_t s, const OrderRequest& e) noexcept {
  s = MixHash(s, static_cast<std::uint64_t>(e.client_order_id));
  s = MixHash(s, static_cast<std::uint64_t>(e.symbol));
  s = MixHash(s, static_cast<std::uint64_t>(e.side));
  s = MixHash(s, static_cast<std::uint64_t>(e.order_type));
  s = MixHash(s, static_cast<std::uint64_t>(e.price));
  s = MixHash(s, static_cast<std::uint64_t>(e.qty));
  return MixHash(s, static_cast<std::uint64_t>(e.submit_ts_ns));
}

std::uint64_t HashPayload(std::uint64_t s,
                          const BookSnapshotEvent& e) noexcept {
  s = MixHash(s, static_cast<std::uint64_t>(e.symbol));
  s = MixHash(s, static_cast<std::uint64_t>(e.ts_ns));
  s = MixHash(s, static_cast<std::uint64_t>(e.bid_count));
  s = MixHash(s, static_cast<std::uint64_t>(e.ask_count));
  for (const BookLevel& level : e.bids) {
    s = MixHash(s, static_cast<std::uint64_t>(level.price));
    s = MixHash(s, static_cast<std::uint64_t>(level.qty));
  }
  for (const BookLevel& level : e.asks) {
    s = MixHash(s, static_cast<std::uint64_t>(level.price));
    s = MixHash(s, static_cast<std::uint64_t>(level.qty));
  }
  return s;
}

std::uint64_t HashPayload(std::uint64_t s, const TradeTickEvent& e) noexcept {
  s = MixHash(s, static_cast<std::uint64_t>(e.symbol));
  s = MixHash(s, static_cast<std::uint64_t>(e.ts_ns));
  s = MixHash(s, static_cast<std::uint64_t>(e.price));
  s = MixHash(s, static_cast<std::uint64_t>(e.qty));
  s = MixHash(s, static_cast<std::uint64_t>(e.aggressor_side.has_value()));
  if (e.aggressor_side.has_value()) {
    s = MixHash(s, static_cast<std::uint64_t>(*e.aggressor_side));
  }
  return s;
}

std::uint64_t HashPayload(std::uint64_t s, const BarEvent& e) noexcept {
  s = MixHash(s, static_cast<std::uint64_t>(e.symbol));
  s = MixHash(s, static_cast<std::uint64_t>(e.ts_ns));
  s = MixHash(s, static_cast<std::uint64_t>(e.open));
  s = MixHash(s, static_cast<std::uint64_t>(e.high));
  s = MixHash(s, static_cast<std::uint64_t>(e.low));
  s = MixHash(s, static_cast<std::uint64_t>(e.close));
  s = MixHash(s, static_cast<std::uint64_t>(e.volume));
  s = MixHash(s, static_cast<std::uint64_t>(e.vwap));
  s = MixHash(s, static_cast<std::uint64_t>(e.limit_up));
  return MixHash(s, static_cast<std::uint64_t>(e.limit_down));
}

std::uint64_t HashPayload(std::uint64_t s,
                          const PostCloseEodEvent& e) noexcept {
  s = MixHash(s, static_cast<std::uint64_t>(e.trading_day_key));
  return MixHash(s, static_cast<std::uint64_t>(e.ts_ns));
}

std::uint64_t HashEvent(std::uint64_t state, const Event& event) noexcept {
  state = MixHash(state, static_cast<std::uint64_t>(event.ts_ns));
  state = MixHash(state, static_cast<std::uint64_t>(event.priority));
  state = MixHash(state, event.seq);
  state = MixHash(
      state, static_cast<std::uint64_t>(event.payload.index()));
  return std::visit(
      [state](const auto& payload) noexcept {
        return HashPayload(state, payload);
      },
      event.payload);
}

SweepRunResult MakeRunResult(const SweepTaskContext& ctx,
                             std::size_t events_processed,
                             std::uint64_t checksum,
                             const SimPortfolio& portfolio) {
  SweepRunResult result;
  result.param_index = ctx.param_index;
  result.seed = ctx.seed;
  result.events_processed = events_processed;
  result.final_equity = portfolio.TotalEquity();
  result.checksum = MixHash(checksum,
                            static_cast<std::uint64_t>(result.param_index));
  result.checksum = MixHash(result.checksum, result.seed);
  result.checksum = MixHash(
      result.checksum, static_cast<std::uint64_t>(result.events_processed));
  result.checksum = MixHash(
      result.checksum, static_cast<std::uint64_t>(result.final_equity));
  return result;
}

}  // namespace

std::uint64_t DeriveSweepSeed(std::uint64_t base_seed,
                              std::size_t param_index) noexcept {
  const std::uint64_t index = static_cast<std::uint64_t>(param_index);
  const std::uint64_t mixed =
      base_seed ^ (kGoldenGamma * (index + 1ULL));
  return SplitMix64Finalizer(mixed);
}

std::vector<SweepRunResult> RunPortfolioSweep(
    const ImmutableMarketDataset& dataset,
    const std::vector<PortfolioConfig>& configs, const SweepConfig& config,
    const SweepEventRunner& runner) {
  return RunParameterSweep<PortfolioConfig, SweepRunResult>(
      dataset, configs, config,
      [&runner](const SweepTaskContext& ctx,
                const PortfolioConfig& portfolio_config) {
        SimPortfolio portfolio(portfolio_config);
        ImmutableDatasetFeed feed(ctx.dataset);
        std::size_t events_processed = 0;
        std::uint64_t checksum = MixHash(kGoldenGamma, ctx.seed);
        Event event{};
        while (feed.Next(&event)) {
          ++events_processed;
          checksum = HashEvent(checksum, event);
          if (runner) {
            runner(ctx, portfolio_config, event, &portfolio);
          }
        }
        return MakeRunResult(ctx, events_processed, checksum, portfolio);
      });
}

std::vector<SweepRunResult> RunPortfolioSweep(
    const ImmutableMarketDataset& dataset,
    const std::vector<PortfolioConfig>& configs, const SweepConfig& config,
    const SweepRunner& runner) {
  return RunParameterSweep<PortfolioConfig, SweepRunResult>(
      dataset, configs, config,
      [&runner](const SweepTaskContext& ctx,
                const PortfolioConfig& portfolio_config) {
        SimPortfolio portfolio(portfolio_config);
        if (runner) {
          runner(ctx, portfolio_config, &portfolio);
        }
        ImmutableDatasetFeed feed(ctx.dataset);
        std::size_t events_processed = 0;
        std::uint64_t checksum = MixHash(kGoldenGamma, ctx.seed);
        Event event{};
        while (feed.Next(&event)) {
          ++events_processed;
          checksum = HashEvent(checksum, event);
        }
        return MakeRunResult(ctx, events_processed, checksum, portfolio);
      });
}

}  // namespace backtest
