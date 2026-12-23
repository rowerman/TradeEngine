#include <atomic>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "matchcore/persist/kv_snapshot_store.h"
#include "omsledger/clearing/ledger_records.h"
#include "raftkv/common/status.h"
#include "raftpd/metadata/id_allocator.h"
#include "tradebridge/runtime/recovery_orchestrator.h"
#include "trading_common/fixed_point.h"

namespace {

constexpr trading::AccountId kBuyerAccount = 1;
constexpr trading::AccountId kSellerAccount = 2;
constexpr trading::SymbolId kSymbolId = 7;
constexpr trading::SymbolId kSecondSymbolId = 8;
constexpr std::uint64_t kSnapshotOrderId = 900;
constexpr std::uint64_t kWALOrderId = 901;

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

class MemoryIdReserver {
 public:
  raftkv::Status Reserve(std::uint32_t count,
                         std::uint64_t* first_id) {
    if (fail || count == 0 || first_id == nullptr) {
      return raftkv::Status::NotLeader("reservation unavailable");
    }
    *first_id = next_id_;
    next_id_ += count;
    return raftkv::Status::OK();
  }

  bool fail{false};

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

class MemoryLedgerFactory;

class MemoryLedgerTransaction final : public oms::LedgerTransaction {
 public:
  explicit MemoryLedgerTransaction(MemoryLedgerFactory& factory);

  oms::LedgerReadResult Get(std::string_view key) override;
  bool Put(std::string_view key, std::string value) override;
  oms::LedgerScanResult ScanPrefix(std::string_view prefix) override;
  CommitStatus Commit() override;

 private:
  MemoryLedgerFactory& factory_;
  std::map<std::string, std::string> snapshot_;
};

class MemoryLedgerFactory final : public oms::LedgerTransactionFactory {
 public:
  oms::LedgerOpenResult Begin() override {
    return {
        .status = oms::LedgerOpenStatus::kOpened,
        .message = {},
        .transaction = std::make_unique<MemoryLedgerTransaction>(*this),
    };
  }

  void Seed(std::string key, std::string value) {
    entries.insert_or_assign(std::move(key), std::move(value));
  }

  std::map<std::string, std::string> entries;
};

MemoryLedgerTransaction::MemoryLedgerTransaction(
    MemoryLedgerFactory& factory)
    : factory_(factory), snapshot_(factory.entries) {}

oms::LedgerReadResult MemoryLedgerTransaction::Get(
    std::string_view key) {
  const auto iterator = snapshot_.find(std::string(key));
  if (iterator == snapshot_.end()) {
    return {
        .status = oms::LedgerReadStatus::kNotFound,
        .value = {},
        .message = {},
    };
  }
  return {
      .status = oms::LedgerReadStatus::kFound,
      .value = iterator->second,
      .message = {},
  };
}

bool MemoryLedgerTransaction::Put(std::string_view key,
                                  std::string value) {
  snapshot_.insert_or_assign(std::string(key), std::move(value));
  return true;
}

oms::LedgerScanResult MemoryLedgerTransaction::ScanPrefix(
    std::string_view prefix) {
  oms::LedgerScanResult result{
      .status = oms::LedgerScanStatus::kOk,
      .entries = {},
      .message = {},
  };
  for (const auto& [key, value] : snapshot_) {
    if (key.starts_with(prefix)) {
      result.entries.push_back({.key = key, .value = value});
    }
  }
  return result;
}

oms::LedgerTransaction::CommitStatus MemoryLedgerTransaction::Commit() {
  for (const auto& [key, value] : snapshot_) {
    factory_.entries.insert_or_assign(key, value);
  }
  return CommitStatus::kCommitted;
}

class MemorySnapshotClient final : public matchcore::SnapshotKvClient {
 public:
  matchcore::SnapshotKvGetStatus Get(
      std::string_view key, std::string* value) override {
    const auto iterator = values.find(std::string(key));
    if (iterator == values.end()) {
      return matchcore::SnapshotKvGetStatus::kNotFound;
    }
    if (value != nullptr) {
      *value = iterator->second;
    }
    return matchcore::SnapshotKvGetStatus::kOk;
  }

