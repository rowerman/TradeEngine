#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "matchcore/persist/kv_snapshot_store.h"
#include "matchcore/persist/recovery_loader.h"
#include "raftpd/metadata/id_allocator.h"
#include "tradebridge/runtime/trading_runtime.h"
#include "trading_common/fixed_point.h"

namespace {

constexpr trading::AccountId kSellerAccount = 2;
constexpr trading::SymbolId kSymbolId = 7;

class MemoryConfigClient final : public riskgate::RiskConfigKvClient {
 public:
  riskgate::ConfigKvGetStatus Get(
      std::string_view, std::string*) override {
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
  std::map<std::string, std::string> values_;
};

class MemoryIdReserver {
 public:
  raftkv::Status Reserve(std::uint32_t count,
                         std::uint64_t* first_id) {
    if (count == 0 || first_id == nullptr) {
      return raftkv::Status::InvalidArgument("invalid range");
    }
    std::lock_guard lock(mutex_);
    *first_id = next_id_;
    next_id_ += count;
    return raftkv::Status::OK();
  }

 private:
  std::mutex mutex_;
  std::uint64_t next_id_{1};
};

class ZeroFeeProvider final : public oms::OrderFeeTermsProvider {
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
  trading::TradeId next_id_{10'000};
};

class MemorySnapshotKvClient final
    : public matchcore::SnapshotKvClient {
 public:
  matchcore::SnapshotKvGetStatus Get(
      std::string_view key, std::string* value) override {
    std::lock_guard lock(mutex_);
    const auto iterator = values_.find(std::string(key));
    if (iterator == values_.end() || iterator->second.empty()) {
      return matchcore::SnapshotKvGetStatus::kNotFound;
    }
    if (value != nullptr) {
      *value = iterator->second;
    }
    return matchcore::SnapshotKvGetStatus::kOk;
  }

  bool Apply(std::span<const matchcore::SnapshotKvMutation>
                 mutations) override {
    std::lock_guard lock(mutex_);
    for (const matchcore::SnapshotKvMutation& mutation : mutations) {
      if (mutation.key.empty()) {
        return false;
      }
      values_[mutation.key] =
          mutation.type == matchcore::SnapshotKvMutationType::kDelete
              ? std::string{}
              : mutation.value;
    }
    return true;
  }

  bool Scan(
      std::string_view start_key, std::string_view end_key,
      std::vector<matchcore::SnapshotKvEntry>* entries) override {
    if (entries == nullptr) {
      return false;
    }
    std::lock_guard lock(mutex_);
    entries->clear();
    auto iterator = values_.lower_bound(std::string(start_key));
    while (iterator != values_.end() &&
           (end_key.empty() || iterator->first < end_key)) {
      if (!iterator->second.empty()) {
        entries->push_back({
            .key = iterator->first,
            .value = iterator->second,
        });
      }
      ++iterator;
    }
    return true;
  }

 private:
  std::mutex mutex_;
  std::map<std::string, std::string> values_;
};

riskgate::RiskConfig MakeRiskConfig() {
  riskgate::RiskConfig config;
  config.max_order_qty = 100;
  config.max_order_notional = 1'000'000'000;
  config.max_orders_per_sec = 1'000;
  config.max_cancels_per_sec = 1'000;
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

bool WaitForPersistence(tradebridge::TradingRuntime& runtime) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline) {
    const tradebridge::TradingRuntimeStats stats = runtime.Stats();
    if (stats.match_persistence_failed) {
      return false;
    }
    if (stats.match_journals >= 1 &&
        stats.match_snapshots >= 1) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return false;
}

TEST(FullClusterChaosTest, RuntimeSnapshotPersistsRecoverableBook) {
  MemorySnapshotKvClient kv_client;
  matchcore::KvSnapshotStore snapshot_store(kv_client);
  MemoryConfigClient config_client;
  MemoryIdempotencyStore idempotency_store;
  MemoryIdReserver id_reserver;
  raftpd::IdAllocator order_ids(
      [&id_reserver](std::uint32_t count, std::uint64_t* first_id) {
        return id_reserver.Reserve(count, first_id);
      },
      64);
  ZeroFeeProvider fee_provider;
  MemoryWorkingStore working_store;
  MemoryReportSink report_sink;
  MemoryTradeIdAllocator trade_ids;

  tradebridge::TradingRuntimeOptions options;
  options.match_snapshot_backend = &snapshot_store;
  options.match_snapshot_interval = 1;
  tradebridge::TradingRuntime runtime(
      config_client, MakeRiskConfig(), idempotency_store, order_ids,
      fee_provider, working_store, report_sink, trade_ids, options);
  ASSERT_TRUE(runtime.RegisterAccount(kSellerAccount, 0));
  ASSERT_TRUE(runtime.SetAvailablePosition(
      kSellerAccount, kSymbolId, 10));
  ASSERT_TRUE(runtime.Start());

  const auto result = runtime.Submit({
      .client_order_id = "chaos-persist-1",
      .command =
          {
              .req_id = 1,
              .cmd_type = trading::CmdType::kNewOrder,
              .side = trading::Side::kSell,
              .order_type = trading::OrderType::kLimit,
              .symbol_id = kSymbolId,
              .order_id = 0,
              .account_id = kSellerAccount,
              .price = trading::ToFixedPrice(10.0),
              .qty = 10,
              .timestamp_ns = 1,
          },
  }).get();
  ASSERT_EQ(result.status, oms::OrderPipelineStatus::kAccepted);
  ASSERT_TRUE(WaitForPersistence(runtime));
  runtime.Shutdown();

  const tradebridge::TradingRuntimeStats stats = runtime.Stats();
  EXPECT_FALSE(stats.match_persistence_failed);
  EXPECT_EQ(stats.match_journals, 1U);
  EXPECT_EQ(stats.match_snapshots, 1U);

  matchcore::RecoveryLoader<8192>::Result recovered;
  ASSERT_TRUE(
      matchcore::RecoveryLoader<8192>(snapshot_store)
          .Load(kSymbolId, &recovered));
  ASSERT_NE(recovered.book, nullptr);
  EXPECT_EQ(recovered.book->ActiveOrderCount(), 1U);
  EXPECT_EQ(recovered.book->BestAsk(),
            std::optional<trading::Price>{
                trading::ToFixedPrice(10.0)});
  EXPECT_EQ(recovered.last_seq_num, 1U);
}

}  // namespace
