#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "feedhub/recovery/recovery_manager.h"

namespace {

struct MemoryKvState {
  std::map<std::string, std::string> values;
  bool fail_get = false;
  bool fail_apply = false;
  bool fail_scan = false;
  std::size_t scan_calls = 0;
};

class MemoryMarketKvClient final : public feedhub::MarketKvClient {
 public:
  explicit MemoryMarketKvClient(MemoryKvState& state)
      : state_(state) {}

  feedhub::MarketKvGetStatus Get(
      std::string_view key,
      std::string* value) override {
    if (state_.fail_get) {
      return feedhub::MarketKvGetStatus::kError;
    }
    const auto iterator = state_.values.find(std::string(key));
    if (iterator == state_.values.end()) {
      return feedhub::MarketKvGetStatus::kNotFound;
    }
    *value = iterator->second;
    return feedhub::MarketKvGetStatus::kOk;
  }

  bool Apply(
      std::span<const feedhub::MarketKvMutation> mutations) override {
    if (state_.fail_apply) {
      return false;
    }
    for (const feedhub::MarketKvMutation& mutation : mutations) {
      if (mutation.type == feedhub::MarketKvMutationType::kPut) {
        state_.values[mutation.key] = mutation.value;
      } else {
        state_.values.erase(mutation.key);
      }
    }
    return true;
  }

  bool Scan(
      std::string_view start_key,
      std::string_view end_key,
      std::vector<feedhub::MarketKvEntry>* entries) override {
    ++state_.scan_calls;
    if (state_.fail_scan) {
      return false;
    }
    entries->clear();
    for (auto iterator = state_.values.lower_bound(std::string(start_key));
         iterator != state_.values.end() && iterator->first < end_key;
         ++iterator) {
      entries->push_back({iterator->first, iterator->second});
    }
    return true;
  }

 private:
  MemoryKvState& state_;
};

class MemorySnapshotKvClient final : public matchcore::SnapshotKvClient {
 public:
  explicit MemorySnapshotKvClient(MemoryKvState& state)
      : state_(state) {}

  matchcore::SnapshotKvGetStatus Get(
      std::string_view key,
      std::string* value) override {
    if (state_.fail_get) {
      return matchcore::SnapshotKvGetStatus::kError;
    }
    const auto iterator = state_.values.find(std::string(key));
    if (iterator == state_.values.end()) {
      return matchcore::SnapshotKvGetStatus::kNotFound;
    }
    *value = iterator->second;
    return matchcore::SnapshotKvGetStatus::kOk;
  }

  bool Apply(
      std::span<const matchcore::SnapshotKvMutation> mutations) override {
    if (state_.fail_apply) {
      return false;
    }
    for (const matchcore::SnapshotKvMutation& mutation : mutations) {
      if (mutation.type == matchcore::SnapshotKvMutationType::kPut) {
        state_.values[mutation.key] = mutation.value;
      } else {
        state_.values.erase(mutation.key);
      }
    }
    return true;
  }

  bool Scan(
      std::string_view start_key,
      std::string_view end_key,
      std::vector<matchcore::SnapshotKvEntry>* entries) override {
    ++state_.scan_calls;
    if (state_.fail_scan) {
      return false;
    }
    entries->clear();
    for (auto iterator = state_.values.lower_bound(std::string(start_key));
         iterator != state_.values.end() && iterator->first < end_key;
         ++iterator) {
      entries->push_back({iterator->first, iterator->second});
    }
    return true;
  }

