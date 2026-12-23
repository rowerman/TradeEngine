#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "raftkv/common/status.h"
#include "raftpd/metadata/id_allocator.h"
#include "tradebridge/runtime/trading_runtime.h"
#include "trading_common/fixed_point.h"

#if TRADEBRIDGE_ENABLE_TELEMETRY
#include "telemetry/metrics_registry.h"
#endif

namespace {

constexpr trading::AccountId kBuyerAccount = 1;
constexpr trading::AccountId kSellerAccount = 2;
constexpr trading::SymbolId kSymbolId = 7;

class MemoryConfigClient final : public riskgate::RiskConfigKvClient {
 public:
  riskgate::ConfigKvGetStatus Get(std::string_view,
                                  std::string* value) override {
    if (!value_.has_value()) {
      return riskgate::ConfigKvGetStatus::kNotFound;
    }
    *value = *value_;
    return riskgate::ConfigKvGetStatus::kOk;
  }

  bool Put(std::string_view, std::string_view value) override {
    value_ = std::string(value);
    return true;
  }

 private:
  std::optional<std::string> value_;
};

class MemoryIdempotencyStore final : public oms::IdempotencyStore {
 public:
  oms::IdempotencyReadStatus Get(
      std::string_view key, std::string* value) override {
    std::lock_guard lock(mutex_);
    const auto iterator = values_.find(std::string(key));
    if (iterator == values_.end()) {
      return oms::IdempotencyReadStatus::kNotFound;
    }
    if (value != nullptr) {
      *value = iterator->second;
    }
    return oms::IdempotencyReadStatus::kFound;
  }

  oms::IdempotencyInsertStatus PutIfAbsent(
      std::string_view key, std::string_view value,
      std::string* existing_value) override {
    std::lock_guard lock(mutex_);
    const auto [iterator, inserted] =
        values_.emplace(std::string(key), std::string(value));
    if (!inserted && existing_value != nullptr) {
      *existing_value = iterator->second;
    }
    return inserted ? oms::IdempotencyInsertStatus::kInserted
                    : oms::IdempotencyInsertStatus::kAlreadyExists;
  }

 private:
  std::mutex mutex_;
  std::unordered_map<std::string, std::string> values_;
};

class MemoryIdReserver {
 public:
  raftkv::Status Reserve(std::uint32_t count,
                         std::uint64_t* first_id) {
    if (count == 0 || first_id == nullptr) {
      return raftkv::Status::InvalidArgument("invalid reservation");
    }
    *first_id = next_id_;
    next_id_ += count;
    return raftkv::Status::OK();
  }

 private:
  std::uint64_t next_id_{1};
};

class MemoryFeeProvider final : public oms::OrderFeeTermsProvider {
 public:
  std::optional<trading::OrderFeeTerms> Resolve(
      const trading::OrderCommand&) override {
    return trading::OrderFeeTerms{};
  }
};

class MemoryWorkingStore final : public oms::OrderWorkingStore {
 public:
  raftproxy::Task<oms::OrderCommitStatus> CommitWorking(
      const oms::WorkingOrderCommit&) override {
    {
      std::lock_guard lock(mutex_);
      ++commit_count_;
    }
    co_return oms::OrderCommitStatus::kCommitted;
  }

  std::uint64_t commit_count() const {
    std::lock_guard lock(mutex_);
    return commit_count_;
  }

 private:
  mutable std::mutex mutex_;
  std::uint64_t commit_count_{0};
};

class MemoryReportSink final : public oms::ReportTransactionSink {
 public:
  bool CommitOrderEvent(const oms::OrderEventCommit&) override {
    std::lock_guard lock(mutex_);
    ++committed_events_;
    return true;
  }

  bool SettleTrade(const oms::TradeSettlementRequest&) override {
    std::lock_guard lock(mutex_);
    ++settled_trades_;
    return true;
  }

  std::uint64_t committed_events() const {
    std::lock_guard lock(mutex_);
    return committed_events_;
  }

  std::uint64_t settled_trades() const {
    std::lock_guard lock(mutex_);
    return settled_trades_;
  }

