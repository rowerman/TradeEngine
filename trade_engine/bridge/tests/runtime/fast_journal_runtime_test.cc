#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "event_bus/shm_journal.h"
#include "raftkv/common/status.h"
#include "raftpd/metadata/id_allocator.h"
#include "tradebridge/runtime/trading_runtime.h"
#include "trading_common/fixed_point.h"

namespace {

constexpr trading::AccountId kBuyerAccount = 1;
constexpr trading::SymbolId kSymbolId = 7;
constexpr std::size_t kOrderCount = 256;
constexpr std::size_t kJournalCapacity = 1024;
constexpr std::size_t kPersistenceBatchSize = 32;

class TimedWorkingStore final : public oms::OrderWorkingStore {
 public:
  explicit TimedWorkingStore(std::chrono::milliseconds delay)
      : delay_(delay) {}

  raftproxy::Task<oms::OrderCommitStatus> CommitWorking(
      const oms::WorkingOrderCommit& commit) override {
    std::this_thread::sleep_for(delay_);
    Record(&commit, 1);
    co_return oms::OrderCommitStatus::kCommitted;
  }

  raftproxy::Task<oms::OrderCommitStatus> CommitWorkingBatch(
      std::span<const oms::WorkingOrderCommit> commits) override {
    std::this_thread::sleep_for(delay_);
    Record(commits.data(), commits.size());
    co_return oms::OrderCommitStatus::kCommitted;
  }

  std::vector<trading::OrderId> order_ids() const {
    std::lock_guard lock(mutex_);
    return order_ids_;
  }

  std::vector<std::size_t> batch_sizes() const {
    std::lock_guard lock(mutex_);
    return batch_sizes_;
  }

 private:
  void Record(const oms::WorkingOrderCommit* commits,
              std::size_t count) {
    std::lock_guard lock(mutex_);
    batch_sizes_.push_back(count);
    for (std::size_t index = 0; index < count; ++index) {
      order_ids_.push_back(commits[index].command.order_id);
    }
  }

  std::chrono::milliseconds delay_;
  mutable std::mutex mutex_;
  std::vector<trading::OrderId> order_ids_;
  std::vector<std::size_t> batch_sizes_;
};

class MemoryConfigClient final : public riskgate::RiskConfigKvClient {
 public:
  riskgate::ConfigKvGetStatus Get(std::string_view,
                                  std::string*) override {
    return riskgate::ConfigKvGetStatus::kNotFound;
  }

  bool Put(std::string_view, std::string_view) override {
    return true;
  }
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

class MemoryIdReserver final {
 public:
  raftkv::Status Reserve(std::uint32_t count,
                         std::uint64_t* first_id) {
    std::lock_guard lock(mutex_);
    if (count == 0 || first_id == nullptr) {
      return raftkv::Status::InvalidArgument("invalid reservation");
    }
    *first_id = next_id_;
    next_id_ += count;
    return raftkv::Status::OK();
  }

