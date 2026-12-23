#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "feedhub/storage/kv_market_store.h"

namespace {

constexpr std::uint64_t kNanosecondsPerMillisecond = 1'000'000ULL;
constexpr std::uint64_t kNanosecondsPerSecond = 1'000'000'000ULL;
constexpr std::uint64_t kMinute = 60 * kNanosecondsPerSecond;

class MemoryMarketKvClient final : public feedhub::MarketKvClient {
 public:
  feedhub::MarketKvGetStatus Get(
      std::string_view key,
      std::string* value) override {
    if (fail_get) {
      return feedhub::MarketKvGetStatus::kError;
    }
    const auto iterator = values.find(std::string(key));
    if (iterator == values.end()) {
      return feedhub::MarketKvGetStatus::kNotFound;
    }
    *value = iterator->second;
    return feedhub::MarketKvGetStatus::kOk;
  }

  bool Apply(
      std::span<const feedhub::MarketKvMutation> mutations) override {
    ++apply_calls;
    last_batch_size = mutations.size();
    if (fail_apply) {
      return false;
    }

    auto updated = values;
    for (const feedhub::MarketKvMutation& mutation : mutations) {
      if (mutation.type == feedhub::MarketKvMutationType::kPut) {
        updated[mutation.key] = mutation.value;
      } else {
        updated.erase(mutation.key);
      }
    }
    values = std::move(updated);
    return true;
  }

  bool Scan(
      std::string_view start_key,
      std::string_view end_key,
      std::vector<feedhub::MarketKvEntry>* entries) override {
    if (fail_scan) {
      return false;
    }
    entries->clear();
    for (auto iterator = values.lower_bound(std::string(start_key));
         iterator != values.end() && iterator->first < end_key;
         ++iterator) {
      entries->push_back({iterator->first, iterator->second});
    }
    if (reverse_scan) {
      std::reverse(entries->begin(), entries->end());
    }
    return true;
  }

