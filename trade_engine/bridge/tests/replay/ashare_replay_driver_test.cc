#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "raftkv/common/status.h"
#include "raftpd/metadata/id_allocator.h"
#include "tradebridge/replay/ashare_replay_driver.h"

namespace {

using namespace std::chrono_literals;

constexpr trading::AccountId kBuyerAccount = 1;
constexpr trading::AccountId kSellerAccount = 2;
constexpr trading::AccountId kUnderfundedAccount = 3;
constexpr trading::SymbolId kSymbolId = 7;

class MemoryDailyBarSource final : public trading::IDailyBarSource {
 public:
  bool LoadDailyBars(
      std::string_view stock_code,
      std::chrono::year_month_day start_date,
      std::chrono::year_month_day end_date,
      std::vector<trading::DailyBarRecord>* bars) override {
    if (bars == nullptr || !start_date.ok() || !end_date.ok() ||
        start_date > end_date) {
      return false;
    }
    received_code_ = std::string(stock_code);
    bars->clear();
    for (const trading::DailyBarRecord& record : records_) {
      if (record.stock_code == stock_code &&
          record.trade_date >= start_date &&
          record.trade_date <= end_date) {
        bars->push_back(record);
      }
    }
    return true;
  }

  std::string received_code_;
  std::vector<trading::DailyBarRecord> records_;
};

class MemoryConfigClient final : public riskgate::RiskConfigKvClient {
 public:
  riskgate::ConfigKvGetStatus Get(
      std::string_view,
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
    co_return oms::OrderCommitStatus::kCommitted;
  }
};

class MemoryReportSink final : public oms::ReportTransactionSink {
 public:
  bool CommitOrderEvent(const oms::OrderEventCommit&) override {
    return true;
  }

  bool SettleTrade(const oms::TradeSettlementRequest&) override {
    return true;
  }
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

struct Harness {
  Harness()
      : allocator_(
            [this](std::uint32_t count, std::uint64_t* first_id) {
              return reserver_.Reserve(count, first_id);
            },
            64),
        runtime_(config_client_, risk_config_, idempotency_store_,
                 allocator_, fees_, working_, reports_, trade_ids_,
                 {.initial_session_phase =
                      trading::SessionPhase::kPreOpen}) {}