 private:
  mutable std::mutex mutex_;
  std::uint64_t committed_events_{0};
  std::uint64_t settled_trades_{0};
};

class MemoryTradeIdAllocator final
    : public matchcore::TradeIdRangeAllocator {
 public:
  bool Acquire(std::size_t min_count,
               matchcore::TradeIdRange& output) override {
    if (min_count == 0) {
      return false;
    }
    output = {
        .first = next_id_,
        .last = next_id_ + min_count - 1,
    };
    next_id_ = output.last + 1;
    return true;
  }

 private:
  trading::TradeId next_id_{100'000};
};

riskgate::RiskConfig MakeRiskConfig() {
  riskgate::RiskConfig config;
  config.max_order_qty = 10'000;
  config.max_order_notional = 1'000'000'000'000;
  config.max_orders_per_sec = 10'000;
  config.max_cancels_per_sec = 10'000;
  config.max_cancel_ratio_bps = 10'000;
  config.min_cancel_ratio_samples = 10'000;
  config.price_cage_ratio_bps = 10'000;
  config.symbol_limits.emplace(
      kSymbolId,
      riskgate::SymbolLimitConfig{
          .prev_close_price = trading::ToFixedPrice(10.0),
          .upper_limit_price = trading::ToFixedPrice(11.0),
          .lower_limit_price = trading::ToFixedPrice(9.0),
          .tick_size = trading::kPriceTick,
      });
  return config;
}

struct Harness {
  explicit Harness(
      tradebridge::TradingRuntimeOptions options = {})
      : allocator_(
            [this](std::uint32_t count, std::uint64_t* first_id) {
              return reserver_.Reserve(count, first_id);
            },
            64),
        runtime_(config_client_, config_, idempotency_store_,
                 allocator_, fees_, working_, reports_, trade_ids_,
                 options) {}

  MemoryConfigClient config_client_;
  riskgate::RiskConfig config_{MakeRiskConfig()};
  MemoryIdempotencyStore idempotency_store_;
  MemoryIdReserver reserver_;
  raftpd::IdAllocator allocator_;
  MemoryFeeProvider fees_;
  MemoryWorkingStore working_;
  MemoryReportSink reports_;
  MemoryTradeIdAllocator trade_ids_;
  tradebridge::TradingRuntime runtime_;
};

struct CommandRecord {
  std::uint64_t req_id{0};
  trading::CmdType cmd_type{trading::CmdType::kNewOrder};
  trading::OrderType order_type{trading::OrderType::kLimit};
  trading::Side side{trading::Side::kBuy};
  trading::AccountId account_id{0};
  trading::OrderId order_id{0};
  oms::OrderPipelineStatus status{oms::OrderPipelineStatus::kInvalidRequest};
};

oms::OrderSubmitRequest NewOrder(
    std::uint64_t req_id, trading::AccountId account_id,
    trading::Side side, trading::OrderType order_type,
    trading::Price price) {
  return {
      .client_order_id = "client-" + std::to_string(req_id),
      .command =
          trading::OrderCommand{
              .req_id = req_id,
              .cmd_type = trading::CmdType::kNewOrder,
              .side = side,
              .order_type = order_type,
              .symbol_id = kSymbolId,
              .order_id = 0,
              .account_id = account_id,
              .price = price,
              .qty = 1,
              .timestamp_ns = req_id,
          },
  };
}

oms::OrderSubmitRequest CancelOrder(
    std::uint64_t req_id, trading::OrderId target_order_id,
    trading::AccountId account_id, trading::Side side,
    trading::Price price) {
  return {
      .client_order_id = {},
      .command =
          trading::OrderCommand{
              .req_id = req_id,
              .cmd_type = trading::CmdType::kCancelOrder,
              .side = side,
              .order_type = trading::OrderType::kLimit,
              .symbol_id = kSymbolId,
              .order_id = target_order_id,
              .account_id = account_id,
              .price = price,
              .qty = 1,
              .timestamp_ns = req_id,
          },
  };
}

CommandRecord ToRecord(const oms::OrderSubmitRequest& request) {
  return {
      .req_id = request.command.req_id,
      .cmd_type = request.command.cmd_type,
      .order_type = request.command.order_type,
      .side = request.command.side,
      .account_id = request.command.account_id,
      .order_id = request.command.order_id,
  };
}

bool WaitUntil(const std::function<bool()>& predicate,
               std::chrono::seconds timeout = std::chrono::seconds(20)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::yield();
  }
  return predicate();
}

std::optional<std::vector<oms::OrderPipelineResult>> RunWave(
    tradebridge::TradingRuntime& runtime,
    const std::vector<oms::OrderSubmitRequest>& requests,
    std::vector<CommandRecord>& records) {
  std::vector<std::future<oms::OrderPipelineResult>> futures;
  futures.reserve(requests.size());
  const std::size_t record_begin = records.size();
  for (const oms::OrderSubmitRequest& request : requests) {
    records.push_back(ToRecord(request));
    futures.push_back(runtime.Submit(request));
  }

  std::vector<oms::OrderPipelineResult> results;
  results.reserve(futures.size());
  for (std::size_t index = 0; index < futures.size(); ++index) {
    if (futures[index].wait_for(std::chrono::seconds(20)) !=
        std::future_status::ready) {
      return std::nullopt;
    }
    results.push_back(futures[index].get());
    records[record_begin + index].order_id = results.back().order_id;
    records[record_begin + index].status = results.back().status;
  }
  return results;
}

bool ExpectAccepted(const std::vector<oms::OrderPipelineResult>& results) {
  return std::all_of(
      results.begin(), results.end(),
      [](const oms::OrderPipelineResult& result) {
        return result.status == oms::OrderPipelineStatus::kAccepted;
      });
}

std::string ResultPath() {
  const char* configured = std::getenv("TRADEBRIDGE_RESULT_FILE");
  return configured == nullptr ? "tradebridge_f1_1_result.json"
                               : std::string(configured);
}

const char* StatusName(oms::OrderPipelineStatus status) {
  switch (status) {
    case oms::OrderPipelineStatus::kAccepted:
      return "accepted";
    case oms::OrderPipelineStatus::kRiskRejected:
      return "risk_rejected";
    case oms::OrderPipelineStatus::kInvalidRequest:
      return "invalid_request";
    case oms::OrderPipelineStatus::kIdempotencyError:
      return "idempotency_error";
    case oms::OrderPipelineStatus::kFeeTermsUnavailable:
      return "fee_terms_unavailable";
    case oms::OrderPipelineStatus::kInvalidRiskDecision:
      return "invalid_risk_decision";
    case oms::OrderPipelineStatus::kStoreError:
      return "store_error";
    case oms::OrderPipelineStatus::kPublishError:
      return "publish_error";
  }
  return "unknown";
}

void WriteResultFile(
    const std::vector<CommandRecord>& records,
    const tradebridge::TradingRuntimeStats& stats,
    const feedhub::L2Snapshot& l2,
    std::uint64_t working_commits,
    std::uint64_t committed_report_events,
    std::uint64_t settled_trades) {
  const std::filesystem::path path = ResultPath();
  std::error_code error;
  if (!path.parent_path().empty()) {
    std::filesystem::create_directories(path.parent_path(), error);
    ASSERT_FALSE(error) << error.message();
  }

  std::ofstream output(path);
  ASSERT_TRUE(output.is_open()) << path;
  const auto generated_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count();
  std::size_t accepted = 0;
  for (const CommandRecord& record : records) {
    if (record.status == oms::OrderPipelineStatus::kAccepted) {
      ++accepted;
    }
  }
  const bool passed =
      records.size() == 100 && accepted == records.size() &&
      stats.risk_decisions == 100 && stats.risk_completions == 100 &&
      stats.risk_completion_failures == 0 &&
      stats.oms_dispatch_failures == 0 && stats.feed_gaps == 0 &&
      stats.feed_overruns == 0 && l2.bid_count == 1 &&
      l2.ask_count == 0 && l2.bids[0].total_qty == 10;

  output << "{\n"
         << "  \"feature\": \"F1.1\",\n"
         << "  \"generated_unix_ms\": " << generated_ms << ",\n"
         << "  \"submitted_commands\": " << records.size() << ",\n"
         << "  \"accepted_commands\": " << accepted << ",\n"
         << "  \"working_commits\": " << working_commits << ",\n"
         << "  \"committed_report_events\": "
         << committed_report_events << ",\n"
         << "  \"settled_trades\": " << settled_trades << ",\n"
         << "  \"risk_decisions\": " << stats.risk_decisions << ",\n"
         << "  \"risk_completions\": " << stats.risk_completions << ",\n"
         << "  \"risk_completion_failures\": "
         << stats.risk_completion_failures << ",\n"
         << "  \"oms_reports\": " << stats.oms_reports << ",\n"
         << "  \"oms_dispatch_failures\": "
         << stats.oms_dispatch_failures << ",\n"
         << "  \"feed_frames\": " << stats.feed_frames << ",\n"
         << "  \"feed_trades\": " << stats.feed_trades << ",\n"
         << "  \"feed_gaps\": " << stats.feed_gaps << ",\n"
         << "  \"feed_overruns\": " << stats.feed_overruns << ",\n"
         << "  \"last_feed_seq_num\": " << stats.last_feed_seq_num
         << ",\n"
         << "  \"final_l2\": {\n"
         << "    \"symbol_id\": " << l2.symbol_id << ",\n"
         << "    \"bid_count\": " << l2.bid_count << ",\n"
         << "    \"ask_count\": " << l2.ask_count << ",\n"
         << "    \"best_bid_price\": "
         << (l2.bid_count == 0 ? 0 : l2.bids[0].price) << ",\n"
         << "    \"best_bid_qty\": "
         << (l2.bid_count == 0 ? 0 : l2.bids[0].total_qty) << "\n"
         << "  },\n"
         << "  \"commands\": [\n";
  for (std::size_t index = 0; index < records.size(); ++index) {
    const CommandRecord& record = records[index];
    output << "    {\"req_id\":" << record.req_id
           << ",\"cmd_type\":" << static_cast<int>(record.cmd_type)
           << ",\"order_type\":" << static_cast<int>(record.order_type)
           << ",\"side\":" << static_cast<int>(record.side)
           << ",\"account_id\":" << record.account_id
           << ",\"order_id\":" << record.order_id
           << ",\"status\":\"" << StatusName(record.status)
           << "\"}";
    output << (index + 1 == records.size() ? "\n" : ",\n");
  }
  output << "  ],\n"
         << "  \"result\": \"" << (passed ? "PASS" : "FAIL") << "\"\n"
         << "}\n";
  EXPECT_TRUE(passed);
}

TEST(TradingRuntimeTest, RoutesOneHundredMixedCommandsAndPersistsResult) {
  Harness harness;
  tradebridge::TradingRuntime& runtime = harness.runtime_;
  EXPECT_FALSE(runtime.IsRunning());

  auto pre_start = runtime.Submit(NewOrder(
      10'001, kBuyerAccount, trading::Side::kBuy,
      trading::OrderType::kLimit, trading::ToFixedPrice(10.0)));
  EXPECT_EQ(pre_start.get().status,
            oms::OrderPipelineStatus::kPublishError);

  ASSERT_TRUE(runtime.RegisterAccount(kBuyerAccount, 100'000'000'000));
  ASSERT_TRUE(runtime.RegisterAccount(kSellerAccount, 0));
  ASSERT_TRUE(runtime.SetAvailablePosition(kSellerAccount, kSymbolId, 100));
  ASSERT_TRUE(runtime.Start());
  EXPECT_TRUE(runtime.IsRunning());
  EXPECT_FALSE(runtime.Start());

  std::vector<CommandRecord> records;
  records.reserve(100);

  std::vector<oms::OrderSubmitRequest> sell_wave;
  for (std::uint64_t req_id = 1; req_id <= 20; ++req_id) {
    sell_wave.push_back(NewOrder(
        req_id, kSellerAccount, trading::Side::kSell,
        trading::OrderType::kLimit, trading::ToFixedPrice(10.5)));
  }
  const auto sell_results = RunWave(runtime, sell_wave, records);
  ASSERT_TRUE(sell_results.has_value());
  EXPECT_TRUE(ExpectAccepted(*sell_results));
  ASSERT_TRUE(WaitUntil([&runtime] {
    const auto snapshot = runtime.GetL2Snapshot(kSymbolId);
    return snapshot.has_value() && snapshot->ask_count == 1 &&
           snapshot->asks[0].total_qty == 20;
  }));

  std::vector<oms::OrderSubmitRequest> sell_cancels;
  for (std::size_t index = 0; index < 10; ++index) {
    sell_cancels.push_back(CancelOrder(
        21 + index, (*sell_results)[index].order_id, kSellerAccount,
        trading::Side::kSell, trading::ToFixedPrice(10.5)));
  }
  const auto sell_cancel_results =
      RunWave(runtime, sell_cancels, records);
  ASSERT_TRUE(sell_cancel_results.has_value());
  EXPECT_TRUE(ExpectAccepted(*sell_cancel_results));
  ASSERT_TRUE(WaitUntil([&runtime] {
    const auto snapshot = runtime.GetL2Snapshot(kSymbolId);
    return snapshot.has_value() && snapshot->ask_count == 1 &&
           snapshot->asks[0].total_qty == 10;
  }));

  std::vector<oms::OrderSubmitRequest> ioc_wave;
  for (std::uint64_t req_id = 31; req_id <= 35; ++req_id) {
    ioc_wave.push_back(NewOrder(
        req_id, kBuyerAccount, trading::Side::kBuy,
        trading::OrderType::kIOC, trading::ToFixedPrice(10.5)));
  }
  const auto ioc_results = RunWave(runtime, ioc_wave, records);
  ASSERT_TRUE(ioc_results.has_value());
  EXPECT_TRUE(ExpectAccepted(*ioc_results));

  std::vector<oms::OrderSubmitRequest> fok_wave;
  for (std::uint64_t req_id = 36; req_id <= 40; ++req_id) {
    fok_wave.push_back(NewOrder(
        req_id, kBuyerAccount, trading::Side::kBuy,
        trading::OrderType::kFOK, trading::ToFixedPrice(10.5)));
  }
  const auto fok_results = RunWave(runtime, fok_wave, records);
  ASSERT_TRUE(fok_results.has_value());
  EXPECT_TRUE(ExpectAccepted(*fok_results));

  std::vector<oms::OrderSubmitRequest> buy_wave;
  for (std::uint64_t req_id = 41; req_id <= 50; ++req_id) {
    buy_wave.push_back(NewOrder(
        req_id, kBuyerAccount, trading::Side::kBuy,
        trading::OrderType::kLimit, trading::ToFixedPrice(10.4)));
  }
  const auto buy_results = RunWave(runtime, buy_wave, records);
  ASSERT_TRUE(buy_results.has_value());
  EXPECT_TRUE(ExpectAccepted(*buy_results));

  std::vector<oms::OrderSubmitRequest> buy_cancels;
  for (std::size_t index = 0; index < 10; ++index) {
    buy_cancels.push_back(CancelOrder(
        51 + index, (*buy_results)[index].order_id, kBuyerAccount,
        trading::Side::kBuy, trading::ToFixedPrice(10.4)));
  }
  const auto buy_cancel_results =
      RunWave(runtime, buy_cancels, records);
  ASSERT_TRUE(buy_cancel_results.has_value());
  EXPECT_TRUE(ExpectAccepted(*buy_cancel_results));

  std::vector<oms::OrderSubmitRequest> market_sell_wave;
  for (std::uint64_t req_id = 61; req_id <= 70; ++req_id) {
    market_sell_wave.push_back(NewOrder(
        req_id, kSellerAccount, trading::Side::kSell,
        trading::OrderType::kMarket, 0));
  }
  const auto market_sell_results =
      RunWave(runtime, market_sell_wave, records);
  ASSERT_TRUE(market_sell_results.has_value());
  EXPECT_TRUE(ExpectAccepted(*market_sell_results));

  std::vector<oms::OrderSubmitRequest> late_sell_wave;
  for (std::uint64_t req_id = 71; req_id <= 80; ++req_id) {
    late_sell_wave.push_back(NewOrder(
        req_id, kSellerAccount, trading::Side::kSell,
        trading::OrderType::kLimit, trading::ToFixedPrice(10.6)));
  }
  const auto late_sell_results =
      RunWave(runtime, late_sell_wave, records);
  ASSERT_TRUE(late_sell_results.has_value());
  EXPECT_TRUE(ExpectAccepted(*late_sell_results));

  std::vector<oms::OrderSubmitRequest> late_cancels;
  for (std::size_t index = 0; index < 10; ++index) {
    late_cancels.push_back(CancelOrder(
        81 + index, (*late_sell_results)[index].order_id,
        kSellerAccount, trading::Side::kSell,
        trading::ToFixedPrice(10.6)));
  }
  const auto late_cancel_results =
      RunWave(runtime, late_cancels, records);
  ASSERT_TRUE(late_cancel_results.has_value());
  EXPECT_TRUE(ExpectAccepted(*late_cancel_results));

  std::vector<oms::OrderSubmitRequest> final_buy_wave;
  for (std::uint64_t req_id = 91; req_id <= 100; ++req_id) {
    final_buy_wave.push_back(NewOrder(
        req_id, kBuyerAccount, trading::Side::kBuy,
        trading::OrderType::kLimit, trading::ToFixedPrice(10.7)));
  }
  const auto final_buy_results =
      RunWave(runtime, final_buy_wave, records);
  ASSERT_TRUE(final_buy_results.has_value());
  EXPECT_TRUE(ExpectAccepted(*final_buy_results));

  runtime.Shutdown();
  runtime.Shutdown();
  EXPECT_FALSE(runtime.IsRunning());

  auto after_stop = runtime.Submit(NewOrder(
      10'002, kBuyerAccount, trading::Side::kBuy,
      trading::OrderType::kLimit, trading::ToFixedPrice(10.0)));
  EXPECT_EQ(after_stop.get().status,
            oms::OrderPipelineStatus::kPublishError);

  ASSERT_EQ(records.size(), 100U);
  const tradebridge::TradingRuntimeStats stats = runtime.Stats();
  const auto final_l2 = runtime.GetL2Snapshot(kSymbolId);
  ASSERT_TRUE(final_l2.has_value());
  EXPECT_EQ(final_l2->bid_count, 1U);
  EXPECT_EQ(final_l2->ask_count, 0U);
  EXPECT_EQ(final_l2->bids[0].price, trading::ToFixedPrice(10.7));
  EXPECT_EQ(final_l2->bids[0].total_qty, 10);
  EXPECT_EQ(harness.working_.commit_count(), 70U);
  EXPECT_GE(harness.reports_.committed_events(), 100U);
  EXPECT_GE(harness.reports_.settled_trades(), 10U);
  EXPECT_EQ(stats.risk_decisions, 100U);
  EXPECT_EQ(stats.risk_completions, 100U);
  EXPECT_EQ(stats.risk_completion_failures, 0U);
  EXPECT_GE(stats.oms_reports, 100U);
  EXPECT_EQ(stats.oms_dispatch_failures, 0U);
  EXPECT_GT(stats.feed_frames, 0U);
  EXPECT_GE(stats.feed_trades, 10U);
  EXPECT_EQ(stats.feed_gaps, 0U);
  EXPECT_EQ(stats.feed_overruns, 0U);

  WriteResultFile(
      records, stats, *final_l2, harness.working_.commit_count(),
      harness.reports_.committed_events(),
      harness.reports_.settled_trades());
}

TEST(TradingRuntimeTest, RoutesFeedThroughLoopbackTcp) {
  tradebridge::TradingRuntimeOptions options;
  options.feed_transport = tradebridge::FeedBridgeMode::kLoopbackTcp;
  Harness harness(options);
  tradebridge::TradingRuntime& runtime = harness.runtime_;
  ASSERT_TRUE(runtime.RegisterAccount(kBuyerAccount, 100'000'000'000));
  ASSERT_TRUE(runtime.Start());

  auto result = runtime.Submit(NewOrder(
      20'001, kBuyerAccount, trading::Side::kBuy,
      trading::OrderType::kLimit, trading::ToFixedPrice(10.0)));
  ASSERT_EQ(result.get().status, oms::OrderPipelineStatus::kAccepted);
  ASSERT_TRUE(WaitUntil([&runtime] {
    const auto snapshot = runtime.GetL2Snapshot(kSymbolId);
    return snapshot.has_value() && snapshot->bid_count == 1 &&
           snapshot->bids[0].total_qty == 1;
  }));

  runtime.Shutdown();
  const tradebridge::TradingRuntimeStats stats = runtime.Stats();
  EXPECT_EQ(stats.feed_frames, 1U);
  EXPECT_EQ(stats.feed_gaps, 0U);
  EXPECT_EQ(stats.feed_overruns, 0U);
}

TEST(TradingRuntimeTest, TelemetryOptionsAndExportLatencyReport) {
  // 默认关闭观测时，导出延迟报告为空操作。
  {
    Harness harness;
    std::ostringstream oss;
    harness.runtime_.ExportLatencyReport(oss);
    EXPECT_TRUE(oss.str().empty());
  }

  // 配置 telemetry 选项时，ON 模式导出空直方图报告，OFF 模式保持安全空操作。
  {
    tradebridge::TradingRuntimeOptions options;
    options.telemetry.enable_latency_tracking = true;
    options.telemetry.use_rdtsc = true;
#if TRADEBRIDGE_ENABLE_TELEMETRY
    telemetry::MetricsRegistry metrics;
    options.telemetry.metrics = &metrics;
#endif
    Harness harness(options);
    std::ostringstream oss;
    harness.runtime_.ExportLatencyReport(oss);
#if TRADEBRIDGE_ENABLE_TELEMETRY
    const std::string report = oss.str();
    EXPECT_NE(report.find("T_risk"), std::string::npos);
    EXPECT_NE(report.find("T_match"), std::string::npos);
    EXPECT_NE(report.find("T_e2e"), std::string::npos);
#else
    EXPECT_TRUE(oss.str().empty());
#endif
  }
}

#if TRADEBRIDGE_ENABLE_TELEMETRY
TEST(TradingRuntimeTest, OptionalThreadTuningDegradesGracefully) {
  {
    tradebridge::TradingRuntimeOptions options;
    EXPECT_FALSE(options.telemetry.lock_memory);
    EXPECT_FALSE(options.telemetry.pin_threads);
    EXPECT_EQ(options.telemetry.base_core_id, -1);
    EXPECT_EQ(options.telemetry.realtime_priority, 0);

    Harness harness(options);
    tradebridge::TradingRuntime& runtime = harness.runtime_;
    ASSERT_TRUE(runtime.RegisterAccount(
        kBuyerAccount, 100'000'000'000));
    ASSERT_TRUE(runtime.Start());
    EXPECT_EQ(
        runtime
            .Submit(NewOrder(
                30'001, kBuyerAccount, trading::Side::kBuy,
                trading::OrderType::kLimit,
                trading::ToFixedPrice(10.0)))
            .get()
            .status,
        oms::OrderPipelineStatus::kAccepted);
    runtime.Shutdown();
    EXPECT_FALSE(runtime.IsRunning());
  }

  {
    tradebridge::TradingRuntimeOptions options;
    options.telemetry.pin_threads = true;
    options.telemetry.base_core_id = 0;
    options.telemetry.lock_memory = true;
    options.telemetry.realtime_priority = 20;

    Harness harness(options);
    tradebridge::TradingRuntime& runtime = harness.runtime_;
    ASSERT_TRUE(runtime.RegisterAccount(
        kBuyerAccount, 100'000'000'000));
    ASSERT_TRUE(runtime.Start());
    EXPECT_EQ(
        runtime
            .Submit(NewOrder(
                30'002, kBuyerAccount, trading::Side::kBuy,
                trading::OrderType::kLimit,
                trading::ToFixedPrice(10.0)))
            .get()
            .status,
        oms::OrderPipelineStatus::kAccepted);
    runtime.Shutdown();
    EXPECT_FALSE(runtime.IsRunning());
  }
}

TEST(TradingRuntimeTest, OmsIngressEgressLatencyAndMetrics) {
  telemetry::MetricsRegistry metrics;
  tradebridge::TradingRuntimeOptions options;
  options.telemetry.metrics = &metrics;
  options.telemetry.enable_latency_tracking = true;
  options.telemetry.use_rdtsc = false;

  Harness harness(options);
  tradebridge::TradingRuntime& runtime = harness.runtime_;
  ASSERT_TRUE(runtime.RegisterAccount(kBuyerAccount, 100'000'000'000));
  ASSERT_TRUE(runtime.RegisterAccount(kSellerAccount, 0));
  ASSERT_TRUE(runtime.SetAvailablePosition(kSellerAccount, kSymbolId, 100));
  ASSERT_TRUE(runtime.Start());

  constexpr std::size_t kOrderCount = 12;
  std::vector<std::future<oms::OrderPipelineResult>> futures;
  futures.reserve(kOrderCount);
  for (std::uint64_t req_id = 1; req_id <= kOrderCount; ++req_id) {
    const bool is_sell = (req_id % 2 == 1);
    futures.push_back(runtime.Submit(NewOrder(
        req_id, is_sell ? kSellerAccount : kBuyerAccount,
        is_sell ? trading::Side::kSell : trading::Side::kBuy,
        trading::OrderType::kLimit, trading::ToFixedPrice(10.0))));
  }

  for (auto& future : futures) {
    ASSERT_EQ(future.wait_for(std::chrono::seconds(20)),
              std::future_status::ready);
    const oms::OrderPipelineResult result = future.get();
    EXPECT_EQ(result.status, oms::OrderPipelineStatus::kAccepted);
    EXPECT_GT(result.meta.ts_ingress_ns, 0U);
    EXPECT_GE(result.meta.ts_egress_ns, result.meta.ts_ingress_ns);
  }

  runtime.Shutdown();

  std::ostringstream oss;
  runtime.ExportLatencyReport(oss);
  const std::string report = oss.str();
  EXPECT_NE(report.find("| T_e2e | " + std::to_string(kOrderCount) + " |"),
            std::string::npos)
      << report;

  const std::string prometheus = metrics.ExportPrometheus();
  EXPECT_NE(prometheus.find(
                "tradeengine_module_events_total{module=\"oms\"} " +
                std::to_string(kOrderCount) + "\n"),
            std::string::npos)
      << prometheus;
  EXPECT_NE(prometheus.find("tradeengine_queue_depth{module=\"oms\"} 0\n"),
            std::string::npos)
      << prometheus;
  EXPECT_EQ(metrics.LatencySampleCount(telemetry::MetricsLatency::kEndToEnd),
            kOrderCount);
}

TEST(TradingRuntimeTest, FullPipelineTelemetryHooksAndRiskRejections) {
  telemetry::MetricsRegistry metrics;
  tradebridge::TradingRuntimeOptions options;
  options.telemetry.metrics = &metrics;
  options.telemetry.enable_latency_tracking = true;
  options.telemetry.use_rdtsc = false;

  Harness harness(options);
  tradebridge::TradingRuntime& runtime = harness.runtime_;
  ASSERT_TRUE(runtime.RegisterAccount(kBuyerAccount, 100'000'000'000));
  ASSERT_TRUE(runtime.RegisterAccount(kSellerAccount, 0));
  ASSERT_TRUE(runtime.SetAvailablePosition(kSellerAccount, kSymbolId, 100));
  ASSERT_TRUE(runtime.Start());

  constexpr std::size_t kAcceptedCount = 10;
  constexpr std::size_t kRejectedCount = 4;
  std::vector<std::future<oms::OrderPipelineResult>> futures;
  futures.reserve(kAcceptedCount + kRejectedCount);

  for (std::uint64_t req_id = 1; req_id <= kAcceptedCount; ++req_id) {
    const bool is_sell = (req_id % 2 == 1);
    futures.push_back(runtime.Submit(NewOrder(
        req_id, is_sell ? kSellerAccount : kBuyerAccount,
        is_sell ? trading::Side::kSell : trading::Side::kBuy,
        trading::OrderType::kLimit, trading::ToFixedPrice(10.0))));
  }

  // 提交超出涨停价（11.0）的限价买单，触发 RiskGate 拒单。
  for (std::uint64_t index = 0; index < kRejectedCount; ++index) {
    futures.push_back(runtime.Submit(NewOrder(
        100 + index, kBuyerAccount, trading::Side::kBuy,
        trading::OrderType::kLimit, trading::ToFixedPrice(12.0))));
  }

  for (std::size_t index = 0; index < futures.size(); ++index) {
    ASSERT_EQ(futures[index].wait_for(std::chrono::seconds(20)),
              std::future_status::ready);
    const oms::OrderPipelineResult result = futures[index].get();
    if (index < kAcceptedCount) {
      EXPECT_EQ(result.status, oms::OrderPipelineStatus::kAccepted);
    } else {
      EXPECT_EQ(result.status, oms::OrderPipelineStatus::kRiskRejected);
    }
  }

  runtime.Shutdown();

  const std::size_t total_decisions = kAcceptedCount + kRejectedCount;
  EXPECT_EQ(metrics.LatencySampleCount(telemetry::MetricsLatency::kRisk),
            total_decisions);
  EXPECT_GE(metrics.LatencySampleCount(telemetry::MetricsLatency::kMatch),
            kAcceptedCount);
  EXPECT_EQ(metrics.LatencySampleCount(telemetry::MetricsLatency::kEndToEnd),
            total_decisions);

  std::ostringstream oss;
  runtime.ExportLatencyReport(oss);
  const std::string report = oss.str();
  EXPECT_NE(report.find("| T_risk | " + std::to_string(total_decisions) + " |"),
            std::string::npos)
      << report;
  EXPECT_NE(report.find("| T_match | "), std::string::npos) << report;
  EXPECT_EQ(report.find("| T_match | 0 |"), std::string::npos) << report;
  EXPECT_NE(report.find("| T_e2e | " + std::to_string(total_decisions) + " |"),
            std::string::npos)
      << report;

  const std::string prometheus = metrics.ExportPrometheus();
  EXPECT_NE(prometheus.find(
                "tradeengine_module_events_total{module=\"riskgate\"} " +
                std::to_string(total_decisions) + "\n"),
            std::string::npos)
      << prometheus;
  EXPECT_EQ(prometheus.find(
                "tradeengine_module_events_total{module=\"matchcore\"} 0\n"),
            std::string::npos)
      << prometheus;
  EXPECT_NE(prometheus.find(
                "tradeengine_module_events_total{module=\"matchcore\"} "),
            std::string::npos)
      << prometheus;
  EXPECT_EQ(prometheus.find(
                "tradeengine_module_events_total{module=\"feedhub\"} 0\n"),
            std::string::npos)
      << prometheus;
  EXPECT_NE(prometheus.find(
                "tradeengine_module_events_total{module=\"feedhub\"} "),
            std::string::npos)
      << prometheus;
  EXPECT_NE(prometheus.find(
                "tradeengine_risk_decisions_total " +
                std::to_string(total_decisions) + "\n"),
            std::string::npos)
      << prometheus;
  EXPECT_NE(prometheus.find(
                "tradeengine_risk_rejections_total " +
                std::to_string(kRejectedCount) + "\n"),
            std::string::npos)
      << prometheus;
}
#endif

}  // namespace