  bool Apply(std::span<const matchcore::SnapshotKvMutation> mutations) override {
    for (const matchcore::SnapshotKvMutation& mutation : mutations) {
      if (mutation.type == matchcore::SnapshotKvMutationType::kDelete) {
        values.erase(mutation.key);
      } else {
        values.insert_or_assign(mutation.key, mutation.value);
      }
    }
    return true;
  }

  bool Scan(std::string_view start_key, std::string_view end_key,
            std::vector<matchcore::SnapshotKvEntry>* entries) override {
    if (entries == nullptr) {
      return false;
    }
    entries->clear();
    auto iterator = values.lower_bound(std::string(start_key));
    while (iterator != values.end() && iterator->first < end_key) {
      entries->push_back({.key = iterator->first,
                          .value = iterator->second});
      ++iterator;
    }
    return true;
  }

  std::map<std::string, std::string> values;
};

riskgate::RiskConfig MakeRiskConfig() {
  riskgate::RiskConfig config;
  config.max_order_qty = 10'000;
  config.max_order_notional = 1'000'000'000'000;
  config.max_orders_per_sec = 10'000;
  config.max_cancels_per_sec = 10'000;
  config.max_cancel_ratio_bps = 10'000;
  config.min_cancel_ratio_samples = 10'000;
  config.symbol_limits.emplace(
      kSymbolId,
      riskgate::SymbolLimitConfig{
          .prev_close_price = trading::ToFixedPrice(10.0),
          .upper_limit_price = trading::ToFixedPrice(11.0),
          .lower_limit_price = trading::ToFixedPrice(9.0),
          .tick_size = trading::kPriceTick,
      });
  config.symbol_limits.emplace(
      kSecondSymbolId,
      riskgate::SymbolLimitConfig{
          .prev_close_price = trading::ToFixedPrice(10.0),
          .upper_limit_price = trading::ToFixedPrice(11.0),
          .lower_limit_price = trading::ToFixedPrice(9.0),
          .tick_size = trading::kPriceTick,
      });
  return config;
}

void SeedLedger(MemoryLedgerFactory& ledger) {
  for (const trading::AccountId account_id :
       {kBuyerAccount, kSellerAccount}) {
    ledger.Seed(
        oms::BalanceKey(account_id),
        oms::EncodeAccountBalance({
            .available_cash = 1'000'000,
            .frozen_cash = 0,
            .version = 0,
        }));
    ledger.Seed(
        oms::PositionKey(account_id, kSymbolId),
        oms::EncodePosition({
            .available_qty = 100,
            .frozen_qty = 0,
            .avg_cost = trading::ToFixedPrice(10.0),
        }));
    ledger.Seed(
        oms::PositionKey(account_id, kSecondSymbolId),
        oms::EncodePosition({
            .available_qty = 100,
            .frozen_qty = 0,
            .avg_cost = trading::ToFixedPrice(10.0),
        }));
  }
}

void SeedSnapshotAndWal(matchcore::KvSnapshotStore& store) {
  const std::array<matchcore::OrderSnapshot, 1> orders{{
      matchcore::OrderSnapshot{
          .seq_num = 40,
          .order_id = kSnapshotOrderId,
          .account_id = kBuyerAccount,
          .price = trading::ToFixedPrice(10.0),
          .leaves_qty = 10,
          .side = trading::Side::kBuy,
      },
  }};
  ASSERT_TRUE(store.SaveSnapshot(kSymbolId, 1, 40, 77, orders));

  const trading::OrderCommand sell{
      .req_id = 42,
      .cmd_type = trading::CmdType::kNewOrder,
      .side = trading::Side::kSell,
      .order_type = trading::OrderType::kLimit,
      .symbol_id = kSymbolId,
      .order_id = kWALOrderId,
      .account_id = kSellerAccount,
      .price = trading::ToFixedPrice(10.1),
      .qty = 20,
      .timestamp_ns = 42,
  };
  const auto* bytes = reinterpret_cast<const std::byte*>(&sell);
  ASSERT_TRUE(store.AppendJournal(
      kSymbolId, 42, std::span<const std::byte>(bytes, sizeof(sell))));
}

struct Harness {
  Harness()
      : allocator_(
            [this](std::uint32_t count, std::uint64_t* first_id) {
              return reserver_.Reserve(count, first_id);
            },
            64),
        runtime_(config_client_, config_, idempotency_store_,
                 allocator_, fees_, working_, reports_, trade_ids_) {}