 private:
  MemoryKvState& state_;
};

trading::OrderCommand MakeCommand(
    trading::SymbolId symbol_id,
    trading::OrderId order_id,
    trading::CmdType command_type = trading::CmdType::kNewOrder) {
  trading::OrderCommand command{};
  command.req_id = order_id;
  command.cmd_type = command_type;
  command.side = trading::Side::kBuy;
  command.order_type = trading::OrderType::kLimit;
  command.symbol_id = symbol_id;
  command.order_id = order_id;
  command.account_id = order_id + 1'000;
  command.price = 100;
  command.qty = 10;
  command.timestamp_ns = order_id * 100;
  return command;
}

std::vector<std::byte> ToBytes(
    const trading::OrderCommand& command) {
  const std::span<const trading::OrderCommand> view{&command, 1};
  const auto bytes = std::as_bytes(view);
  return {bytes.begin(), bytes.end()};
}

void AppendJournal(
    matchcore::KvSnapshotStore& store,
    trading::SymbolId symbol_id,
    trading::SeqNum seq_num,
    trading::OrderId order_id) {
  const trading::OrderCommand command =
      MakeCommand(symbol_id, order_id);
  const std::span<const trading::OrderCommand> commands{&command, 1};
  ASSERT_TRUE(store.AppendJournal(
      symbol_id, seq_num, std::as_bytes(commands)));
}

void SeedSnapshot(matchcore::KvSnapshotStore& store) {
  const std::vector<matchcore::OrderSnapshot> orders{
      {
          .seq_num = 2,
          .order_id = 11,
          .account_id = 21,
          .price = 100,
          .leaves_qty = 8,
          .side = trading::Side::kBuy,
      },
      {
          .seq_num = 4,
          .order_id = 12,
          .account_id = 22,
          .price = 102,
          .leaves_qty = 6,
          .side = trading::Side::kSell,
      },
  };
  ASSERT_TRUE(store.SaveSnapshot(7, 1, 10, 5, orders));
}

TEST(RecoveryManagerTest, LoadsLatestBookAndWalThroughResumeSequence) {
  MemoryKvState state;
  MemorySnapshotKvClient snapshot_client{state};
  matchcore::KvSnapshotStore snapshot_store{snapshot_client};
  SeedSnapshot(snapshot_store);
  AppendJournal(snapshot_store, 7, 11, 101);
  AppendJournal(snapshot_store, 8, 12, 201);
  AppendJournal(snapshot_store, 7, 13, 102);
  AppendJournal(snapshot_store, 7, 15, 103);

  MemoryMarketKvClient market_client{state};
  feedhub::RecoveryManager manager{market_client};
  feedhub::BookRecoveryResult result =
      manager.RequestBookRecovery(7, 13).get();

  EXPECT_EQ(result.status, feedhub::RecoveryStatus::kOk);
  EXPECT_EQ(result.snapshot.latest_snap_id, 1U);
  EXPECT_EQ(result.snapshot.last_seq_num, 10U);
  EXPECT_EQ(result.snapshot.last_feed_seq_num, 5U);
  EXPECT_EQ(result.snapshot.best_bid, 100);
  EXPECT_EQ(result.snapshot.best_ask, 102);
  ASSERT_EQ(result.orders.size(), 2U);
  EXPECT_EQ(result.orders[0].order_id, 11U);
  EXPECT_EQ(result.orders[1].order_id, 12U);
  ASSERT_EQ(result.journal.size(), 2U);
  EXPECT_EQ(result.journal[0].seq_num, 11U);
  EXPECT_EQ(result.journal[1].seq_num, 13U);
  EXPECT_EQ(
      result.journal[0].command,
      ToBytes(MakeCommand(7, 101)));
  EXPECT_EQ(
      result.journal[1].command,
      ToBytes(MakeCommand(7, 102)));
}

TEST(RecoveryManagerTest, AllowsLatestSnapshotAheadOfResumeSequence) {
  MemoryKvState state;
  MemorySnapshotKvClient snapshot_client{state};
  matchcore::KvSnapshotStore snapshot_store{snapshot_client};
  SeedSnapshot(snapshot_store);
  AppendJournal(snapshot_store, 7, 11, 101);

  MemoryMarketKvClient market_client{state};
  feedhub::RecoveryManager manager{market_client};
  const feedhub::BookRecoveryResult result =
      manager.RequestBookRecovery(7, 9).get();

  EXPECT_EQ(result.status, feedhub::RecoveryStatus::kOk);
  EXPECT_EQ(result.snapshot.last_seq_num, 10U);
  EXPECT_EQ(result.orders.size(), 2U);
  EXPECT_TRUE(result.journal.empty());
}

TEST(RecoveryManagerTest, QueriesSparseClosedWalRange) {
  MemoryKvState state;
  MemorySnapshotKvClient snapshot_client{state};
  matchcore::KvSnapshotStore snapshot_store{snapshot_client};
  AppendJournal(snapshot_store, 7, 20, 200);
  AppendJournal(snapshot_store, 7, 21, 201);
  AppendJournal(snapshot_store, 8, 22, 301);
  AppendJournal(snapshot_store, 7, 23, 202);
  AppendJournal(snapshot_store, 7, 24, 203);

  MemoryMarketKvClient market_client{state};
  feedhub::RecoveryManager manager{market_client};
  const feedhub::WalRangeResult result =
      manager.RequestWalRange(7, 21, 23).get();

  EXPECT_EQ(result.status, feedhub::RecoveryStatus::kOk);
  ASSERT_EQ(result.journal.size(), 2U);
  EXPECT_EQ(result.journal[0].seq_num, 21U);
  EXPECT_EQ(result.journal[1].seq_num, 23U);
  EXPECT_EQ(
      result.journal[0].command,
      ToBytes(MakeCommand(7, 201)));
  EXPECT_EQ(
      result.journal[1].command,
      ToBytes(MakeCommand(7, 202)));
}

TEST(RecoveryManagerTest, ReportsNotFoundAndInvalidRequests) {
  MemoryKvState state;
  MemoryMarketKvClient market_client{state};
  feedhub::RecoveryManager manager{market_client};

  EXPECT_EQ(
      manager.RequestBookRecovery(7, 10).get().status,
      feedhub::RecoveryStatus::kNotFound);
  EXPECT_EQ(
      manager.RequestBookRecovery(0, 10).get().status,
      feedhub::RecoveryStatus::kInvalidRequest);
  EXPECT_EQ(
      manager.RequestBookRecovery(7, 0).get().status,
      feedhub::RecoveryStatus::kInvalidRequest);
  EXPECT_EQ(
      manager.RequestWalRange(7, 0, 3).get().status,
      feedhub::RecoveryStatus::kInvalidRequest);
  EXPECT_EQ(
      manager.RequestWalRange(7, 5, 4).get().status,
      feedhub::RecoveryStatus::kInvalidRequest);
}

TEST(RecoveryManagerTest, RejectsCorruptJournalWithoutPartialOutput) {
  MemoryKvState state;
  MemorySnapshotKvClient snapshot_client{state};
  matchcore::KvSnapshotStore snapshot_store{snapshot_client};
  AppendJournal(snapshot_store, 7, 21, 201);
  AppendJournal(snapshot_store, 7, 22, 202);
  state.values["mc/wal/7/00000000000000000022"] = "broken";

  MemoryMarketKvClient market_client{state};
  feedhub::RecoveryManager manager{market_client};
  const feedhub::WalRangeResult result =
      manager.RequestWalRange(7, 21, 22).get();

  EXPECT_EQ(result.status, feedhub::RecoveryStatus::kError);
  EXPECT_TRUE(result.journal.empty());
}

TEST(RecoveryManagerTest, ConvertsKvFailuresToErrorResults) {
  MemoryKvState state;
  MemorySnapshotKvClient snapshot_client{state};
  matchcore::KvSnapshotStore snapshot_store{snapshot_client};
  SeedSnapshot(snapshot_store);
  AppendJournal(snapshot_store, 7, 11, 101);

  MemoryMarketKvClient market_client{state};
  feedhub::RecoveryManager manager{market_client};

  state.fail_get = true;
  EXPECT_EQ(
      manager.RequestBookRecovery(7, 10).get().status,
      feedhub::RecoveryStatus::kError);
  state.fail_get = false;

  state.fail_scan = true;
  EXPECT_EQ(
      manager.RequestBookRecovery(7, 11).get().status,
      feedhub::RecoveryStatus::kError);
  EXPECT_EQ(
      manager.RequestWalRange(7, 1, 2).get().status,
      feedhub::RecoveryStatus::kError);
}

TEST(RecoveryManagerTest, CompletesQueuedRequests) {
  MemoryKvState state;
  MemorySnapshotKvClient snapshot_client{state};
  matchcore::KvSnapshotStore snapshot_store{snapshot_client};
  SeedSnapshot(snapshot_store);
  AppendJournal(snapshot_store, 7, 11, 101);
  AppendJournal(snapshot_store, 7, 12, 102);

  MemoryMarketKvClient market_client{state};
  feedhub::RecoveryManager manager{market_client};
  const std::size_t initial_scan_calls = state.scan_calls;
  std::vector<std::future<feedhub::WalRangeResult>> futures;
  futures.reserve(32);
  for (std::size_t index = 0; index < 32; ++index) {
    futures.push_back(manager.RequestWalRange(7, 11, 12));
  }
  for (auto& future : futures) {
    const feedhub::WalRangeResult result = future.get();
    EXPECT_EQ(result.status, feedhub::RecoveryStatus::kOk);
    EXPECT_EQ(result.journal.size(), 2U);
  }
  EXPECT_EQ(
      state.scan_calls - initial_scan_calls, 32U);
}

}  // namespace
