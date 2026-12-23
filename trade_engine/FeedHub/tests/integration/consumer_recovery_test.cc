#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "feedhub/aggregator/bar_aggregator.h"
#include "feedhub/book/l2_order_book.h"
#include "feedhub/bus/broadcast_ring_buffer.h"
#include "feedhub/protocol/gap_detector.h"
#include "feedhub/recovery/recovery_manager.h"
#include "feedhub/storage/kv_market_store.h"
#include "matchcore/book/order_book.h"

namespace {

constexpr trading::SymbolId kSymbolId = 7;
constexpr std::uint64_t kBaseTimestampNs =
    1'700'000'000'000'000'000ULL;
constexpr std::uint64_t kSecondNs = 1'000'000'000ULL;

struct MemoryKvState {
  std::map<std::string, std::string> values;
};

class MemoryMarketKvClient final : public feedhub::MarketKvClient {
 public:
  explicit MemoryMarketKvClient(MemoryKvState& state)
      : state_(state) {}

  feedhub::MarketKvGetStatus Get(
      std::string_view key,
      std::string* value) override {
    const auto iterator = state_.values.find(std::string(key));
    if (iterator == state_.values.end()) {
      return feedhub::MarketKvGetStatus::kNotFound;
    }
    *value = iterator->second;
    return feedhub::MarketKvGetStatus::kOk;
  }

  bool Apply(
      std::span<const feedhub::MarketKvMutation> mutations) override {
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
    const auto iterator = state_.values.find(std::string(key));
    if (iterator == state_.values.end()) {
      return matchcore::SnapshotKvGetStatus::kNotFound;
    }
    *value = iterator->second;
    return matchcore::SnapshotKvGetStatus::kOk;
  }

