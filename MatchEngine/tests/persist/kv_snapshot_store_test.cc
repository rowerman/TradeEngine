#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "matchcore/persist/kv_snapshot_store.h"
#include "trading_common/events.h"

namespace matchcore {
namespace {

class MemoryKvClient final : public SnapshotKvClient {
 public:
  SnapshotKvGetStatus Get(std::string_view key,
                          std::string* value) override {
    if (fail_get) {
      return SnapshotKvGetStatus::kError;
    }
    const auto iterator = values.find(std::string(key));
    if (iterator == values.end()) {
      return SnapshotKvGetStatus::kNotFound;
    }
    *value = iterator->second;
    return SnapshotKvGetStatus::kOk;
  }

  bool Apply(std::span<const SnapshotKvMutation> mutations) override {
    ++apply_calls;
    if (fail_apply || apply_calls == fail_apply_call) {
      return false;
    }
    for (const SnapshotKvMutation& mutation : mutations) {
      if (mutation.type == SnapshotKvMutationType::kPut) {
        values[mutation.key] = mutation.value;
      } else {
        values.erase(mutation.key);
      }
    }
    return true;
  }

  bool Scan(std::string_view start_key, std::string_view end_key,
            std::vector<SnapshotKvEntry>* entries) override {
    if (fail_scan) {
      return false;
    }
    entries->clear();
    for (auto iterator = values.lower_bound(std::string(start_key));
         iterator != values.end() &&
         (end_key.empty() || iterator->first < end_key);
         ++iterator) {
      entries->push_back({iterator->first, iterator->second});
    }
    return true;
  }

  std::vector<std::string> KeysWithPrefix(std::string_view prefix) const {
    std::vector<std::string> keys;
    for (const auto& [key, value] : values) {
      static_cast<void>(value);
      if (key.starts_with(prefix)) {
        keys.push_back(key);
      }
    }
    return keys;
  }