  MemoryConfigClient config_client_;
  riskgate::RiskConfig config_{MakeRiskConfig()};
  MemoryIdempotencyStore idempotency_store_;
  MemoryIdReserver reserver_;
  raftpd::IdAllocator allocator_;
  MemoryFeeProvider fees_;
  MemoryWorkingStore working_;
  MemoryReportSink reports_;
  MemoryLedgerFactory ledger;
  MemoryTradeIdAllocator trade_ids_;
  tradebridge::TradingRuntime runtime_;
};

tradebridge::RecoveryHealthChecks HealthyChecks(
    const tradebridge::TradingRuntime& runtime,
    std::atomic<bool>& gate_seen_open) {
  const auto probe = [&runtime, &gate_seen_open] {
    if (runtime.IsRunning()) {
      gate_seen_open.store(true, std::memory_order_relaxed);
    }
    return true;
  };
  return {
      .raft_pd = probe,
      .kv_store = probe,
      .raft_proxy = probe,
  };
}

std::string ResultPath() {
  const char* configured =
      std::getenv("TRADEBRIDGE_F3_1_RESULT_FILE");
  return configured == nullptr ? "tradebridge_f3_1_result.json"
                               : std::string(configured);
}

bool WaitUntil(const std::function<bool()>& predicate,
               std::chrono::seconds timeout = std::chrono::seconds(5)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::yield();
  }
  return predicate();
}

std::mutex g_result_mutex;
std::optional<tradebridge::RecoveryResult> g_cold_result;
std::optional<tradebridge::RecoveryResult> g_restart_result;

void WriteSuccessResult(const tradebridge::RecoveryResult& first,
                        const tradebridge::RecoveryResult& restart) {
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
  const bool passed = first.ok() && restart.ok() &&
                      first.accounts_loaded == 2 &&
                      restart.accounts_loaded == 2 &&
                      restart.cursor.next_order_seq_num == 43 &&
                      restart.cursor.next_feed_seq_num == 82;
  output << "{\n"
         << "  \"feature\": \"F3.1\",\n"
         << "  \"generated_unix_ms\": " << generated_ms << ",\n"
         << "  \"cold_start_status\": "
         << static_cast<int>(first.status) << ",\n"
         << "  \"restart_status\": "
         << static_cast<int>(restart.status) << ",\n"
         << "  \"cold_start_next_order_seq\": "
         << first.cursor.next_order_seq_num << ",\n"
         << "  \"cold_start_next_feed_seq\": "
         << first.cursor.next_feed_seq_num << ",\n"
         << "  \"restart_next_order_seq\": "
         << restart.cursor.next_order_seq_num << ",\n"
         << "  \"restart_next_feed_seq\": "
         << restart.cursor.next_feed_seq_num << ",\n"
         << "  \"accounts_loaded\": "
         << restart.accounts_loaded << ",\n"
         << "  \"symbols_recovered\": "
         << restart.symbols_recovered << ",\n"
         << "  \"result\": \"" << (passed ? "PASS" : "FAIL")
         << "\"\n"
         << "}\n";
  EXPECT_TRUE(passed);
}

}  // namespace

