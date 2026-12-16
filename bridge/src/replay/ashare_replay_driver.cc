#include "tradebridge/replay/ashare_replay_driver.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "feedhub/storage/duckdb_daily_bar_source.h"

namespace tradebridge {
namespace {

using trading::Price;
using trading::Qty;
__extension__ typedef __int128 WideInt;

constexpr Qty kMinimumLot = 100;
constexpr Qty kMaximumSimulationLot = 10'000;
constexpr std::uint64_t kNanosecondsPerSecond = 1'000'000'000ULL;
constexpr std::uint64_t kNanosecondsPerDay = 86'400ULL *
                                             kNanosecondsPerSecond;

trading::PriceLimitRate InferLimitRate(std::string_view stock_code) {
  if (stock_code.starts_with("SH688") ||
      stock_code.starts_with("SH689") ||
      stock_code.starts_with("SZ300") ||
      stock_code.starts_with("SZ301")) {
    return trading::PriceLimitRate::kTwentyPercent;
  }
  return trading::PriceLimitRate::kTenPercent;
}

Price ClampPrice(Price value, Price lower, Price upper) {
  return std::max(lower, std::min(value, upper));
}

Qty SimulationQuantity(Qty volume) {
  const Qty target = std::max<Qty>(kMinimumLot, volume / 20);
  const Qty lots = std::max<Qty>(1, target / kMinimumLot);
  return std::min(kMaximumSimulationLot, lots * kMinimumLot);
}

std::uint32_t RequiredPriceCageBps(const AShareDailyBar& bar) {
  const Price values[] = {bar.open, bar.high, bar.low, bar.close};
  Price max_distance = 0;
  for (const Price value : values) {
    const WideInt distance =
        value >= bar.prev_close
            ? static_cast<WideInt>(value) - bar.prev_close
            : static_cast<WideInt>(bar.prev_close) - value;
    if (distance >
        static_cast<WideInt>(std::numeric_limits<Price>::max())) {
      return 10'000;
    }
    max_distance =
        std::max(max_distance, static_cast<Price>(distance));
  }
  const WideInt scaled =
      (static_cast<WideInt>(max_distance) * 10'000 +
       bar.prev_close - 1) /
      bar.prev_close;
  return scaled > 10'000 ? 10'000U
                         : static_cast<std::uint32_t>(scaled);
}

std::pair<Price, Price> EffectivePriceBounds(
    const riskgate::SymbolLimitConfig& limit,
    std::uint32_t price_cage_ratio_bps) {
  const Price lower_floor = static_cast<Price>(
      (static_cast<WideInt>(limit.prev_close_price) *
           (10'000 - price_cage_ratio_bps) +
       9'999) /
      10'000);
  const Price upper_floor = static_cast<Price>(
      (static_cast<WideInt>(limit.prev_close_price) *
           (10'000 + price_cage_ratio_bps)) /
      10'000);
  const Price lower = static_cast<Price>(
      ((static_cast<WideInt>(lower_floor) + limit.tick_size - 1) /
       limit.tick_size) *
      limit.tick_size);
  const Price upper = static_cast<Price>(
      (static_cast<WideInt>(upper_floor) / limit.tick_size) *
      limit.tick_size);
  return {
      std::max(limit.lower_limit_price, lower),
      std::min(limit.upper_limit_price, upper),
  };
}

std::uint64_t SessionOffsetSeconds(trading::SessionPhase phase) {
  switch (phase) {
    case trading::SessionPhase::kPreOpen:
      return 9ULL * 3600ULL + 15ULL * 60ULL;
    case trading::SessionPhase::kOpeningAuction:
      return 9ULL * 3600ULL + 25ULL * 60ULL;
    case trading::SessionPhase::kContinuous:
      return 9ULL * 3600ULL + 30ULL * 60ULL;
    case trading::SessionPhase::kBreak:
      return 11ULL * 3600ULL + 30ULL * 60ULL;
    case trading::SessionPhase::kClosingAuction:
      return 14ULL * 3600ULL + 57ULL * 60ULL;
    case trading::SessionPhase::kClosed:
      return 15ULL * 3600ULL + 1ULL * 60ULL;
  }
  return 0;
}

std::uint64_t SessionTimestamp(
    const AShareDailyBar& bar, trading::SessionPhase phase,
    std::uint64_t sequence = 0) {
  const auto day_count =
      std::chrono::sys_days(bar.trade_date).time_since_epoch().count();
  return static_cast<std::uint64_t>(day_count) *
             kNanosecondsPerDay +
         SessionOffsetSeconds(phase) * kNanosecondsPerSecond +
         (sequence % 1'000ULL) * 1'000'000ULL;
}

trading::OrderCommand MakeCommand(
    std::uint64_t req_id, const AShareDailyBar& bar,
    trading::SymbolId symbol_id, trading::AccountId account_id,
    trading::Side side, trading::OrderType order_type, Price price,
    Qty qty, trading::SessionPhase phase) {
  return {
      .req_id = req_id,
      .cmd_type = trading::CmdType::kNewOrder,
      .side = side,
      .order_type = order_type,
      .symbol_id = symbol_id,
      .order_id = 0,
      .account_id = account_id,
      .price = order_type == trading::OrderType::kMarket ? 0 : price,
      .qty = qty,
      .timestamp_ns = SessionTimestamp(bar, phase, req_id),
      .meta = {.session_phase = static_cast<std::uint8_t>(phase)},
  };
}

bool IsValidBar(const trading::DailyBarRecord& bar) {
  return !bar.stock_code.empty() && bar.trade_date.ok() &&
         bar.open > 0 && bar.high > 0 && bar.low > 0 &&
         bar.close > 0 && bar.volume > 0 &&
         bar.high >= bar.low && bar.high >= bar.open &&
         bar.high >= bar.close && bar.low <= bar.open &&
         bar.low <= bar.close;
}

std::vector<AShareReplayOrder> BuildAuctionOrders(
    const AShareReplayOptions& options,
    const std::vector<AShareDailyBar>& bars,
    const riskgate::RiskConfig& config,
    trading::SessionPhase execution_phase) {
  std::vector<AShareReplayOrder> orders;
  orders.reserve(bars.size() * 2);
  std::uint64_t req_id = options.first_req_id;

  for (const AShareDailyBar& bar : bars) {
    const auto instrument = std::find_if(
        options.instruments.begin(), options.instruments.end(),
        [&bar](const AShareInstrument& candidate) {
          return candidate.stock_code == bar.stock_code;
        });
    if (instrument == options.instruments.end() ||
        !config.symbol_limits.contains(instrument->symbol_id)) {
      continue;
    }

    const bool opening =
        execution_phase ==
        trading::SessionPhase::kOpeningAuction;
    const Price price = opening ? bar.open : bar.close;
    const Qty quantity = SimulationQuantity(bar.volume);
    const Qty buy_quantity =
        opening
            ? quantity
            : (quantity > std::numeric_limits<Qty>::max() / 4
                   ? std::numeric_limits<Qty>::max()
                   : quantity * 4);
    const trading::SessionPhase submission_phase =
        opening ? trading::SessionPhase::kPreOpen
                : trading::SessionPhase::kClosingAuction;

    orders.push_back({
        .scenario =
            opening ? AShareReplayScenario::kOpeningAuctionBuy
                    : AShareReplayScenario::kClosingAuctionBuy,
        .command =
            MakeCommand(req_id++, bar, instrument->symbol_id,
                        options.buyer_account_id,
                        trading::Side::kBuy,
                        trading::OrderType::kLimit, price,
                        buy_quantity, submission_phase),
        .cancel_target_index = std::nullopt,
        .expected_reject_reason = trading::RejectReason::kNone,
        .expected_accepted = true,
    });
    orders.push_back({
        .scenario =
            opening ? AShareReplayScenario::kOpeningAuctionSell
                    : AShareReplayScenario::kClosingAuctionSell,
        .command =
            MakeCommand(req_id++, bar, instrument->symbol_id,
                        options.seller_account_id,
                        trading::Side::kSell,
                        trading::OrderType::kLimit, price,
                        quantity, submission_phase),
        .cancel_target_index = std::nullopt,
        .expected_reject_reason = trading::RejectReason::kNone,
        .expected_accepted = true,
    });
  }
  return orders;
}

}  // namespace

struct AShareReplayDriver::Impl {
  Impl(AShareReplayOptions input, trading::IDailyBarSource* input_source)
      : options(std::move(input)), injected_source(input_source) {}

  AShareReplayOptions options;
  trading::IDailyBarSource* injected_source{nullptr};
  std::unique_ptr<feedhub::DuckDbDailyBarSource> owned_source;
  std::string error;
  std::vector<AShareDailyBar> bars;
};

AShareReplayDriver::AShareReplayDriver(AShareReplayOptions options)
    : impl_(std::make_unique<Impl>(std::move(options), nullptr)) {
  try {
    impl_->owned_source =
        std::make_unique<feedhub::DuckDbDailyBarSource>(
            impl_->options.database_path.string());
  } catch (const std::exception&) {
    impl_->error = "无法打开 DuckDB 数据库";
  }
}

AShareReplayDriver::AShareReplayDriver(
    AShareReplayOptions options, trading::IDailyBarSource& source)
    : impl_(std::make_unique<Impl>(std::move(options), &source)) {}

AShareReplayDriver::~AShareReplayDriver() = default;
AShareReplayDriver::AShareReplayDriver(
    AShareReplayDriver&&) noexcept = default;
AShareReplayDriver& AShareReplayDriver::operator=(
    AShareReplayDriver&&) noexcept = default;

bool AShareReplayDriver::Load() {
  impl_->error.clear();
  impl_->bars.clear();
  if (impl_->options.instruments.empty()) {
    impl_->error = "未配置 A 股标的映射";
    return false;
  }
  if (!impl_->options.start_date.ok() ||
      !impl_->options.end_date.ok() ||
      impl_->options.start_date > impl_->options.end_date) {
    impl_->error = "日线查询日期无效";
    return false;
  }
  trading::IDailyBarSource* source =
      impl_->injected_source != nullptr ? impl_->injected_source
                                        : impl_->owned_source.get();
  if (source == nullptr) {
    if (impl_->error.empty()) {
      impl_->error = "日线数据源不可用";
    }
    return false;
  }

  std::unordered_set<std::string> stock_codes;
  std::unordered_set<trading::SymbolId> symbol_ids;
  for (const AShareInstrument& instrument : impl_->options.instruments) {
    if (instrument.stock_code.empty() || instrument.symbol_id == 0) {
      impl_->error = "股票代码或 SymbolId 无效";
      return false;
    }
    if (!stock_codes.insert(instrument.stock_code).second) {
      impl_->error = "股票代码重复: " + instrument.stock_code;
      return false;
    }
    if (!symbol_ids.insert(instrument.symbol_id).second) {
      impl_->error = "SymbolId 重复: " +
                     std::to_string(instrument.symbol_id);
      return false;
    }
  }

  impl_->bars.reserve(impl_->options.instruments.size());
  for (const AShareInstrument& instrument : impl_->options.instruments) {
    std::vector<trading::DailyBarRecord> records;
    if (!source->LoadDailyBars(
            instrument.stock_code, impl_->options.start_date,
            impl_->options.end_date, &records)) {
      impl_->error = "读取 DuckDB 日线失败: " + instrument.stock_code;
      return false;
    }
    if (records.size() < 2) {
      impl_->error = "日线区间至少需要两个交易日: " +
                     instrument.stock_code;
      return false;
    }
    for (std::size_t index = 0; index < records.size(); ++index) {
      const trading::DailyBarRecord& record = records[index];
      if (record.stock_code != instrument.stock_code ||
          record.trade_date < impl_->options.start_date ||
          record.trade_date > impl_->options.end_date ||
          !IsValidBar(record) ||
          (index != 0 &&
           records[index - 1].trade_date >= record.trade_date)) {
        impl_->error = "日线记录无效: " + instrument.stock_code;
        return false;
      }
    }
    const trading::DailyBarRecord& latest = records.back();
    impl_->bars.push_back({
        .stock_code = latest.stock_code,
        .trade_date = latest.trade_date,
        .prev_close = records[records.size() - 2].close,
        .open = latest.open,
        .high = latest.high,
        .low = latest.low,
        .close = latest.close,
        .volume = latest.volume,
    });
  }
  return true;
}

const std::string& AShareReplayDriver::error() const noexcept {
  return impl_->error;
}

const std::vector<AShareDailyBar>& AShareReplayDriver::bars() const noexcept {
  return impl_->bars;
}

riskgate::RiskConfig AShareReplayDriver::BuildRiskConfig() const {
  riskgate::RiskConfig config;
  config.max_orders_per_sec = 1'000;
  config.max_cancels_per_sec = 1'000;
  config.max_cancel_ratio_bps = 10'000;
  config.min_cancel_ratio_samples = 10;
  config.price_cage_ratio_bps = 200;
  for (const AShareDailyBar& bar : impl_->bars) {
    config.price_cage_ratio_bps =
        std::max(config.price_cage_ratio_bps,
                 RequiredPriceCageBps(bar));
  }

  for (const AShareDailyBar& bar : impl_->bars) {
    const auto instrument = std::find_if(
        impl_->options.instruments.begin(),
        impl_->options.instruments.end(),
        [&bar](const AShareInstrument& candidate) {
          return candidate.stock_code == bar.stock_code;
        });
    if (instrument == impl_->options.instruments.end()) {
      continue;
    }
    const trading::PriceLimitRate rate =
        instrument->limit_rate.value_or(
            InferLimitRate(bar.stock_code));
    try {
      config.symbol_limits.emplace(
          instrument->symbol_id,
          riskgate::SymbolLimitConfig{
              .prev_close_price = bar.prev_close,
              .upper_limit_price =
                  trading::CalculateLimitUpPrice(bar.prev_close, rate),
              .lower_limit_price =
                  trading::CalculateLimitDownPrice(bar.prev_close, rate),
              .tick_size = trading::kPriceTick,
          });
    } catch (const std::exception&) {
      return {};
    }
  }
  return config;
}

bool AShareReplayDriver::ApplyRiskConfig(TradingRuntime& runtime) const {
  const riskgate::RiskConfig config = BuildRiskConfig();
  return config.IsValid() && !config.symbol_limits.empty() &&
         runtime.UpdateRiskConfig(config);
}

std::vector<AShareReplayOrder> AShareReplayDriver::BuildOrders() const {
  std::vector<AShareReplayOrder> orders;
  orders.reserve(impl_->bars.size() * 11);
  const riskgate::RiskConfig config = BuildRiskConfig();
  std::uint64_t req_id = impl_->options.first_req_id;

  for (const AShareDailyBar& bar : impl_->bars) {
    const auto instrument = std::find_if(
        impl_->options.instruments.begin(),
        impl_->options.instruments.end(),
        [&bar](const AShareInstrument& candidate) {
          return candidate.stock_code == bar.stock_code;
        });
    if (instrument == impl_->options.instruments.end()) {
      continue;
    }
    const auto limits = config.symbol_limits.find(instrument->symbol_id);
    if (limits == config.symbol_limits.end()) {
      continue;
    }
    const Price hard_upper = limits->second.upper_limit_price;
    const auto effective_bounds = EffectivePriceBounds(
        limits->second, config.price_cage_ratio_bps);
    const Price lower = effective_bounds.first;
    const Price upper = effective_bounds.second;
    const Price tick = limits->second.tick_size;
    const Price day_low =
        ClampPrice(trading::RoundPriceToTick(bar.low), lower, upper);
    const Price day_high =
        ClampPrice(trading::RoundPriceToTick(bar.high), lower, upper);
    const Price middle =
        ClampPrice(trading::RoundPriceToTick(
                       day_low + (day_high - day_low) / 2),
                   lower, upper);
    const Price ask =
        ClampPrice(middle > std::numeric_limits<Price>::max() - tick
                       ? upper
                       : middle + tick,
                   lower, upper);
    const Price bid =
        ClampPrice(middle < std::numeric_limits<Price>::min() + tick
                       ? lower
                       : middle - tick,
                   lower, upper);
    const Qty qty = SimulationQuantity(bar.volume);
    const std::size_t base = orders.size();
    const auto add =
        [&orders, &bar, &instrument, &req_id](
            AShareReplayScenario scenario,
            trading::AccountId account_id, trading::Side side,
            trading::OrderType order_type, Price price, Qty order_qty,
            bool expected_accepted =
                true,
            trading::RejectReason expected_reason =
                trading::RejectReason::kNone) {
          orders.push_back({
              .scenario = scenario,
              .command =
                  MakeCommand(req_id, bar, instrument->symbol_id,
                              account_id, side, order_type, price,
                              order_qty,
                              trading::SessionPhase::kContinuous),
              .cancel_target_index = std::nullopt,
              .expected_reject_reason = expected_reason,
              .expected_accepted = expected_accepted,
          });
          ++req_id;
        };

    add(AShareReplayScenario::kLimitSell,
        impl_->options.seller_account_id, trading::Side::kSell,
        trading::OrderType::kLimit, ask, qty);
    add(AShareReplayScenario::kMarketBuy,
        impl_->options.buyer_account_id, trading::Side::kBuy,
        trading::OrderType::kMarket, 0, qty);
    add(AShareReplayScenario::kLimitBuy,
        impl_->options.buyer_account_id, trading::Side::kBuy,
        trading::OrderType::kLimit, bid, qty);
    const std::size_t limit_buy_index = base + 2;
    add(AShareReplayScenario::kCancelLimitBuy,
        impl_->options.buyer_account_id, trading::Side::kBuy,
        trading::OrderType::kLimit, bid, qty);
    orders.back().command.cmd_type = trading::CmdType::kCancelOrder;
    orders.back().cancel_target_index = limit_buy_index;
    add(AShareReplayScenario::kIocSell,
        impl_->options.seller_account_id, trading::Side::kSell,
        trading::OrderType::kIOC, bid, qty);
    add(AShareReplayScenario::kFokLiquiditySell,
        impl_->options.seller_account_id, trading::Side::kSell,
        trading::OrderType::kLimit, ask, qty);
    add(AShareReplayScenario::kFokBuy,
        impl_->options.buyer_account_id, trading::Side::kBuy,
        trading::OrderType::kFOK, ask, qty);
    add(AShareReplayScenario::kSelfTradeSell,
        impl_->options.self_trade_account_id, trading::Side::kSell,
        trading::OrderType::kLimit, ask, qty);
    add(AShareReplayScenario::kSelfTradeBuy,
        impl_->options.self_trade_account_id, trading::Side::kBuy,
        trading::OrderType::kLimit, ask, qty, false,
        trading::RejectReason::kSelfTrade);
    add(AShareReplayScenario::kAboveUpperLimitBuy,
        impl_->options.buyer_account_id, trading::Side::kBuy,
        trading::OrderType::kLimit,
        hard_upper > std::numeric_limits<Price>::max() - tick
            ? hard_upper
            : hard_upper + tick,
        qty, false, trading::RejectReason::kPriceOutsideLimit);
    add(AShareReplayScenario::kInsufficientFundsBuy,
        impl_->options.underfunded_account_id, trading::Side::kBuy,
        trading::OrderType::kLimit, ask, qty, false,
        trading::RejectReason::kInsufficientFunds);
  }
  return orders;
}

AShareReplayReport AShareReplayDriver::Replay(
    TradingRuntime& runtime) const {
  const riskgate::RiskConfig config = BuildRiskConfig();
  std::vector<AShareReplayOrder> opening_orders =
      BuildAuctionOrders(
          impl_->options, impl_->bars, config,
          trading::SessionPhase::kOpeningAuction);
  std::vector<AShareReplayOrder> continuous_orders = BuildOrders();
  const auto self_trade_sell = std::find_if(
      continuous_orders.begin(), continuous_orders.end(),
      [](const AShareReplayOrder& order) {
        return order.scenario ==
               AShareReplayScenario::kSelfTradeSell;
      });
  if (self_trade_sell != continuous_orders.end()) {
    const std::size_t target_index =
        static_cast<std::size_t>(
            self_trade_sell - continuous_orders.begin());
    AShareReplayOrder cleanup = *self_trade_sell;
    cleanup.scenario =
        AShareReplayScenario::kCancelSelfTradeSell;
    cleanup.command.cmd_type = trading::CmdType::kCancelOrder;
    cleanup.cancel_target_index = target_index;
    cleanup.expected_reject_reason =
        trading::RejectReason::kNone;
    cleanup.expected_accepted = true;
    continuous_orders.push_back(std::move(cleanup));
  }
  std::vector<AShareReplayOrder> closing_orders =
      BuildAuctionOrders(
          impl_->options, impl_->bars, config,
          trading::SessionPhase::kClosingAuction);

  AShareReplayReport report;
  report.bars_loaded = impl_->bars.size();
  report.orders_generated = opening_orders.size() +
                            continuous_orders.size() +
                            closing_orders.size();
  report.results.reserve(report.orders_generated);
  report.auctions.reserve(impl_->bars.size() * 2);
  if (impl_->bars.empty()) {
    return report;
  }

  std::uint64_t next_req_id = impl_->options.first_req_id;
  const auto submit_batch =
      [&](std::vector<AShareReplayOrder>& batch) {
        const std::size_t result_base = report.results.size();
        for (AShareReplayOrder& order : batch) {
          order.command.req_id = next_req_id++;
          oms::OrderSubmitRequest request{
              .client_order_id =
                  order.command.cmd_type ==
                          trading::CmdType::kNewOrder
                      ? "ashare-" +
                            std::to_string(order.command.req_id)
                      : std::string{},
              .command = order.command,
          };
          if (order.cancel_target_index.has_value()) {
            request.command.order_id =
                report.results[
                    result_base +
                    *order.cancel_target_index]
                    .order_id;
          }

          oms::OrderPipelineResult result =
              runtime.Submit(request).get();
          AShareReplayOrderResult record{
              .scenario = order.scenario,
              .req_id = order.command.req_id,
              .order_id = result.order_id,
              .status = result.status,
              .reject_reason =
                  result.risk_decision.reject_reason,
              .as_expected = false,
          };
          if (order.expected_accepted) {
            record.as_expected =
                result.status ==
                oms::OrderPipelineStatus::kAccepted;
          } else {
            record.as_expected =
                result.status ==
                    oms::OrderPipelineStatus::kRiskRejected &&
                record.reject_reason ==
                    order.expected_reject_reason;
          }
          if (result.status ==
              oms::OrderPipelineStatus::kAccepted) {
            ++report.orders_accepted;
          } else if (result.status ==
                     oms::OrderPipelineStatus::kRiskRejected) {
            ++report.orders_rejected;
          }
          if (!record.as_expected) {
            ++report.unexpected_results;
          }
          report.results.push_back(record);
        }
      };

  const auto transition =
      [&](trading::SessionPhase phase) {
        if (!runtime.TransitionSession(
                phase,
                SessionTimestamp(
                    impl_->bars.front(), phase, 0))) {
          return false;
        }
        ++report.session_transitions;
        return true;
      };

  const auto run_auctions =
      [&](trading::SessionPhase phase,
          bool opening) {
        for (const AShareDailyBar& bar : impl_->bars) {
          const auto instrument = std::find_if(
              impl_->options.instruments.begin(),
              impl_->options.instruments.end(),
              [&bar](const AShareInstrument& candidate) {
                return candidate.stock_code == bar.stock_code;
              });
          if (instrument ==
              impl_->options.instruments.end()) {
            continue;
          }
          const Price reference =
              opening ? bar.open : bar.close;
          const auto result =
              runtime.ExecuteCallAuction(
                  instrument->symbol_id, reference,
                  SessionTimestamp(bar, phase, 0));
          AShareReplayAuctionResult record{
              .phase = phase,
              .symbol_id = instrument->symbol_id,
              .reference_price = reference,
              .equilibrium_price =
                  result.has_value()
                      ? result->equilibrium_price
                      : std::nullopt,
              .executed_qty =
                  result.has_value()
                      ? result->executed_qty
                      : 0,
              .as_expected = false,
          };
          record.as_expected =
              record.equilibrium_price == reference &&
              record.executed_qty > 0;
          if (!record.as_expected) {
            ++report.unexpected_auctions;
          }
          report.auctions.push_back(record);
        }
      };

  submit_batch(opening_orders);
  if (!transition(
          trading::SessionPhase::kOpeningAuction)) {
    return report;
  }
  run_auctions(
      trading::SessionPhase::kOpeningAuction, true);
  if (!transition(
          trading::SessionPhase::kContinuous)) {
    return report;
  }
  submit_batch(continuous_orders);
  if (!transition(trading::SessionPhase::kBreak) ||
      !transition(
          trading::SessionPhase::kClosingAuction)) {
    return report;
  }
  submit_batch(closing_orders);
  run_auctions(
      trading::SessionPhase::kClosingAuction, false);
  if (!transition(trading::SessionPhase::kClosed)) {
    return report;
  }
  report.lifecycle_ok = true;
  return report;
}

std::string_view AShareReplayScenarioName(
    AShareReplayScenario scenario) noexcept {
  switch (scenario) {
    case AShareReplayScenario::kOpeningAuctionBuy:
      return "opening_auction_buy";
    case AShareReplayScenario::kOpeningAuctionSell:
      return "opening_auction_sell";
    case AShareReplayScenario::kClosingAuctionBuy:
      return "closing_auction_buy";
    case AShareReplayScenario::kClosingAuctionSell:
      return "closing_auction_sell";
    case AShareReplayScenario::kCancelSelfTradeSell:
      return "cancel_self_trade_sell";
    case AShareReplayScenario::kLimitSell:
      return "limit_sell";
    case AShareReplayScenario::kMarketBuy:
      return "market_buy";
    case AShareReplayScenario::kLimitBuy:
      return "limit_buy";
    case AShareReplayScenario::kCancelLimitBuy:
      return "cancel_limit_buy";
    case AShareReplayScenario::kIocSell:
      return "ioc_sell";
    case AShareReplayScenario::kFokLiquiditySell:
      return "fok_liquidity_sell";
    case AShareReplayScenario::kFokBuy:
      return "fok_buy";
    case AShareReplayScenario::kSelfTradeSell:
      return "self_trade_sell";
    case AShareReplayScenario::kSelfTradeBuy:
      return "self_trade_buy";
    case AShareReplayScenario::kAboveUpperLimitBuy:
      return "above_upper_limit_buy";
    case AShareReplayScenario::kInsufficientFundsBuy:
      return "insufficient_funds_buy";
  }
  return "unknown";
}

}  // namespace tradebridge