  std::map<std::string, std::string> values;
  bool fail_get = false;
  bool fail_apply = false;
  bool fail_scan = false;
  int fail_apply_call = 0;
  int apply_calls = 0;
};

OrderSnapshot MakeOrder(trading::SeqNum seq_num,
                        trading::OrderId order_id,
                        trading::Side side, trading::Price price,
                        trading::Qty qty) {
  return {
      .seq_num = seq_num,
      .order_id = order_id,
      .account_id = order_id + 1000,
      .price = price,
      .leaves_qty = qty,
      .side = side,
  };
}

trading::OrderCommand MakeCommand(trading::SymbolId symbol_id,
                                  trading::OrderId order_id) {
  trading::OrderCommand command;
  command.cmd_type = trading::CmdType::kNewOrder;
  command.order_type = trading::OrderType::kLimit;
  command.symbol_id = symbol_id;
  command.order_id = order_id;
  command.account_id = order_id + 1000;
  command.price = 100;
  command.qty = 10;
  command.side = trading::Side::kBuy;
  return command;
}

std::span<const std::byte> Bytes(const trading::OrderCommand& command) {
  return std::as_bytes(std::span(&command, 1));
}

std::string OrderPrefix(std::uint64_t snap_id) {
  std::string text = std::to_string(snap_id);
  return "mc/snap/7/" + std::string(12 - text.size(), '0') + text +
         "/ord/";
}

std::string OrderKey(std::uint64_t snap_id, trading::SeqNum seq_num) {
  std::string text = std::to_string(seq_num);
  return OrderPrefix(snap_id) + std::string(20 - text.size(), '0') + text;
}

std::string JournalKey(trading::SeqNum seq_num) {
  std::string text = std::to_string(seq_num);
  return "mc/wal/7/" + std::string(20 - text.size(), '0') + text;
}

TEST(KvSnapshotStoreTest, FormatsKeysAndRoundTripsSnapshotAndJournal) {
  MemoryKvClient client;
  KvSnapshotStore store(client);
  const std::vector<OrderSnapshot> orders{
      MakeOrder(1, 11, trading::Side::kBuy, 100, 10),
      MakeOrder(2, 12, trading::Side::kSell, 110, 6),
      MakeOrder(5, 13, trading::Side::kBuy, 105, 8),
  };

  ASSERT_TRUE(store.SaveSnapshot(7, 1, 10, 4, orders));
  const trading::OrderCommand before = MakeCommand(7, 20);
  const trading::OrderCommand after = MakeCommand(7, 21);
  ASSERT_TRUE(store.AppendJournal(7, 8, Bytes(before)));
  ASSERT_TRUE(store.AppendJournal(7, 11, Bytes(after)));

  EXPECT_NE(client.values.find("mc/snap/7/meta"), client.values.end());
  EXPECT_NE(client.values.find(OrderKey(1, 1)), client.values.end());
  EXPECT_NE(client.values.find(OrderKey(1, 5)), client.values.end());
  EXPECT_NE(client.values.find(JournalKey(8)), client.values.end());
  EXPECT_NE(client.values.find(JournalKey(11)), client.values.end());

  SnapshotMetadata metadata;
  std::vector<OrderSnapshot> loaded_orders;
  std::vector<JournalEntry> journal;
  ASSERT_TRUE(store.LoadLatest(7, &metadata, &loaded_orders, &journal));

  EXPECT_EQ(metadata.latest_snap_id, 1U);
  EXPECT_EQ(metadata.last_seq_num, 10U);
  EXPECT_EQ(metadata.last_feed_seq_num, 4U);
  ASSERT_TRUE(metadata.best_bid.has_value());
  ASSERT_TRUE(metadata.best_ask.has_value());
  EXPECT_EQ(*metadata.best_bid, 105);
  EXPECT_EQ(*metadata.best_ask, 110);
  ASSERT_EQ(loaded_orders.size(), 3U);
  EXPECT_EQ(loaded_orders[0].order_id, 11U);
  EXPECT_EQ(loaded_orders[1].order_id, 12U);
  EXPECT_EQ(loaded_orders[2].order_id, 13U);

  ASSERT_EQ(journal.size(), 1U);
  EXPECT_EQ(journal[0].seq_num, 11U);
  ASSERT_EQ(journal[0].command.size(), sizeof(after));
  EXPECT_EQ(std::memcmp(journal[0].command.data(), &after, sizeof(after)),
            0);
}

TEST(KvSnapshotStoreTest, NewGenerationRemovesZombieOrders) {
  MemoryKvClient client;
  KvSnapshotStore store(client);
  const std::vector<OrderSnapshot> first{
      MakeOrder(1, 11, trading::Side::kBuy, 100, 10),
      MakeOrder(2, 12, trading::Side::kSell, 110, 6),
  };
  ASSERT_TRUE(store.SaveSnapshot(7, 1, 10, 4, first));

  const std::vector<OrderSnapshot> second{
      MakeOrder(20, 21, trading::Side::kBuy, 99, 5),
  };
  ASSERT_TRUE(store.SaveSnapshot(7, 2, 20, 9, second));

  SnapshotMetadata metadata;
  std::vector<OrderSnapshot> orders;
  std::vector<JournalEntry> journal;
  ASSERT_TRUE(store.LoadLatest(7, &metadata, &orders, &journal));
  ASSERT_EQ(orders.size(), 1U);
  EXPECT_EQ(orders[0].order_id, 21U);
  EXPECT_EQ(client.KeysWithPrefix(OrderPrefix(1)).size(), 2U);

  ASSERT_TRUE(store.CleanupOldSnapshot(7, 1));
  EXPECT_TRUE(client.KeysWithPrefix(OrderPrefix(1)).empty());
  EXPECT_EQ(client.KeysWithPrefix(OrderPrefix(2)).size(), 1U);
  EXPECT_FALSE(store.CleanupOldSnapshot(7, 2));

  ASSERT_TRUE(store.LoadLatest(7, &metadata, &orders, &journal));
  ASSERT_EQ(orders.size(), 1U);
  EXPECT_EQ(orders[0].order_id, 21U);
}

TEST(KvSnapshotStoreTest, ClearsResidualOrdersBeforeWritingGeneration) {
  MemoryKvClient client;
  client.values[OrderKey(1, 1)] = "stale";
  KvSnapshotStore store(client);
  const std::vector<OrderSnapshot> orders{
      MakeOrder(2, 21, trading::Side::kBuy, 100, 5),
  };

  ASSERT_TRUE(store.SaveSnapshot(7, 1, 2, 0, orders));
  SnapshotMetadata metadata;
  std::vector<OrderSnapshot> loaded_orders;
  std::vector<JournalEntry> journal;
  ASSERT_TRUE(store.LoadLatest(7, &metadata, &loaded_orders, &journal));
  ASSERT_EQ(loaded_orders.size(), 1U);
  EXPECT_EQ(loaded_orders[0].order_id, 21U);
  EXPECT_EQ(client.KeysWithPrefix(OrderPrefix(1)).size(), 1U);
}

TEST(KvSnapshotStoreTest, OrderWriteFailureKeepsCurrentMetadata) {
  MemoryKvClient client;
  KvSnapshotStore store(client);
  const std::vector<OrderSnapshot> first{
      MakeOrder(1, 11, trading::Side::kBuy, 100, 10),
  };
  ASSERT_TRUE(store.SaveSnapshot(7, 1, 10, 4, first));
  const std::string original_meta = client.values.at("mc/snap/7/meta");

  const std::vector<OrderSnapshot> second{
      MakeOrder(20, 21, trading::Side::kBuy, 99, 5),
  };
  client.fail_apply_call = client.apply_calls + 1;
  EXPECT_FALSE(store.SaveSnapshot(7, 2, 20, 9, second));
  EXPECT_EQ(client.values.at("mc/snap/7/meta"), original_meta);

  client.fail_apply_call = 0;
  SnapshotMetadata metadata;
  std::vector<OrderSnapshot> orders;
  std::vector<JournalEntry> journal;
  ASSERT_TRUE(store.LoadLatest(7, &metadata, &orders, &journal));
  EXPECT_EQ(metadata.latest_snap_id, 1U);
  ASSERT_EQ(orders.size(), 1U);
  EXPECT_EQ(orders[0].order_id, 11U);
}

TEST(KvSnapshotStoreTest, RejectsInvalidSnapshotInputsAndTransitions) {
  MemoryKvClient client;
  KvSnapshotStore store(client);
  const std::vector<OrderSnapshot> valid{
      MakeOrder(1, 11, trading::Side::kBuy, 100, 10),
  };

  EXPECT_FALSE(store.SaveSnapshot(7, 0, 1, 0, valid));
  EXPECT_FALSE(store.SaveSnapshot(7, 2, 1, 0, valid));

  std::vector<OrderSnapshot> duplicate = valid;
  duplicate.push_back(valid.front());
  EXPECT_FALSE(store.SaveSnapshot(7, 1, 1, 0, duplicate));

  std::vector<OrderSnapshot> invalid_qty = valid;
  invalid_qty[0].leaves_qty = 0;
  EXPECT_FALSE(store.SaveSnapshot(7, 1, 1, 0, invalid_qty));

  std::vector<OrderSnapshot> future_order = valid;
  future_order[0].seq_num = 2;
  EXPECT_FALSE(store.SaveSnapshot(7, 1, 1, 0, future_order));

  std::vector<OrderSnapshot> crossed{
      MakeOrder(1, 11, trading::Side::kBuy, 101, 10),
      MakeOrder(2, 12, trading::Side::kSell, 100, 10),
  };
  EXPECT_FALSE(store.SaveSnapshot(7, 1, 2, 0, crossed));

  ASSERT_TRUE(store.SaveSnapshot(7, 1, 10, 4, valid));
  EXPECT_FALSE(store.SaveSnapshot(7, 3, 20, 9, valid));
  EXPECT_FALSE(store.SaveSnapshot(7, 2, 9, 9, valid));
  EXPECT_FALSE(store.SaveSnapshot(7, 2, 20, 3, valid));
}

TEST(KvSnapshotStoreTest, RejectsCorruptMetadataAndPreservesOutputs) {
  MemoryKvClient client;
  KvSnapshotStore store(client);
  const std::vector<OrderSnapshot> orders{
      MakeOrder(1, 11, trading::Side::kBuy, 100, 10),
  };
  ASSERT_TRUE(store.SaveSnapshot(7, 1, 10, 4, orders));
  client.values["mc/snap/7/meta"].pop_back();

  SnapshotMetadata metadata;
  metadata.latest_snap_id = 99;
  std::vector<OrderSnapshot> loaded_orders{orders.front()};
  std::vector<JournalEntry> journal{
      {.seq_num = 55, .command = std::vector<std::byte>(1)}};
  EXPECT_FALSE(store.LoadLatest(7, &metadata, &loaded_orders, &journal));
  EXPECT_EQ(metadata.latest_snap_id, 99U);
  ASSERT_EQ(loaded_orders.size(), 1U);
  EXPECT_EQ(loaded_orders[0].order_id, 11U);
  ASSERT_EQ(journal.size(), 1U);
  EXPECT_EQ(journal[0].seq_num, 55U);
}

TEST(KvSnapshotStoreTest, RejectsCorruptOrderAndJournalPayloads) {
  MemoryKvClient client;
  KvSnapshotStore store(client);
  const std::vector<OrderSnapshot> orders{
      MakeOrder(1, 11, trading::Side::kBuy, 100, 10),
  };
  ASSERT_TRUE(store.SaveSnapshot(7, 1, 10, 4, orders));
  client.values[OrderKey(1, 1)].back() = '\x02';

  SnapshotMetadata metadata;
  std::vector<OrderSnapshot> loaded_orders;
  std::vector<JournalEntry> journal;
  EXPECT_FALSE(store.LoadLatest(7, &metadata, &loaded_orders, &journal));

  ASSERT_TRUE(store.SaveSnapshot(7, 2, 20, 9, orders));
  trading::OrderCommand wrong_symbol = MakeCommand(8, 42);
  client.values[JournalKey(21)] =
      std::string(reinterpret_cast<const char*>(&wrong_symbol),
                  sizeof(wrong_symbol));
  EXPECT_FALSE(store.LoadLatest(7, &metadata, &loaded_orders, &journal));
}

TEST(KvSnapshotStoreTest, HandlesMissingSnapshotAndKvFailures) {
  MemoryKvClient client;
  KvSnapshotStore store(client);
  SnapshotMetadata metadata;
  metadata.latest_snap_id = 9;
  std::vector<OrderSnapshot> orders{
      MakeOrder(1, 11, trading::Side::kBuy, 100, 10),
  };
  std::vector<JournalEntry> journal{
      {.seq_num = 2, .command = std::vector<std::byte>(1)}};

  ASSERT_TRUE(store.LoadLatest(7, &metadata, &orders, &journal));
  EXPECT_EQ(metadata.latest_snap_id, 0U);
  EXPECT_TRUE(orders.empty());
  EXPECT_TRUE(journal.empty());

  client.fail_get = true;
  EXPECT_FALSE(store.LoadLatest(7, &metadata, &orders, &journal));
  client.fail_get = false;

  const std::vector<OrderSnapshot> valid{
      MakeOrder(1, 11, trading::Side::kBuy, 100, 10),
  };
  client.fail_scan = true;
  EXPECT_FALSE(store.SaveSnapshot(7, 1, 1, 0, valid));
  client.fail_scan = false;
  client.fail_apply = true;
  EXPECT_FALSE(store.SaveSnapshot(7, 1, 1, 0, valid));
  client.fail_apply = false;

  const trading::OrderCommand command = MakeCommand(7, 12);
  EXPECT_FALSE(store.AppendJournal(7, 0, Bytes(command)));
  const trading::OrderCommand wrong_symbol = MakeCommand(8, 12);
  EXPECT_FALSE(store.AppendJournal(7, 1, Bytes(wrong_symbol)));
  const std::vector<std::byte> short_payload(3);
  EXPECT_FALSE(store.AppendJournal(7, 1, short_payload));

  client.fail_apply = true;
  EXPECT_FALSE(store.AppendJournal(7, 1, Bytes(command)));
  client.fail_apply = false;
}

TEST(KvSnapshotStoreTest, CleanupProtectsCurrentAndHandlesMissingMeta) {
  MemoryKvClient client;
  KvSnapshotStore store(client);
  ASSERT_TRUE(store.CleanupOldSnapshot(7, 0));

  client.values[OrderKey(1, 1)] = "orphan";
  ASSERT_TRUE(store.CleanupOldSnapshot(7, 1));
  EXPECT_TRUE(client.KeysWithPrefix(OrderPrefix(1)).empty());

  const std::vector<OrderSnapshot> first{
      MakeOrder(1, 11, trading::Side::kBuy, 100, 10),
  };
  ASSERT_TRUE(store.SaveSnapshot(7, 1, 10, 4, first));
  client.fail_get = true;
  EXPECT_FALSE(store.CleanupOldSnapshot(7, 1));
  client.fail_get = false;

  const std::vector<OrderSnapshot> second{
      MakeOrder(2, 12, trading::Side::kBuy, 99, 9),
  };
  ASSERT_TRUE(store.SaveSnapshot(7, 2, 11, 5, second));
  client.fail_scan = true;
  EXPECT_FALSE(store.CleanupOldSnapshot(7, 1));
  client.fail_scan = false;
}

}  // namespace
}  // namespace matchcore