TEST(RecoveryOrchestratorTest, ColdStartInstallsOmsStateAndOpensGate) {
  Harness harness;
  SeedLedger(harness.ledger);
  MemorySnapshotClient snapshot_client;
  matchcore::KvSnapshotStore snapshot_store(snapshot_client);
  std::atomic<bool> gate_seen_open{false};
  tradebridge::RecoveryOrchestrator orchestrator(
      harness.runtime_, harness.allocator_, harness.trade_ids_,
      harness.ledger, snapshot_store,
      HealthyChecks(harness.runtime_, gate_seen_open));
  const std::array<trading::SymbolId, 1> symbols{kSymbolId};

  EXPECT_FALSE(harness.runtime_.IsRunning());
  const tradebridge::RecoveryResult result =
      orchestrator.Recover(symbols);

  ASSERT_TRUE(result.ok()) << result.message;
  EXPECT_EQ(result.failed_stage, tradebridge::RecoveryStage::kReady);
  EXPECT_EQ(result.accounts_loaded, 2U);
  EXPECT_EQ(result.symbols_recovered, 1U);
  EXPECT_EQ(result.cursor.next_order_seq_num, 1U);
  EXPECT_EQ(result.cursor.next_feed_seq_num, 3U);
  EXPECT_FALSE(gate_seen_open.load(std::memory_order_relaxed));
  EXPECT_TRUE(harness.runtime_.IsRunning());
  {
    std::lock_guard lock(g_result_mutex);
    g_cold_result = result;
  }
}

TEST(RecoveryOrchestratorTest, RestoresSnapshotWalAndSequenceContinuation) {
  Harness harness;
  SeedLedger(harness.ledger);
  MemorySnapshotClient snapshot_client;
  matchcore::KvSnapshotStore snapshot_store(snapshot_client);
  SeedSnapshotAndWal(snapshot_store);
  std::atomic<bool> gate_seen_open{false};
  tradebridge::RecoveryOrchestrator orchestrator(
      harness.runtime_, harness.allocator_, harness.trade_ids_,
      harness.ledger, snapshot_store,
      HealthyChecks(harness.runtime_, gate_seen_open));
  const std::array<trading::SymbolId, 1> symbols{kSymbolId};

  const tradebridge::RecoveryResult result =
      orchestrator.Recover(symbols);

  ASSERT_TRUE(result.ok()) << result.message;
  EXPECT_EQ(result.cursor.next_order_seq_num, 43U);
  EXPECT_EQ(result.cursor.next_feed_seq_num, 82U);
  const auto l2 = harness.runtime_.GetL2Snapshot(kSymbolId);
  ASSERT_TRUE(l2.has_value());
  EXPECT_EQ(l2->bid_count, 1U);
  EXPECT_EQ(l2->ask_count, 1U);
  EXPECT_EQ(l2->bids[0].price, trading::ToFixedPrice(10.0));
  EXPECT_EQ(l2->bids[0].total_qty, 10);
  EXPECT_EQ(l2->asks[0].price, trading::ToFixedPrice(10.1));
  EXPECT_EQ(l2->asks[0].total_qty, 20);
  EXPECT_EQ(l2->last_feed_seq_num, 80U);
  const tradebridge::TradingRuntimeStats stats =
      harness.runtime_.Stats();
  EXPECT_EQ(stats.feed_frames, 4U);
  EXPECT_EQ(stats.feed_gaps, 0U);
  EXPECT_EQ(stats.last_feed_seq_num, 81U);

  auto future = harness.runtime_.Submit({
      .client_order_id = "post-recovery-order",
      .command =
          trading::OrderCommand{
              .req_id = 10'001,
              .cmd_type = trading::CmdType::kNewOrder,
              .side = trading::Side::kBuy,
              .order_type = trading::OrderType::kLimit,
              .symbol_id = kSymbolId,
              .order_id = 0,
              .account_id = kBuyerAccount,
              .price = trading::ToFixedPrice(9.9),
              .qty = 1,
              .timestamp_ns = 10'001,
          },
  });
  ASSERT_EQ(future.wait_for(std::chrono::seconds(5)),
            std::future_status::ready);
  EXPECT_EQ(future.get().status,
            oms::OrderPipelineStatus::kAccepted);
  ASSERT_TRUE(WaitUntil([&] {
    return harness.runtime_.Stats().feed_frames > 4;
  }));
  EXPECT_EQ(harness.runtime_.Stats().feed_gaps, 0U);
  EXPECT_GT(harness.runtime_.Stats().last_feed_seq_num, 81U);

  harness.runtime_.Shutdown();
  const auto audit = harness.runtime_.CaptureAuditSnapshot();
  ASSERT_TRUE(audit.has_value());
  EXPECT_EQ(audit->risk_accounts.size(), 2U);
  EXPECT_EQ(audit->feedhub_l2.at(kSymbolId).bid_count, 2U);
  EXPECT_EQ(audit->matchcore_l2.at(kSymbolId).bid_count, 2U);
  std::lock_guard lock(g_result_mutex);
  g_restart_result = result;
  if (g_cold_result.has_value()) {
    WriteSuccessResult(*g_cold_result, *g_restart_result);
  }
}