  MemoryConfigClient config_client_;
  riskgate::RiskConfig risk_config_;
  MemoryIdempotencyStore idempotency_store_;
  MemoryIdReserver reserver_;
  raftpd::IdAllocator allocator_;
  MemoryFeeProvider fees_;
  MemoryWorkingStore working_;
  MemoryReportSink reports_;
  MemoryTradeIdAllocator trade_ids_;
  tradebridge::TradingRuntime runtime_;
};

trading::DailyBarRecord MakeBar(
    std::string code, std::chrono::year_month_day date,
    trading::Price open, trading::Price high, trading::Price low,
    trading::Price close, trading::Qty volume) {
  return {
      .stock_code = std::move(code),
      .trade_date = date,
      .open = open,
      .high = high,
      .low = low,
      .close = close,
      .volume = volume,
      .vwap = close,
  };
}

void AddTwoBars(
    MemoryDailyBarSource& source, std::string code,
    trading::Price first_close, trading::Price second_close,
    trading::Qty volume = 1'000'000) {
  source.records_.push_back(MakeBar(
      code, std::chrono::year{2026} / 9 / 21, first_close,
      first_close, first_close, first_close, volume));
  source.records_.push_back(MakeBar(
      code, std::chrono::year{2026} / 9 / 22, second_close,
      second_close + trading::ToFixedPrice(0.5),
      second_close - trading::ToFixedPrice(0.2), second_close,
      volume));
}

tradebridge::AShareReplayOptions MakeOptions(
    trading::SymbolId symbol_id = kSymbolId) {
  return {
      .database_path = {},
      .start_date = std::chrono::year{2026} / 9 / 21,
      .end_date = std::chrono::year{2026} / 9 / 22,
      .instruments =
          {
              {
                  .stock_code = "SH600000",
                  .symbol_id = symbol_id,
                  .limit_rate = std::nullopt,
              },
          },
      .buyer_account_id = kBuyerAccount,
      .seller_account_id = kSellerAccount,
      .self_trade_account_id = kBuyerAccount,
      .underfunded_account_id = kUnderfundedAccount,
      .first_req_id = 1'000'000,
  };
}

std::string ResultPath() {
  const char* configured =
      std::getenv("TRADEBRIDGE_F2_1_RESULT_FILE");
  return configured == nullptr || *configured == '\0'
             ? "tradebridge_f2_1_result.json"
             : configured;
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

const char* RejectReasonName(trading::RejectReason reason) {
  switch (reason) {
    case trading::RejectReason::kNone:
      return "none";
    case trading::RejectReason::kInvalidOrder:
      return "invalid_order";
    case trading::RejectReason::kPriceOutsideLimit:
      return "price_outside_limit";
    case trading::RejectReason::kInsufficientFunds:
      return "insufficient_funds";
    case trading::RejectReason::kInsufficientPosition:
      return "insufficient_position";
    case trading::RejectReason::kRateLimited:
      return "rate_limited";
    case trading::RejectReason::kSelfTrade:
      return "self_trade";
    case trading::RejectReason::kSystemUnavailable:
      return "system_unavailable";
  }
  return "unknown";
}

void WriteResultFile(const tradebridge::AShareReplayReport& report,
                     const std::string& source_kind) {
  const std::filesystem::path path = ResultPath();
  std::error_code error;
  if (!path.parent_path().empty()) {
    std::filesystem::create_directories(path.parent_path(), error);
    ASSERT_FALSE(error) << error.message();
  }
  std::ofstream output(path);
  ASSERT_TRUE(output.is_open()) << path;
  output << "{\n"
         << "  \"feature\": \"F2.1\",\n"
         << "  \"source\": \"" << source_kind << "\",\n"
         << "  \"bars_loaded\": " << report.bars_loaded << ",\n"
         << "  \"orders_generated\": " << report.orders_generated
         << ",\n"
         << "  \"orders_accepted\": " << report.orders_accepted
         << ",\n"
         << "  \"orders_rejected\": " << report.orders_rejected
         << ",\n"
         << "  \"unexpected_results\": "
         << report.unexpected_results << ",\n"
         << "  \"session_transitions\": "
         << report.session_transitions << ",\n"
         << "  \"auctions\": " << report.auctions.size() << ",\n"
         << "  \"orders\": [\n";
  for (std::size_t index = 0; index < report.results.size(); ++index) {
    const tradebridge::AShareReplayOrderResult& result =
        report.results[index];
    output << "    {\"scenario\":\""
           << tradebridge::AShareReplayScenarioName(result.scenario)
           << "\",\"order_id\":" << result.order_id
           << ",\"status\":\"" << StatusName(result.status)
           << "\",\"reject_reason\":\""
           << RejectReasonName(result.reject_reason)
           << "\",\"as_expected\":"
           << (result.as_expected ? "true" : "false") << "}";
    output << (index + 1 == report.results.size() ? "\n" : ",\n");
  }
  output << "  ],\n"
         << "  \"result\": \"" << (report.ok() ? "PASS" : "FAIL")
         << "\"\n"
         << "}\n";
}

TEST(AShareReplayDriverTest, LoadsBarsAndBuildsTenPercentLimits) {
  MemoryDailyBarSource source;
  AddTwoBars(source, "SH600000", trading::ToFixedPrice(10.0),
             trading::ToFixedPrice(10.2));
  tradebridge::AShareReplayDriver driver(MakeOptions(), source);

  ASSERT_TRUE(driver.Load()) << driver.error();
  EXPECT_EQ(source.received_code_, "SH600000");
  ASSERT_EQ(driver.bars().size(), 1U);
  EXPECT_EQ(driver.bars().front().trade_date,
            std::chrono::year{2026} / 9 / 22);
  EXPECT_EQ(driver.bars().front().prev_close,
            trading::ToFixedPrice(10.0));

  const riskgate::RiskConfig config = driver.BuildRiskConfig();
  ASSERT_TRUE(config.IsValid());
  const auto limit = config.symbol_limits.find(kSymbolId);
  ASSERT_NE(limit, config.symbol_limits.end());
  EXPECT_EQ(limit->second.prev_close_price,
            trading::ToFixedPrice(10.0));
  EXPECT_EQ(limit->second.upper_limit_price,
            trading::ToFixedPrice(11.0));
  EXPECT_EQ(limit->second.lower_limit_price,
            trading::ToFixedPrice(9.0));
  EXPECT_EQ(config.price_cage_ratio_bps, 700U);
}

TEST(AShareReplayDriverTest, InfersTwentyPercentForChiNext) {
  MemoryDailyBarSource source;
  AddTwoBars(source, "SZ300001", trading::ToFixedPrice(20.0),
             trading::ToFixedPrice(20.4));
  tradebridge::AShareReplayOptions options = MakeOptions(300001);
  options.instruments.front().stock_code = "SZ300001";
  tradebridge::AShareReplayDriver driver(options, source);

  ASSERT_TRUE(driver.Load()) << driver.error();
  const riskgate::RiskConfig config = driver.BuildRiskConfig();
  const auto limit = config.symbol_limits.find(300001);
  ASSERT_NE(limit, config.symbol_limits.end());
  EXPECT_EQ(limit->second.upper_limit_price,
            trading::ToFixedPrice(24.0));
  EXPECT_EQ(limit->second.lower_limit_price,
            trading::ToFixedPrice(16.0));
}

TEST(AShareReplayDriverTest, RequiresPreviousTradingDay) {
  MemoryDailyBarSource source;
  source.records_.push_back(MakeBar(
      "SH600000", std::chrono::year{2026} / 9 / 22,
      trading::ToFixedPrice(10.1), trading::ToFixedPrice(10.5),
      trading::ToFixedPrice(9.8), trading::ToFixedPrice(10.2),
      1'000'000));
  tradebridge::AShareReplayDriver driver(MakeOptions(), source);

  EXPECT_FALSE(driver.Load());
  EXPECT_FALSE(driver.error().empty());
}

TEST(AShareReplayDriverTest, GeneratesAllRequiredScenarios) {
  MemoryDailyBarSource source;
  AddTwoBars(source, "SH600000", trading::ToFixedPrice(10.0),
             trading::ToFixedPrice(10.2));
  tradebridge::AShareReplayDriver driver(MakeOptions(), source);
  ASSERT_TRUE(driver.Load()) << driver.error();

  const std::vector<tradebridge::AShareReplayOrder> orders =
      driver.BuildOrders();
  ASSERT_EQ(orders.size(), 11U);
  EXPECT_TRUE(orders[3].cancel_target_index.has_value());
  EXPECT_EQ(*orders[3].cancel_target_index, 2U);
  EXPECT_EQ(orders[3].command.cmd_type,
            trading::CmdType::kCancelOrder);
  EXPECT_EQ(orders[4].command.order_type,
            trading::OrderType::kIOC);
  EXPECT_EQ(orders[6].command.order_type,
            trading::OrderType::kFOK);
  EXPECT_EQ(orders[8].expected_reject_reason,
            trading::RejectReason::kSelfTrade);
  EXPECT_EQ(orders[9].expected_reject_reason,
            trading::RejectReason::kPriceOutsideLimit);
  EXPECT_EQ(orders[10].expected_reject_reason,
            trading::RejectReason::kInsufficientFunds);
}

TEST(AShareReplayDriverTest, ReplaysMixedOrdersThroughRiskGate) {
  MemoryDailyBarSource source;
  AddTwoBars(source, "SH600000", trading::ToFixedPrice(10.0),
             trading::ToFixedPrice(10.2));
  tradebridge::AShareReplayDriver driver(MakeOptions(), source);
  ASSERT_TRUE(driver.Load()) << driver.error();

  Harness harness;
  ASSERT_TRUE(driver.ApplyRiskConfig(harness.runtime_));
  ASSERT_TRUE(harness.runtime_.RegisterAccount(
      kBuyerAccount, 100'000'000'000));
  ASSERT_TRUE(harness.runtime_.RegisterAccount(
      kSellerAccount, 100'000'000'000));
  ASSERT_TRUE(harness.runtime_.RegisterAccount(
      kUnderfundedAccount, 0));
  ASSERT_TRUE(harness.runtime_.SetAvailablePosition(
      kBuyerAccount, kSymbolId, 10'000));
  ASSERT_TRUE(harness.runtime_.SetAvailablePosition(
      kSellerAccount, kSymbolId, 50'000));
  ASSERT_TRUE(harness.runtime_.Start());

  const tradebridge::AShareReplayReport report =
      driver.Replay(harness.runtime_);
  harness.runtime_.Shutdown();

  EXPECT_EQ(report.bars_loaded, 1U);
  EXPECT_EQ(report.orders_generated, 16U);
  EXPECT_EQ(report.orders_accepted, 13U);
  EXPECT_EQ(report.orders_rejected, 3U);
  EXPECT_EQ(report.unexpected_results, 0U);
  EXPECT_EQ(report.session_transitions, 5U);
  EXPECT_EQ(report.auctions.size(), 2U);
  EXPECT_TRUE(report.lifecycle_ok);
  EXPECT_EQ(report.unexpected_auctions, 0U);
  ASSERT_EQ(report.results.size(), 16U);
  EXPECT_EQ(report.results[10].reject_reason,
            trading::RejectReason::kSelfTrade);
  EXPECT_EQ(report.results[11].reject_reason,
            trading::RejectReason::kPriceOutsideLimit);
  EXPECT_EQ(report.results[12].reject_reason,
            trading::RejectReason::kInsufficientFunds);
  EXPECT_TRUE(report.ok());
  WriteResultFile(report, "memory_daily_bar_source");
}

TEST(AShareReplayDriverTest, LoadsRealDuckDbDailyBars) {
  const std::filesystem::path database =
      "/home/hanwen/quant/data/databases/quant.duckdb";
  if (!std::filesystem::exists(database)) {
    GTEST_SKIP() << "DuckDB 数据库不存在: " << database;
  }

  tradebridge::AShareReplayOptions options = MakeOptions(600000);
  options.database_path = database;
  options.start_date = std::chrono::year{2026} / 9 / 21;
  options.end_date = std::chrono::year{2026} / 9 / 30;
  tradebridge::AShareReplayDriver driver(options);

  ASSERT_TRUE(driver.Load()) << driver.error();
  ASSERT_EQ(driver.bars().size(), 1U);
  EXPECT_EQ(driver.bars().front().trade_date,
            std::chrono::year{2026} / 9 / 30);
  const riskgate::RiskConfig config = driver.BuildRiskConfig();
  const auto limit = config.symbol_limits.find(600000);
  ASSERT_NE(limit, config.symbol_limits.end());
  EXPECT_GT(limit->second.upper_limit_price,
            limit->second.prev_close_price);
  EXPECT_LT(limit->second.lower_limit_price,
            limit->second.prev_close_price);
}

}  // namespace