 private:
  std::mutex mutex_;
  std::uint64_t next_id_{1};
};

class MemoryFeeProvider final : public oms::OrderFeeTermsProvider {
 public:
  std::optional<trading::OrderFeeTerms> Resolve(
      const trading::OrderCommand&) override {
    return trading::OrderFeeTerms{};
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
    output = {
        .first = next_id_,
        .last = next_id_ + min_count - 1,
    };
    next_id_ = output.last + 1;
    return min_count > 0;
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

struct ModeMeasurement {
  std::size_t accepted{0};
  std::vector<std::uint64_t> latencies_ns;
  std::uint64_t persisted_orders{0};
  std::uint64_t persistence_batches{0};
  std::size_t max_batch{0};
  tradebridge::TradingRuntimeStats stats;
};

std::string UniqueJournalName() {
  static std::atomic<std::uint64_t> sequence{0};
  return "/tradeengine-f43-runtime-" + std::to_string(getpid()) +
         "-" + std::to_string(sequence.fetch_add(1));
}

class ShmGuard {
 public:
  explicit ShmGuard(std::string name)
      : name_(std::move(name)), enabled_(true) {}
  ShmGuard() = default;
  ~ShmGuard() {
    if (enabled_) {
      static_cast<void>(event_bus::ShmJournal::Unlink(name_));
    }
  }

 private:
  std::string name_;
  bool enabled_{false};
};

std::uint64_t Percentile(std::vector<std::uint64_t> values,
                         double percentile) {
  EXPECT_FALSE(values.empty());
  std::sort(values.begin(), values.end());
  const double rank =
      std::ceil(percentile * static_cast<double>(values.size()));
  const std::size_t index = static_cast<std::size_t>(
      std::max(1.0, rank) - 1.0);
  return values[std::min(index, values.size() - 1)];
}

ModeMeasurement RunMode(tradebridge::PersistenceMode mode) {
  const std::string journal_name =
      mode == tradebridge::PersistenceMode::kFastJournal
          ? UniqueJournalName()
          : std::string{};
  ShmGuard journal_guard =
      mode == tradebridge::PersistenceMode::kFastJournal
          ? ShmGuard(journal_name)
          : ShmGuard{};

  MemoryConfigClient config_client;
  const riskgate::RiskConfig config = MakeRiskConfig();
  MemoryIdempotencyStore idempotency;
  MemoryIdReserver reserver;
  raftpd::IdAllocator allocator(
      [&reserver](std::uint32_t count, std::uint64_t* first_id) {
        return reserver.Reserve(count, first_id);
      },
      128);
  MemoryFeeProvider fees;
  TimedWorkingStore working(std::chrono::milliseconds(2));
  MemoryReportSink reports;
  MemoryTradeIdAllocator trade_ids;

  tradebridge::TradingRuntimeOptions options;
  options.persistence_mode = mode;
  options.fast_journal = {
      .name = journal_name,
      .capacity = kJournalCapacity,
      .batch_size = kPersistenceBatchSize,
      .max_batch_attempts = 10,
      .poll_interval = std::chrono::microseconds(20),
      .retry_delay = std::chrono::milliseconds(1),
  };
  tradebridge::TradingRuntime runtime(
      config_client, config, idempotency, allocator, fees, working,
      reports, trade_ids, options);

  EXPECT_TRUE(runtime.RegisterAccount(kBuyerAccount, 1'000'000'000'000));
  if (!runtime.Start()) {
    ADD_FAILURE() << "TradingRuntime 启动失败";
    return {};
  }

  std::vector<std::future<oms::OrderPipelineResult>> futures;
  std::vector<std::chrono::steady_clock::time_point> submitted_at;
  futures.reserve(kOrderCount);
  submitted_at.reserve(kOrderCount);
  for (std::size_t index = 0; index < kOrderCount; ++index) {
    const std::uint64_t req_id = index + 1;
    submitted_at.push_back(std::chrono::steady_clock::now());
    futures.push_back(runtime.Submit({
        .client_order_id = "f43-" + std::to_string(req_id),
        .command =
            trading::OrderCommand{
                .req_id = req_id,
                .cmd_type = trading::CmdType::kNewOrder,
                .side = trading::Side::kBuy,
                .order_type = trading::OrderType::kLimit,
                .symbol_id = kSymbolId,
                .order_id = 0,
                .account_id = kBuyerAccount,
                .price = trading::ToFixedPrice(10.0),
                .qty = 1,
                .timestamp_ns = req_id,
            },
    }));
  }

  ModeMeasurement measurement;
  measurement.latencies_ns.reserve(kOrderCount);
  for (std::size_t index = 0; index < futures.size(); ++index) {
    EXPECT_EQ(futures[index].wait_for(std::chrono::seconds(20)),
              std::future_status::ready);
    if (futures[index].wait_for(std::chrono::seconds(0)) !=
        std::future_status::ready) {
      ADD_FAILURE() << "订单处理超时";
      return measurement;
    }
    const oms::OrderPipelineResult result = futures[index].get();
    if (result.status == oms::OrderPipelineStatus::kAccepted) {
      ++measurement.accepted;
    }
    const auto elapsed = std::chrono::steady_clock::now() -
                         submitted_at[index];
    measurement.latencies_ns.push_back(
        static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                elapsed)
                .count()));
  }

  EXPECT_TRUE(runtime.WaitForPersistence(std::chrono::seconds(10)));
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  std::optional<feedhub::L2Snapshot> snapshot;
  while (std::chrono::steady_clock::now() < deadline) {
    snapshot = runtime.GetL2Snapshot(kSymbolId);
    if (snapshot.has_value() && snapshot->bid_count == 1 &&
        snapshot->bids[0].total_qty ==
            static_cast<trading::Qty>(kOrderCount)) {
      break;
    }
    std::this_thread::yield();
  }
  EXPECT_TRUE(snapshot.has_value());
  if (!snapshot.has_value()) {
    return measurement;
  }
  EXPECT_EQ(snapshot->bid_count, 1U);
  EXPECT_EQ(snapshot->bids[0].total_qty, kOrderCount);