TEST(RecoveryOrchestratorTest, UsesOneContinuousFeedSequenceAcrossSymbols) {
  Harness harness;
  SeedLedger(harness.ledger);
  MemorySnapshotClient snapshot_client;
  matchcore::KvSnapshotStore snapshot_store(snapshot_client);
  SeedSnapshotAndWal(snapshot_store);
  const std::array<matchcore::OrderSnapshot, 1> second_orders{{
      matchcore::OrderSnapshot{
          .seq_num = 50,
          .order_id = 1'000,
          .account_id = kSellerAccount,
          .price = trading::ToFixedPrice(10.2),
          .leaves_qty = 30,
          .side = trading::Side::kSell,
      },
  }};
  ASSERT_TRUE(snapshot_store.SaveSnapshot(
      kSecondSymbolId, 1, 50, 90, second_orders));
  std::atomic<bool> gate_seen_open{false};
  tradebridge::RecoveryOrchestrator orchestrator(
      harness.runtime_, harness.allocator_, harness.trade_ids_,
      harness.ledger, snapshot_store,
      HealthyChecks(harness.runtime_, gate_seen_open));
  const std::array<trading::SymbolId, 2> symbols{
      kSymbolId, kSecondSymbolId};

  const tradebridge::RecoveryResult result =
      orchestrator.Recover(symbols);

  ASSERT_TRUE(result.ok()) << result.message;
  EXPECT_EQ(result.symbols_recovered, 2U);
  EXPECT_EQ(result.cursor.next_order_seq_num, 51U);
  EXPECT_EQ(result.cursor.next_feed_seq_num, 98U);
  const auto first = harness.runtime_.GetL2Snapshot(kSymbolId);
  const auto second = harness.runtime_.GetL2Snapshot(kSecondSymbolId);
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(first->bid_count, 1U);
  EXPECT_EQ(second->ask_count, 1U);
  EXPECT_EQ(second->asks[0].total_qty, 30);
  EXPECT_EQ(harness.runtime_.Stats().feed_frames, 7U);
  EXPECT_EQ(harness.runtime_.Stats().last_feed_seq_num, 97U);
  EXPECT_EQ(harness.runtime_.Stats().feed_gaps, 0U);
}

TEST(RecoveryOrchestratorTest, KeepsGateClosedWhenHealthCheckFails) {
  Harness harness;
  MemorySnapshotClient snapshot_client;
  matchcore::KvSnapshotStore snapshot_store(snapshot_client);
  tradebridge::RecoveryOrchestrator orchestrator(
      harness.runtime_, harness.allocator_, harness.trade_ids_,
      harness.ledger, snapshot_store,
      {
          .raft_pd = [] { return true; },
          .kv_store = [] { return false; },
          .raft_proxy = [] { return true; },
      });
  const std::array<trading::SymbolId, 1> symbols{kSymbolId};

  const tradebridge::RecoveryResult result =
      orchestrator.Recover(symbols);

  EXPECT_EQ(result.status,
            tradebridge::RecoveryStatus::kStorageHealthFailed);
  EXPECT_EQ(result.failed_stage,
            tradebridge::RecoveryStage::kStorageHealth);
  EXPECT_FALSE(harness.runtime_.IsRunning());
}

