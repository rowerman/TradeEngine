#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "omsledger/coro/order_pipeline.h"
#include "riskgate/common/risk_config.h"
#include "tradebridge/runtime/trading_runtime.h"
#include "trading_common/daily_bar_source.h"
#include "trading_common/events.h"
#include "trading_common/fixed_point.h"

namespace tradebridge {

// 驱动需要的标的信息；限幅留空时按证券代码推断 10% 或 20%。
struct AShareInstrument {
  std::string stock_code;
  trading::SymbolId symbol_id{0};
  std::optional<trading::PriceLimitRate> limit_rate;
};

struct AShareReplayOptions {
  std::filesystem::path database_path{
      "/home/hanwen/quant/data/databases/quant.duckdb"};
  std::chrono::year_month_day start_date{};
  std::chrono::year_month_day end_date{};
  std::vector<AShareInstrument> instruments;
  trading::AccountId buyer_account_id{1};
  trading::AccountId seller_account_id{2};
  trading::AccountId self_trade_account_id{1};
  trading::AccountId underfunded_account_id{3};
  std::uint64_t first_req_id{1'000'000};
};

struct AShareDailyBar {
  std::string stock_code;
  std::chrono::year_month_day trade_date{};
  trading::Price prev_close{0};
  trading::Price open{0};
  trading::Price high{0};
  trading::Price low{0};
  trading::Price close{0};
  trading::Qty volume{0};
};

enum class AShareReplayScenario : std::uint8_t {
  kLimitSell,
  kMarketBuy,
  kLimitBuy,
  kCancelLimitBuy,
  kIocSell,
  kFokLiquiditySell,
  kFokBuy,
  kSelfTradeSell,
  kSelfTradeBuy,
  kAboveUpperLimitBuy,
  kInsufficientFundsBuy,
  kOpeningAuctionBuy,
  kOpeningAuctionSell,
  kClosingAuctionBuy,
  kClosingAuctionSell,
  kCancelSelfTradeSell,
};

struct AShareReplayOrder {
  AShareReplayScenario scenario{AShareReplayScenario::kLimitSell};
  trading::OrderCommand command;
  std::optional<std::size_t> cancel_target_index;
  trading::RejectReason expected_reject_reason{
      trading::RejectReason::kNone};
  bool expected_accepted{true};
};

struct AShareReplayOrderResult {
  AShareReplayScenario scenario{AShareReplayScenario::kLimitSell};
  std::uint64_t req_id{0};
  trading::OrderId order_id{0};
  oms::OrderPipelineStatus status{
      oms::OrderPipelineStatus::kInvalidRequest};
  trading::RejectReason reject_reason{trading::RejectReason::kNone};
  bool as_expected{false};
};

struct AShareReplayAuctionResult {
  trading::SessionPhase phase{trading::SessionPhase::kOpeningAuction};
  trading::SymbolId symbol_id{0};
  trading::Price reference_price{0};
  std::optional<trading::Price> equilibrium_price;
  trading::Qty executed_qty{0};
  bool as_expected{false};
};

struct AShareReplayReport {
  std::size_t bars_loaded{0};
  std::size_t orders_generated{0};
  std::size_t orders_accepted{0};
  std::size_t orders_rejected{0};
  std::size_t unexpected_results{0};
  std::size_t session_transitions{0};
  std::size_t unexpected_auctions{0};
  bool lifecycle_ok{false};
  std::vector<AShareReplayOrderResult> results;
  std::vector<AShareReplayAuctionResult> auctions;

  [[nodiscard]] bool ok() const noexcept {
    return bars_loaded > 0 && orders_generated > 0 &&
           unexpected_results == 0 &&
           results.size() == orders_generated &&
           session_transitions == 5 && unexpected_auctions == 0 &&
           auctions.size() == bars_loaded * 2 && lifecycle_ok;
  }
};

// 从 DuckDB A 股日线生成并执行混合订单流。
class AShareReplayDriver {
 public:
  // 使用配置中的 DuckDB 数据库路径。
  explicit AShareReplayDriver(AShareReplayOptions options);

  // 注入公共日线端口，供单元测试或替代数据源使用。
  AShareReplayDriver(AShareReplayOptions options,
                     trading::IDailyBarSource& source);
  ~AShareReplayDriver();

  AShareReplayDriver(const AShareReplayDriver&) = delete;
  AShareReplayDriver& operator=(const AShareReplayDriver&) = delete;
  AShareReplayDriver(AShareReplayDriver&&) noexcept;
  AShareReplayDriver& operator=(AShareReplayDriver&&) noexcept;

  // 读取 DuckDB 并保留每个配置标的最新一个交易日。
  bool Load();

  [[nodiscard]] const std::string& error() const noexcept;
  [[nodiscard]] const std::vector<AShareDailyBar>& bars() const noexcept;

  // 按昨收价生成带涨跌停笼子的风控配置。
  [[nodiscard]] riskgate::RiskConfig BuildRiskConfig() const;

  // 通过 Runtime 更新 RiskGate 配置和配置 KV。
  bool ApplyRiskConfig(TradingRuntime& runtime) const;

  // 为每个最新日线生成连续竞价阶段的混合场景订单。
  [[nodiscard]] std::vector<AShareReplayOrder> BuildOrders() const;

  // Runtime 必须已启动；依次执行盘前、集合竞价、连续竞价和闭市。
  [[nodiscard]] AShareReplayReport Replay(
      TradingRuntime& runtime) const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

[[nodiscard]] std::string_view AShareReplayScenarioName(
    AShareReplayScenario scenario) noexcept;

}  // namespace tradebridge