  measurement.stats = runtime.Stats();
  const std::vector<trading::OrderId> order_ids = working.order_ids();
  measurement.persisted_orders = order_ids.size();
  const std::vector<std::size_t> batch_sizes =
      working.batch_sizes();
  measurement.persistence_batches = batch_sizes.size();
  if (!batch_sizes.empty()) {
    measurement.max_batch =
        *std::max_element(batch_sizes.begin(), batch_sizes.end());
  }
  EXPECT_EQ(std::set<trading::OrderId>(order_ids.begin(), order_ids.end())
                .size(),
            kOrderCount);

  runtime.Shutdown();
  EXPECT_EQ(measurement.stats.working_journal_appends,
            mode == tradebridge::PersistenceMode::kFastJournal
                ? kOrderCount
                : 0U);
  EXPECT_EQ(measurement.stats.working_journal_append_failures, 0U);
  EXPECT_FALSE(measurement.stats.async_persistence_failed);
  EXPECT_EQ(measurement.stats.oms_dispatch_failures, 0U);
  return measurement;
}

std::string ResultPath() {
  const char* configured =
      std::getenv("TRADEBRIDGE_F43_RESULT_FILE");
  return configured == nullptr ? "tradebridge_f43_result.json"
                               : std::string(configured);
}

}  // namespace

TEST(FastJournalRuntimeTest,
     ComparesStrongSyncAndFastJournalAndKeepsLedgerAligned) {
  const ModeMeasurement strong =
      RunMode(tradebridge::PersistenceMode::kStrongSync);
  const ModeMeasurement fast =
      RunMode(tradebridge::PersistenceMode::kFastJournal);

  EXPECT_EQ(strong.accepted, kOrderCount);
  EXPECT_EQ(fast.accepted, kOrderCount);
  EXPECT_EQ(strong.persisted_orders, kOrderCount);
  EXPECT_EQ(fast.persisted_orders, kOrderCount);
  EXPECT_EQ(fast.stats.async_persisted_orders, kOrderCount);
  EXPECT_EQ(fast.stats.async_last_persisted_sequence, kOrderCount);
  EXPECT_EQ(fast.stats.async_persistence_failures, 0U);
  EXPECT_EQ(fast.stats.async_persistence_batches,
            fast.persistence_batches);
  EXPECT_GT(fast.max_batch, 1U);

  const std::uint64_t strong_p50 =
      Percentile(strong.latencies_ns, 0.50);
  const std::uint64_t strong_p99 =
      Percentile(strong.latencies_ns, 0.99);
  const std::uint64_t strong_p999 =
      Percentile(strong.latencies_ns, 0.999);
  const std::uint64_t fast_p50 =
      Percentile(fast.latencies_ns, 0.50);
  const std::uint64_t fast_p99 =
      Percentile(fast.latencies_ns, 0.99);
  const std::uint64_t fast_p999 =
      Percentile(fast.latencies_ns, 0.999);
  EXPECT_LT(fast_p99, strong_p99);
  EXPECT_LT(fast_p999, strong_p999);

  const std::filesystem::path path = ResultPath();
  std::error_code error;
  if (!path.parent_path().empty()) {
    std::filesystem::create_directories(path.parent_path(), error);
    ASSERT_FALSE(error) << error.message();
  }
  std::ofstream output(path);
  ASSERT_TRUE(output.is_open()) << path;
  output << "{\n"
         << "  \"feature\": \"F4.3\",\n"
         << "  \"orders\": " << kOrderCount << ",\n"
         << "  \"strong_sync\": {\n"
         << "    \"p50_ns\": " << strong_p50 << ",\n"
         << "    \"p99_ns\": " << strong_p99 << ",\n"
         << "    \"p99_9_ns\": " << strong_p999 << ",\n"
         << "    \"persisted_orders\": "
         << strong.persisted_orders << "\n"
         << "  },\n"
         << "  \"fast_journal\": {\n"
         << "    \"p50_ns\": " << fast_p50 << ",\n"
         << "    \"p99_ns\": " << fast_p99 << ",\n"
         << "    \"p99_9_ns\": " << fast_p999 << ",\n"
         << "    \"journal_appends\": "
         << fast.stats.working_journal_appends << ",\n"
         << "    \"persistence_batches\": "
         << fast.stats.async_persistence_batches << ",\n"
         << "    \"max_batch\": " << fast.max_batch << ",\n"
         << "    \"persisted_orders\": "
         << fast.stats.async_persisted_orders << "\n"
         << "  },\n"
         << "  \"ledger_aligned\": true,\n"
         << "  \"result\": \"PASS\"\n"
         << "}\n";
}