TEST(RecoveryOrchestratorTest, KeepsGateClosedWhenIdAllocationFails) {
  Harness harness;
  SeedLedger(harness.ledger);
  harness.reserver_.fail = true;
  MemorySnapshotClient snapshot_client;
  matchcore::KvSnapshotStore snapshot_store(snapshot_client);
  tradebridge::RecoveryOrchestrator orchestrator(
      harness.runtime_, harness.allocator_, harness.trade_ids_,
      harness.ledger, snapshot_store,
      {
          .raft_pd = [] { return true; },
          .kv_store = [] { return true; },
          .raft_proxy = [] { return true; },
      });
  const std::array<trading::SymbolId, 1> symbols{kSymbolId};

  const tradebridge::RecoveryResult result =
      orchestrator.Recover(symbols);

  EXPECT_EQ(result.status,
            tradebridge::RecoveryStatus::kIdAllocationFailed);
  EXPECT_EQ(result.failed_stage,
            tradebridge::RecoveryStage::kIdAllocation);
  EXPECT_FALSE(harness.runtime_.IsRunning());
}

TEST(RecoveryOrchestratorTest, KeepsGateClosedWhenOmsLedgerIsCorrupt) {
  Harness harness;
  SeedLedger(harness.ledger);
  harness.ledger.Seed(oms::BalanceKey(kBuyerAccount), "corrupt");
  MemorySnapshotClient snapshot_client;
  matchcore::KvSnapshotStore snapshot_store(snapshot_client);
  tradebridge::RecoveryOrchestrator orchestrator(
      harness.runtime_, harness.allocator_, harness.trade_ids_,
      harness.ledger, snapshot_store,
      {
          .raft_pd = [] { return true; },
          .kv_store = [] { return true; },
          .raft_proxy = [] { return true; },
      },
      {.max_attempts = 1, .retry_delay = std::chrono::milliseconds(0)});
  const std::array<trading::SymbolId, 1> symbols{kSymbolId};

  const tradebridge::RecoveryResult result =
      orchestrator.Recover(symbols);

  EXPECT_EQ(result.status,
            tradebridge::RecoveryStatus::kOmsStateFailed);
  EXPECT_EQ(result.failed_stage,
            tradebridge::RecoveryStage::kOmsState);
  EXPECT_FALSE(harness.runtime_.IsRunning());
}

TEST(RecoveryOrchestratorTest, KeepsGateClosedWhenMatchSnapshotIsCorrupt) {
  Harness harness;
  SeedLedger(harness.ledger);
  MemorySnapshotClient snapshot_client;
  snapshot_client.values.insert_or_assign(
      "mc/snap/7/meta", "corrupt");
  matchcore::KvSnapshotStore snapshot_store(snapshot_client);
  tradebridge::RecoveryOrchestrator orchestrator(
      harness.runtime_, harness.allocator_, harness.trade_ids_,
      harness.ledger, snapshot_store,
      {
          .raft_pd = [] { return true; },
          .kv_store = [] { return true; },
          .raft_proxy = [] { return true; },
      });
  const std::array<trading::SymbolId, 1> symbols{kSymbolId};

  const tradebridge::RecoveryResult result =
      orchestrator.Recover(symbols);

  EXPECT_EQ(result.status,
            tradebridge::RecoveryStatus::kMatchStateFailed);
  EXPECT_EQ(result.failed_stage,
            tradebridge::RecoveryStage::kMatchState);
  EXPECT_FALSE(harness.runtime_.IsRunning());
}