  std::map<std::string, std::string> values;
  bool fail_get = false;
  bool fail_apply = false;
  bool fail_scan = false;
  bool reverse_scan = false;
  std::size_t apply_calls = 0;
  std::size_t last_batch_size = 0;
};

feedhub::OhlcvBar MakeBar(
    std::size_t index,
    trading::SymbolId symbol_id = 7) {
  const std::int64_t base = static_cast<std::int64_t>(index % 50) + 100;
  return {
      .symbol_id = symbol_id,
      .period = feedhub::BarPeriod::k1m,
      .start_time_ns = index * kMinute,
      .end_time_ns = (index + 1) * kMinute,
      .open = base,
      .high = base + 3,
      .low = base - 2,
      .close = base + 1,
      .volume = static_cast<trading::Qty>(index % 100 + 1),
      .turnover =
          static_cast<trading::Price>((index % 100 + 1) * (base + 1)),
      .is_incomplete = index % 17 == 0,
  };
}

feedhub::L2Snapshot MakeL2Snapshot(
    std::size_t index,
    trading::SymbolId symbol_id = 7) {
  feedhub::L2Snapshot snapshot;
  snapshot.symbol_id = symbol_id;
  snapshot.last_feed_seq_num = index + 1;
  snapshot.timestamp_ns =
      index * kNanosecondsPerMillisecond;
  snapshot.bid_count = feedhub::kMaxL2Depth;
  snapshot.ask_count = feedhub::kMaxL2Depth;
  for (std::size_t level = 0; level < feedhub::kMaxL2Depth; ++level) {
    snapshot.bids[level] = {
        .price = 1000 - static_cast<trading::Price>(level),
        .total_qty =
            static_cast<trading::Qty>(index % 20 + level + 1),
        .order_count =
            static_cast<std::uint32_t>(index % 5 + level + 1),
    };
    snapshot.asks[level] = {
        .price = 1001 + static_cast<trading::Price>(level),
        .total_qty =
            static_cast<trading::Qty>(index % 30 + level + 1),
        .order_count =
            static_cast<std::uint32_t>(index % 7 + level + 1),
    };
  }
  return snapshot;
}

feedhub::MarketTickRecord MakeTick(
    std::uint64_t timestamp_ns,
    trading::SeqNum seq_num,
    trading::SymbolId symbol_id = 7) {
  return {
      .symbol_id = symbol_id,
      .timestamp_ns = timestamp_ns,
      .feed_seq_num = seq_num,
      .price = static_cast<trading::Price>(100 + seq_num),
      .qty = static_cast<trading::Qty>(seq_num),
      .aggressor_side =
          seq_num % 2 == 0 ? trading::Side::kBuy : trading::Side::kSell,
  };
}

TEST(KvMarketStoreTest, WritesAndQueriesTenThousandBarsInOrder) {
  MemoryMarketKvClient client;
  feedhub::KvMarketStore store{client};
  std::vector<feedhub::OhlcvBar> bars;
  bars.reserve(10'000);
  for (std::size_t index = 0; index < 10'000; ++index) {
    bars.push_back(MakeBar(index));
  }

  client.reverse_scan = true;
  ASSERT_TRUE(store.WriteBarsBatch(bars));
  EXPECT_EQ(client.apply_calls, 1U);
  EXPECT_EQ(client.last_batch_size, 10'000U);

  std::vector<feedhub::OhlcvBar> loaded;
  ASSERT_TRUE(store.QueryBars(
      7, feedhub::BarPeriod::k1m, 0, 10'000 * kMinute, 10'000,
      &loaded));
  ASSERT_EQ(loaded.size(), 10'000U);
  for (std::size_t index = 0; index < loaded.size(); ++index) {
    EXPECT_EQ(loaded[index].start_time_ns, index * kMinute);
    EXPECT_EQ(loaded[index].open, bars[index].open);
    EXPECT_EQ(loaded[index].high, bars[index].high);
    EXPECT_EQ(loaded[index].low, bars[index].low);
    EXPECT_EQ(loaded[index].close, bars[index].close);
    EXPECT_EQ(loaded[index].volume, bars[index].volume);
    EXPECT_EQ(loaded[index].turnover, bars[index].turnover);
    EXPECT_EQ(loaded[index].is_incomplete, bars[index].is_incomplete);
  }

  ASSERT_TRUE(store.QueryBars(
      7, feedhub::BarPeriod::k1m, 100 * kMinute + 1,
      9'700 * kMinute, 5'000, &loaded));
  ASSERT_EQ(loaded.size(), 5'000U);
  EXPECT_EQ(loaded.front().start_time_ns, 101 * kMinute);
  EXPECT_EQ(loaded.back().start_time_ns, 5'100 * kMinute);
  EXPECT_NE(client.values.find("md/bar/7/1m/000000000000"),
            client.values.end());
}

TEST(KvMarketStoreTest, WritesAndQueriesTenThousandL2Snapshots) {
  MemoryMarketKvClient client;
  feedhub::KvMarketStore store{client};
  std::vector<feedhub::L2Snapshot> snapshots;
  snapshots.reserve(10'000);
  for (std::size_t index = 0; index < 10'000; ++index) {
    snapshots.push_back(MakeL2Snapshot(index));
  }

  ASSERT_TRUE(store.WriteL2SnapshotsBatch(snapshots));
  EXPECT_EQ(client.last_batch_size, 10'000U);

  std::vector<feedhub::L2Snapshot> loaded;
  ASSERT_TRUE(store.QueryL2Snapshots(
      7, 0, 10'000 * kNanosecondsPerMillisecond, 10'000, &loaded));
  ASSERT_EQ(loaded.size(), 10'000U);
  EXPECT_EQ(loaded.front().timestamp_ns, 0U);
  EXPECT_EQ(loaded.back().timestamp_ns,
            9'999 * kNanosecondsPerMillisecond);
  EXPECT_EQ(loaded[123].last_feed_seq_num, 124U);
  EXPECT_EQ(loaded[123].bids[9].price, 991);
  EXPECT_EQ(loaded[123].asks[9].price, 1010);

  ASSERT_TRUE(store.QueryL2Snapshots(
      7, 100 * kNanosecondsPerMillisecond + 1,
      9'000 * kNanosecondsPerMillisecond, 100, &loaded));
  ASSERT_EQ(loaded.size(), 100U);
  EXPECT_EQ(loaded.front().timestamp_ns,
            101 * kNanosecondsPerMillisecond);
  EXPECT_EQ(loaded.back().timestamp_ns,
            200 * kNanosecondsPerMillisecond);
}

TEST(KvMarketStoreTest, WritesAndQueriesTicksBySequenceOrder) {
  MemoryMarketKvClient client;
  feedhub::KvMarketStore store{client};
  const std::uint64_t timestamp = 1'700'000'000'000'000'000ULL;
  const std::array ticks{
      MakeTick(timestamp, 3),
      MakeTick(timestamp, 1),
      MakeTick(timestamp, 2),
      MakeTick(timestamp + 1, 4),
  };

  ASSERT_TRUE(store.WriteTicksBatch(ticks));
  std::vector<feedhub::MarketTickRecord> loaded;
  ASSERT_TRUE(store.QueryTicks(
      7, timestamp, timestamp + 1, 10, &loaded));
  ASSERT_EQ(loaded.size(), 3U);
  EXPECT_EQ(loaded[0].feed_seq_num, 1U);
  EXPECT_EQ(loaded[1].feed_seq_num, 2U);
  EXPECT_EQ(loaded[2].feed_seq_num, 3U);
  EXPECT_EQ(loaded[1].price, 102);
  EXPECT_EQ(loaded[1].aggressor_side, trading::Side::kBuy);

  ASSERT_TRUE(store.QueryTicks(
      7, timestamp, timestamp + 2, 2, &loaded));
  ASSERT_EQ(loaded.size(), 2U);
  EXPECT_EQ(loaded.back().feed_seq_num, 2U);
}

TEST(KvMarketStoreTest, EncodesStableKeysAndVersionedPayloads) {
  MemoryMarketKvClient client;
  feedhub::KvMarketStore store{client};

  const feedhub::OhlcvBar bar = MakeBar(1);
  ASSERT_TRUE(store.WriteBarsBatch(std::array{bar}));
  const auto bar_entry = client.values.find("md/bar/7/1m/000000000060");
  ASSERT_NE(bar_entry, client.values.end());
  ASSERT_EQ(bar_entry->second.size(), 74U);
  EXPECT_EQ(bar_entry->second.substr(0, 4), "FHBR");

  ASSERT_TRUE(store.WriteL2SnapshotsBatch(
      std::array{MakeL2Snapshot(1)}));
  const auto l2_entry =
      client.values.find("md/l2/7/0000000000001");
  ASSERT_NE(l2_entry, client.values.end());
  ASSERT_EQ(l2_entry->second.size(), 426U);
  EXPECT_EQ(l2_entry->second.substr(0, 4), "FHL2");

  const std::uint64_t timestamp = 1'700'000'000'000'000'000ULL;
  ASSERT_TRUE(store.WriteTicksBatch(
      std::array{MakeTick(timestamp, 1)}));
  const auto tick_entry = client.values.find(
      "md/tick/7/1700000000000000000_00000000000000000001");
  ASSERT_NE(tick_entry, client.values.end());
  ASSERT_EQ(tick_entry->second.size(), 41U);
  EXPECT_EQ(tick_entry->second.substr(0, 4), "FHTK");

  ASSERT_TRUE(store.UpdateCheckpoint(
      "feed", {.last_feed_seq_num = 10, .timestamp_ns = 100}));
  const auto checkpoint_entry = client.values.find("md/ckpt/feed");
  ASSERT_NE(checkpoint_entry, client.values.end());
  ASSERT_EQ(checkpoint_entry->second.size(), 20U);
  EXPECT_EQ(checkpoint_entry->second.substr(0, 4), "FHCP");
  EXPECT_EQ(
      static_cast<unsigned char>(checkpoint_entry->second[11]), 10U);
}

TEST(KvMarketStoreTest, MaintainsMonotonicCheckpoint) {
  MemoryMarketKvClient client;
  feedhub::KvMarketStore store{client};
  feedhub::FeedCheckpoint checkpoint;
  bool found = true;
  ASSERT_TRUE(store.ReadCheckpoint("feed-a", &checkpoint, &found));
  EXPECT_FALSE(found);

  ASSERT_TRUE(store.UpdateCheckpoint(
      "feed-a", {.last_feed_seq_num = 10, .timestamp_ns = 100}));
  ASSERT_TRUE(store.ReadCheckpoint("feed-a", &checkpoint, &found));
  EXPECT_TRUE(found);
  EXPECT_EQ(checkpoint.last_feed_seq_num, 10U);
  EXPECT_EQ(checkpoint.timestamp_ns, 100U);

  EXPECT_FALSE(store.UpdateCheckpoint(
      "feed-a", {.last_feed_seq_num = 9, .timestamp_ns = 101}));
  EXPECT_FALSE(store.UpdateCheckpoint(
      "feed-a", {.last_feed_seq_num = 11, .timestamp_ns = 99}));
  EXPECT_TRUE(store.UpdateCheckpoint(
      "feed-a", {.last_feed_seq_num = 11, .timestamp_ns = 101}));
  ASSERT_TRUE(store.ReadCheckpoint("feed-a", &checkpoint, &found));
  EXPECT_EQ(checkpoint.last_feed_seq_num, 11U);
  EXPECT_NE(client.values.find("md/ckpt/feed-a"), client.values.end());

  EXPECT_FALSE(store.UpdateCheckpoint(
      "", {.last_feed_seq_num = 12, .timestamp_ns = 102}));
  EXPECT_FALSE(store.UpdateCheckpoint(
      "bad/id", {.last_feed_seq_num = 12, .timestamp_ns = 102}));
  EXPECT_FALSE(store.UpdateCheckpoint(
      "feed-a", {.last_feed_seq_num = 0, .timestamp_ns = 102}));
}

TEST(KvMarketStoreTest, RejectsInvalidBatchesAndRangesAtomically) {
  MemoryMarketKvClient client;
  feedhub::KvMarketStore store{client};

  ASSERT_TRUE(store.WriteBarsBatch({}));
  ASSERT_TRUE(store.WriteL2SnapshotsBatch({}));
  ASSERT_TRUE(store.WriteTicksBatch({}));
  EXPECT_EQ(client.apply_calls, 0U);

  auto invalid_bar = MakeBar(1);
  invalid_bar.high = invalid_bar.open - 1;
  const std::array invalid_bars{MakeBar(0), invalid_bar};
  EXPECT_FALSE(store.WriteBarsBatch(invalid_bars));
  EXPECT_TRUE(client.values.empty());

  const std::array duplicate_bars{MakeBar(1), MakeBar(1)};
  EXPECT_FALSE(store.WriteBarsBatch(duplicate_bars));

  const auto first_snapshot = MakeL2Snapshot(1);
  auto second_snapshot = first_snapshot;
  ++second_snapshot.last_feed_seq_num;
  const std::array duplicate_snapshots{
      first_snapshot, second_snapshot};
  EXPECT_FALSE(store.WriteL2SnapshotsBatch(duplicate_snapshots));

  auto invalid_tick = MakeTick(1, 1);
  invalid_tick.qty = 0;
  const std::array invalid_ticks{invalid_tick};
  EXPECT_FALSE(store.WriteTicksBatch(invalid_ticks));
  EXPECT_EQ(client.apply_calls, 0U);

  std::vector<feedhub::OhlcvBar> bars{MakeBar(99)};
  EXPECT_FALSE(store.QueryBars(
      7, feedhub::BarPeriod::k1m, 10, 10, 1, &bars));
  EXPECT_FALSE(store.QueryBars(
      7, feedhub::BarPeriod::k1m, 10, 9, 1, &bars));
  EXPECT_FALSE(store.QueryBars(
      7, feedhub::BarPeriod::k1m, 1, 2, 0, &bars));
  EXPECT_FALSE(store.QueryBars(
      7, feedhub::BarPeriod::k1m, 1, 2, 1, nullptr));
  EXPECT_EQ(bars.size(), 1U);
  EXPECT_EQ(bars[0].start_time_ns, 99 * kMinute);
}

TEST(KvMarketStoreTest, KvFailuresAndCorruptionPreserveOutputs) {
  MemoryMarketKvClient client;
  feedhub::KvMarketStore store{client};
  const std::array bars{MakeBar(1), MakeBar(2)};
  ASSERT_TRUE(store.WriteBarsBatch(bars));

  std::vector<feedhub::OhlcvBar> loaded{MakeBar(99)};
  client.fail_scan = true;
  EXPECT_FALSE(store.QueryBars(
      7, feedhub::BarPeriod::k1m, 0, 3 * kMinute, 10, &loaded));
  ASSERT_EQ(loaded.size(), 1U);
  EXPECT_EQ(loaded[0].start_time_ns, 99 * kMinute);

  client.fail_scan = false;
  client.values.begin()->second.front() = 'X';
  EXPECT_FALSE(store.QueryBars(
      7, feedhub::BarPeriod::k1m, 0, 3 * kMinute, 10, &loaded));
  ASSERT_EQ(loaded.size(), 1U);
  EXPECT_EQ(loaded[0].start_time_ns, 99 * kMinute);

  client.fail_apply = true;
  EXPECT_FALSE(store.WriteBarsBatch(bars));
  client.fail_apply = false;

  feedhub::FeedCheckpoint checkpoint;
  bool found = false;
  client.fail_get = true;
  EXPECT_FALSE(store.ReadCheckpoint("feed", &checkpoint, &found));
  client.fail_get = false;
}

TEST(KvMarketStoreTest, TracksMergesAndSplitsArchiveGaps) {
  MemoryMarketKvClient client;
  feedhub::KvMarketStore store{client};
  std::vector<feedhub::MarketGapRange> gaps;

  ASSERT_TRUE(store.PendingGaps("feed", &gaps));
  EXPECT_TRUE(gaps.empty());
  ASSERT_TRUE(store.RegisterGap("feed", 10, 20));
  ASSERT_TRUE(store.RegisterGap("feed", 15, 25));
  ASSERT_TRUE(store.RegisterGap("feed", 26, 30));
  ASSERT_TRUE(store.PendingGaps("feed", &gaps));
  ASSERT_EQ(gaps.size(), 1U);
  EXPECT_EQ(gaps[0].start_seq, 10U);
  EXPECT_EQ(gaps[0].end_seq, 30U);

  ASSERT_TRUE(store.ResolveGap("feed", 12, 15));
  ASSERT_TRUE(store.PendingGaps("feed", &gaps));
  ASSERT_EQ(gaps.size(), 2U);
  EXPECT_EQ(gaps[0].start_seq, 10U);
  EXPECT_EQ(gaps[0].end_seq, 11U);
  EXPECT_EQ(gaps[1].start_seq, 16U);
  EXPECT_EQ(gaps[1].end_seq, 30U);

  ASSERT_TRUE(store.ResolveGap("feed", 16, 20));
  ASSERT_TRUE(store.ResolveGap("feed", 10, 11));
  ASSERT_TRUE(store.PendingGaps("feed", &gaps));
  ASSERT_EQ(gaps.size(), 1U);
  EXPECT_EQ(gaps[0].start_seq, 21U);
  EXPECT_EQ(gaps[0].end_seq, 30U);

  ASSERT_TRUE(store.ResolveGap("feed", 21, 30));
  ASSERT_TRUE(store.PendingGaps("feed", &gaps));
  EXPECT_TRUE(gaps.empty());
  EXPECT_FALSE(store.RegisterGap("bad/id", 1, 2));
  EXPECT_FALSE(store.RegisterGap("feed", 0, 2));
  EXPECT_FALSE(store.RegisterGap("feed", 3, 2));
  EXPECT_FALSE(store.PendingGaps("feed", nullptr));
  EXPECT_FALSE(store.ResolveGap("feed", 0, 1));
}

}  // namespace