  bool Apply(
      std::span<const matchcore::SnapshotKvMutation> mutations) override {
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

class TradeLogSink {
 public:
  void OnMatchEvent(const trading::MatchEvent& event) {
    if (const auto* trade = std::get_if<trading::TradeEvent>(&event)) {
      trades.push_back(*trade);
    }
  }

  void OnL2Delta(const trading::L2LevelDelta& delta) {
    deltas.push_back(delta);
  }

  std::vector<trading::TradeEvent> trades;
  std::vector<trading::L2LevelDelta> deltas;
};

trading::OrderCommand MakeNewOrder(
    trading::OrderId order_id,
    trading::Side side,
    trading::Price price,
    trading::Qty qty,
    std::uint64_t timestamp_ns) {
  trading::OrderCommand command{};
  command.req_id = order_id;
  command.cmd_type = trading::CmdType::kNewOrder;
  command.side = side;
  command.order_type = trading::OrderType::kLimit;
  command.symbol_id = kSymbolId;
  command.order_id = order_id;
  command.account_id = 10'000 + order_id;
  command.price = price;
  command.qty = qty;
  command.timestamp_ns = timestamp_ns;
  return command;
}

std::span<const std::byte> CommandBytes(
    const trading::OrderCommand& command) {
  return std::as_bytes(
      std::span<const trading::OrderCommand>{&command, 1});
}

std::vector<matchcore::OrderSnapshot> SeedMatchCoreKv(
    matchcore::KvSnapshotStore& store) {
  const std::vector<matchcore::OrderSnapshot> orders{
      {
          .seq_num = 1,
          .order_id = 100,
          .account_id = 11'000,
          .price = 100,
          .leaves_qty = 10,
          .side = trading::Side::kSell,
      },
      {
          .seq_num = 2,
          .order_id = 200,
          .account_id = 11'200,
          .price = 90,
          .leaves_qty = 5,
          .side = trading::Side::kBuy,
      },
  };
  EXPECT_TRUE(store.SaveSnapshot(
      kSymbolId, 1, 2, 10, orders));

  const std::array commands{
      MakeNewOrder(300, trading::Side::kBuy, 101, 4,
                   kBaseTimestampNs + kSecondNs),
      MakeNewOrder(301, trading::Side::kBuy, 100, 2,
                   kBaseTimestampNs + 2 * kSecondNs),
      MakeNewOrder(302, trading::Side::kSell, 90, 3,
                   kBaseTimestampNs + 3 * kSecondNs),
      MakeNewOrder(303, trading::Side::kSell, 105, 7,
                   kBaseTimestampNs + 4 * kSecondNs),
      MakeNewOrder(304, trading::Side::kBuy, 95, 2,
                   kBaseTimestampNs + 5 * kSecondNs),
  };
  for (std::size_t index = 0; index < commands.size(); ++index) {
    EXPECT_TRUE(store.AppendJournal(
        kSymbolId, 11 + index, CommandBytes(commands[index])));
  }
  return orders;
}

std::vector<trading::L2LevelDelta> BuildSnapshotLevels(
    std::span<const matchcore::OrderSnapshot> orders) {
  struct Level {
    trading::Qty qty{0};
    std::uint32_t count{0};
  };
  std::map<std::pair<trading::Side, trading::Price>, Level> levels;
  for (const matchcore::OrderSnapshot& order : orders) {
    Level& level = levels[{order.side, order.price}];
    level.qty += order.leaves_qty;
    ++level.count;
  }

  std::vector<trading::L2LevelDelta> output;
  output.reserve(levels.size());
  for (const auto& [key, level] : levels) {
    output.push_back({
        .symbol_id = kSymbolId,
        .side = key.first,
        .price = key.second,
        .new_total_qty = level.qty,
        .new_order_count = level.count,
    });
  }
  return output;
}

void RebuildMatchCoreBook(
    std::span<const matchcore::OrderSnapshot> orders,
    matchcore::OrderBook<64>* book) {
  ASSERT_NE(book, nullptr);
  struct DiscardSink {
    void OnMatchEvent(const trading::MatchEvent&) const noexcept {}
    void OnL2Delta(const trading::L2LevelDelta&) const noexcept {}
  } sink;
  for (const matchcore::OrderSnapshot& order : orders) {
    const trading::OrderCommand command =
        MakeNewOrder(order.order_id, order.side, order.price,
                     order.leaves_qty, 0);
    EXPECT_TRUE(book->Process(command, order.seq_num, sink));
  }
}

void ReplayCommands(
    matchcore::OrderBook<64>& book,
    std::span<const trading::OrderCommand> commands,
    trading::SeqNum first_feed_seq,
    std::vector<feedhub::L2RecoveryDelta>* l2_events,
    std::vector<feedhub::TradeTick>* trades) {
  for (std::size_t index = 0; index < commands.size(); ++index) {
    TradeLogSink sink;
    const trading::SeqNum feed_seq =
        first_feed_seq + index;
    EXPECT_TRUE(book.Process(commands[index], feed_seq, sink));
    ASSERT_LE(sink.deltas.size(), 1U);
    for (const trading::L2LevelDelta& delta : sink.deltas) {
      l2_events->push_back({
          .delta = delta,
          .feed_seq_num = feed_seq,
          .timestamp_ns = commands[index].timestamp_ns,
      });
    }
    for (const trading::TradeEvent& trade : sink.trades) {
      trades->push_back({
          .symbol_id = kSymbolId,
          .timestamp_ns = trade.timestamp_ns,
          .price = trade.exec_price,
          .qty = trade.exec_qty,
      });
    }
  }
}

std::vector<trading::OrderCommand> DecodeJournal(
    const std::vector<matchcore::JournalEntry>& journal) {
  std::vector<trading::OrderCommand> commands;
  commands.reserve(journal.size());
  for (const matchcore::JournalEntry& entry : journal) {
    trading::OrderCommand command;
    EXPECT_EQ(entry.command.size(), sizeof(command));
    std::memcpy(&command, entry.command.data(), sizeof(command));
    commands.push_back(command);
  }
  return commands;
}

feedhub::MarketTickRecord MakeTick(
    const feedhub::TradeTick& trade,
    trading::SeqNum feed_seq) {
  return {
      .symbol_id = trade.symbol_id,
      .timestamp_ns = trade.timestamp_ns,
      .feed_seq_num = feed_seq,
      .price = trade.price,
      .qty = trade.qty,
      .aggressor_side = trading::Side::kBuy,
  };
}

TEST(ConsumerRecoveryTest,
     RecoversL2BarsAndArchiveAfterOverrunAndGap) {
  MemoryKvState matchcore_state;
  MemorySnapshotKvClient snapshot_client{matchcore_state};
  matchcore::KvSnapshotStore snapshot_store{snapshot_client};
  SeedMatchCoreKv(snapshot_store);

  MemoryMarketKvClient recovery_client{matchcore_state};
  feedhub::RecoveryManager recovery_manager{recovery_client};
  const feedhub::BookRecoveryResult book_result =
      recovery_manager.RequestBookRecovery(kSymbolId, 15).get();
  const feedhub::WalRangeResult wal_result =
      recovery_manager.RequestWalRange(kSymbolId, 11, 15).get();
  ASSERT_EQ(book_result.status, feedhub::RecoveryStatus::kOk);
  ASSERT_EQ(wal_result.status, feedhub::RecoveryStatus::kOk);
  ASSERT_EQ(book_result.snapshot.last_feed_seq_num, 10U);
  ASSERT_EQ(wal_result.journal.size(), 5U);

  feedhub::BroadcastRingBuffer<trading::MarketFeedFrame, 4> ring;
  for (trading::SeqNum seq = 1; seq <= 8; ++seq) {
    ring.Publish({
        .feed_seq_num = seq,
        .symbol_id = kSymbolId,
    });
  }
  feedhub::BroadcastRingBuffer<
      trading::MarketFeedFrame, 4>::ConsumerCursor cursor{ring};
  trading::MarketFeedFrame ignored;
  EXPECT_EQ(
      cursor.TryRead(ignored),
      feedhub::BroadcastReadStatus::kOverrun);
  EXPECT_EQ(cursor.read_seq(), 4U);

  feedhub::GapDetector gap_detector{11};
  EXPECT_EQ(
      gap_detector.OnSequence(16),
      feedhub::GapStatus::kGapDetected);
  EXPECT_EQ(gap_detector.expected_seq(), 17U);

  matchcore::OrderBook<64> replayed_book{kSymbolId};
  RebuildMatchCoreBook(book_result.orders, &replayed_book);
  const std::vector<trading::OrderCommand> recovered_commands =
      DecodeJournal(wal_result.journal);
  std::vector<feedhub::L2RecoveryDelta> recovered_l2;
  std::vector<feedhub::TradeTick> recovered_trades;
  ReplayCommands(
      replayed_book, recovered_commands, 11,
      &recovered_l2, &recovered_trades);
  ASSERT_EQ(recovered_l2.size(), 5U);
  ASSERT_EQ(recovered_trades.size(), 3U);

  const std::array live_commands{
      MakeNewOrder(305, trading::Side::kBuy, 105, 1,
                   kBaseTimestampNs + 6 * kSecondNs),
      MakeNewOrder(306, trading::Side::kBuy, 94, 3,
                   kBaseTimestampNs + 7 * kSecondNs),
  };
  std::vector<feedhub::L2RecoveryDelta> pending_l2;
  std::vector<feedhub::TradeTick> live_trades;
  ReplayCommands(
      replayed_book, live_commands, 16,
      &pending_l2, &live_trades);
  ASSERT_EQ(pending_l2.size(), 2U);
  ASSERT_EQ(live_trades.size(), 1U);

  const trading::OrderCommand final_command =
      MakeNewOrder(307, trading::Side::kSell, 94, 1,
                   kBaseTimestampNs + 8 * kSecondNs);
  std::vector<feedhub::L2RecoveryDelta> final_l2;
  std::vector<feedhub::TradeTick> final_trades;
  ReplayCommands(
      replayed_book,
      std::span<const trading::OrderCommand>{&final_command, 1},
      18, &final_l2, &final_trades);
  ASSERT_EQ(final_l2.size(), 1U);
  ASSERT_EQ(final_trades.size(), 1U);

  const std::vector<trading::L2LevelDelta> snapshot_levels =
      BuildSnapshotLevels(book_result.orders);
  feedhub::L2OrderBook baseline_book{kSymbolId};
  ASSERT_TRUE(baseline_book.ResetFromSnapshot(
      snapshot_levels, 10, kBaseTimestampNs));
  for (const feedhub::L2RecoveryDelta& event : recovered_l2) {
    ASSERT_TRUE(baseline_book.ApplyDelta(
        event.delta, event.feed_seq_num, event.timestamp_ns));
  }
  for (const feedhub::L2RecoveryDelta& event : pending_l2) {
    ASSERT_TRUE(baseline_book.ApplyDelta(
        event.delta, event.feed_seq_num, event.timestamp_ns));
  }
  ASSERT_TRUE(baseline_book.ApplyDelta(
      final_l2[0].delta, final_l2[0].feed_seq_num,
      final_l2[0].timestamp_ns));

  feedhub::L2OrderBook recovered_book{kSymbolId};
  ASSERT_TRUE(recovered_book.ApplyDelta(
      {
          .symbol_id = kSymbolId,
          .side = trading::Side::kBuy,
          .price = 80,
          .new_total_qty = 1,
          .new_order_count = 1,
      },
      5, 5));
  recovered_book.BeginRecovery();
  ASSERT_TRUE(recovered_book.ApplyDelta(
      {
          .symbol_id = kSymbolId,
          .side = trading::Side::kBuy,
          .price = 99,
          .new_total_qty = 9,
          .new_order_count = 1,
      },
      9, 9));
  for (const feedhub::L2RecoveryDelta& event : pending_l2) {
    ASSERT_TRUE(recovered_book.ApplyDelta(
        event.delta, event.feed_seq_num, event.timestamp_ns));
  }
  EXPECT_FALSE(recovered_book.BestBid().has_value());
  ASSERT_TRUE(recovered_book.CompleteRecovery(
      snapshot_levels, 10, kBaseTimestampNs, recovered_l2));
  ASSERT_TRUE(recovered_book.ApplyDelta(
      final_l2[0].delta, final_l2[0].feed_seq_num,
      final_l2[0].timestamp_ns));
  const feedhub::L2Snapshot expected_l2 = baseline_book.GetTopN();
  const feedhub::L2Snapshot actual_l2 = recovered_book.GetTopN();
  ASSERT_EQ(actual_l2.bid_count, expected_l2.bid_count);
  ASSERT_EQ(actual_l2.ask_count, expected_l2.ask_count);
  for (std::size_t index = 0; index < actual_l2.bid_count; ++index) {
    EXPECT_EQ(actual_l2.bids[index].price, expected_l2.bids[index].price);
    EXPECT_EQ(actual_l2.bids[index].total_qty,
              expected_l2.bids[index].total_qty);
    EXPECT_EQ(actual_l2.bids[index].order_count,
              expected_l2.bids[index].order_count);
  }
  for (std::size_t index = 0; index < actual_l2.ask_count; ++index) {
    EXPECT_EQ(actual_l2.asks[index].price, expected_l2.asks[index].price);
    EXPECT_EQ(actual_l2.asks[index].total_qty,
              expected_l2.asks[index].total_qty);
    EXPECT_EQ(actual_l2.asks[index].order_count,
              expected_l2.asks[index].order_count);
  }

  feedhub::BarAggregator baseline_bars{
      kSymbolId, {feedhub::BarPeriod::k1s}};
  feedhub::BarAggregator recovered_bars{
      kSymbolId, {feedhub::BarPeriod::k1s}};
  std::vector<feedhub::OhlcvBar> baseline_closed;
  std::vector<feedhub::OhlcvBar> recovered_closed;
  [[maybe_unused]] const auto baseline_observer =
      baseline_bars.AddBarClosedCallback(
          [&baseline_closed](const feedhub::OhlcvBar& bar) {
            baseline_closed.push_back(bar);
          });
  [[maybe_unused]] const auto recovered_observer =
      recovered_bars.AddBarClosedCallback(
          [&recovered_closed](const feedhub::OhlcvBar& bar) {
            recovered_closed.push_back(bar);
          });

  const feedhub::TradeTick initial_trade{
      .symbol_id = kSymbolId,
      .timestamp_ns = kBaseTimestampNs + kSecondNs / 2,
      .price = 100,
      .qty = 1,
  };
  ASSERT_TRUE(baseline_bars.OnTrade(initial_trade));
  ASSERT_TRUE(recovered_bars.OnTrade(initial_trade));
  recovered_bars.BeginTradeRecovery();
  ASSERT_EQ(live_trades.size(), 1U);
  ASSERT_TRUE(recovered_bars.OnTrade(live_trades[0]));
  ASSERT_TRUE(recovered_bars.CompleteTradeRecovery(recovered_trades));
  for (const feedhub::TradeTick& trade : recovered_trades) {
    ASSERT_TRUE(baseline_bars.OnTrade(trade));
  }
  ASSERT_TRUE(baseline_bars.OnTrade(live_trades[0]));
  ASSERT_TRUE(baseline_bars.OnTrade(final_trades[0]));
  ASSERT_TRUE(recovered_bars.OnTrade(final_trades[0]));
  ASSERT_EQ(recovered_closed.size(), baseline_closed.size());
  for (std::size_t index = 0; index < baseline_closed.size(); ++index) {
    EXPECT_EQ(recovered_closed[index].start_time_ns,
              baseline_closed[index].start_time_ns);
    EXPECT_EQ(recovered_closed[index].open, baseline_closed[index].open);
    EXPECT_EQ(recovered_closed[index].high, baseline_closed[index].high);
    EXPECT_EQ(recovered_closed[index].low, baseline_closed[index].low);
    EXPECT_EQ(recovered_closed[index].close, baseline_closed[index].close);
    EXPECT_EQ(recovered_closed[index].volume, baseline_closed[index].volume);
    EXPECT_EQ(recovered_closed[index].turnover,
              baseline_closed[index].turnover);
    EXPECT_FALSE(recovered_closed[index].is_incomplete);
  }

  MemoryKvState baseline_archive_state;
  MemoryMarketKvClient baseline_archive_client{baseline_archive_state};
  feedhub::KvMarketStore baseline_archive{baseline_archive_client};
  MemoryKvState recovered_archive_state;
  MemoryMarketKvClient recovered_archive_client{recovered_archive_state};
  feedhub::KvMarketStore recovered_archive{recovered_archive_client};

  const std::array recovered_ticks{
      MakeTick(recovered_trades[0], 11),
      MakeTick(recovered_trades[1], 12),
      MakeTick(recovered_trades[2], 13),
  };
  ASSERT_EQ(recovered_ticks.size(), 3U);
  const feedhub::MarketTickRecord initial_tick =
      MakeTick(initial_trade, 10);
  const feedhub::MarketTickRecord live_tick =
      MakeTick(live_trades[0], 16);
  const feedhub::MarketTickRecord final_tick =
      MakeTick(final_trades[0], 18);
  const std::array baseline_ticks{
      initial_tick,
      recovered_ticks[0],
      recovered_ticks[1],
      recovered_ticks[2],
      live_tick,
      final_tick,
  };
  ASSERT_TRUE(baseline_archive.WriteTicksBatch(baseline_ticks));

  const std::array latest_ticks{
      initial_tick,
      live_tick,
      final_tick,
  };
  ASSERT_TRUE(recovered_archive.WriteTicksBatch(latest_ticks));
  ASSERT_TRUE(recovered_archive.RegisterGap("feed", 11, 15));
  ASSERT_TRUE(recovered_archive.WriteTicksBatch(recovered_ticks));
  ASSERT_TRUE(recovered_archive.ResolveGap("feed", 11, 15));
  std::vector<feedhub::MarketGapRange> pending_gaps;
  ASSERT_TRUE(recovered_archive.PendingGaps("feed", &pending_gaps));
  EXPECT_TRUE(pending_gaps.empty());
  ASSERT_TRUE(recovered_archive.UpdateCheckpoint(
      "feed", {
                  .last_feed_seq_num = 18,
                  .timestamp_ns =
                      kBaseTimestampNs + 8 * kSecondNs,
              }));

  std::vector<feedhub::MarketTickRecord> baseline_loaded;
  std::vector<feedhub::MarketTickRecord> recovered_loaded;
  ASSERT_TRUE(baseline_archive.QueryTicks(
      kSymbolId, kBaseTimestampNs,
      kBaseTimestampNs + 10 * kSecondNs, 20, &baseline_loaded));
  ASSERT_TRUE(recovered_archive.QueryTicks(
      kSymbolId, kBaseTimestampNs,
      kBaseTimestampNs + 10 * kSecondNs, 20, &recovered_loaded));
  ASSERT_EQ(recovered_loaded.size(), baseline_loaded.size());
  for (std::size_t index = 0; index < baseline_loaded.size(); ++index) {
    EXPECT_EQ(recovered_loaded[index].feed_seq_num,
              baseline_loaded[index].feed_seq_num);
    EXPECT_EQ(recovered_loaded[index].timestamp_ns,
              baseline_loaded[index].timestamp_ns);
    EXPECT_EQ(recovered_loaded[index].price,
              baseline_loaded[index].price);
    EXPECT_EQ(recovered_loaded[index].qty,
              baseline_loaded[index].qty);
  }
}

}  // namespace
