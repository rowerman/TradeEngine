#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "feedhub/book/l2_order_book.h"
#include "matchcore/book/order_book.h"

namespace {

trading::OrderCommand MakeNewOrder(
    trading::OrderId order_id,
    trading::Side side,
    trading::Price price,
    trading::Qty qty,
    trading::SymbolId symbol_id = 1) {
  return {
      .req_id = order_id,
      .cmd_type = trading::CmdType::kNewOrder,
      .side = side,
      .order_type = trading::OrderType::kLimit,
      .symbol_id = symbol_id,
      .order_id = order_id,
      .account_id = 1000,
      .price = price,
      .qty = qty,
      .timestamp_ns = order_id,
  };
}

trading::OrderCommand MakeCancel(
    trading::OrderId order_id,
    trading::SymbolId symbol_id = 1) {
  return {
      .req_id = order_id + 100'000,
      .cmd_type = trading::CmdType::kCancelOrder,
      .symbol_id = symbol_id,
      .order_id = order_id,
      .account_id = 1000,
      .timestamp_ns = order_id + 100'000,
  };
}

trading::L2LevelDelta MakeLevel(
    trading::Side side,
    trading::Price price,
    trading::Qty qty,
    std::uint32_t order_count,
    trading::SymbolId symbol_id = 1) {
  return {
      .symbol_id = symbol_id,
      .side = side,
      .price = price,
      .new_total_qty = qty,
      .new_order_count = order_count,
  };
}

class ApplyingDeltaSink {
 public:
  explicit ApplyingDeltaSink(feedhub::L2OrderBook& book) : book_(book) {}

  void OnMatchEvent(const trading::MatchEvent&) {}

  void OnL2Delta(const trading::L2LevelDelta& delta) {
    ++feed_seq_num_;
    ASSERT_TRUE(book_.ApplyDelta(
        delta, feed_seq_num_, feed_seq_num_ * 1'000'000ULL));
  }

 private:
  feedhub::L2OrderBook& book_;
  trading::SeqNum feed_seq_num_{0};
};

void ExpectMatchesMatchCore(matchcore::OrderBook<64>& core,
                            const feedhub::L2OrderBook& book,
                            std::size_t depth) {
  const feedhub::L2Snapshot snapshot = book.GetTopN(depth);
  const auto expected_bids =
      core.ExportL2Snapshot(trading::Side::kBuy, depth);
  const auto expected_asks =
      core.ExportL2Snapshot(trading::Side::kSell, depth);

  ASSERT_EQ(snapshot.bid_count, expected_bids.size());
  ASSERT_EQ(snapshot.ask_count, expected_asks.size());
  for (std::size_t index = 0; index < expected_bids.size(); ++index) {
    EXPECT_EQ(snapshot.bids[index].price, expected_bids[index].price);
    EXPECT_EQ(snapshot.bids[index].total_qty,
              expected_bids[index].new_total_qty);
    EXPECT_EQ(snapshot.bids[index].order_count,
              expected_bids[index].new_order_count);
  }
  for (std::size_t index = 0; index < expected_asks.size(); ++index) {
    EXPECT_EQ(snapshot.asks[index].price, expected_asks[index].price);
    EXPECT_EQ(snapshot.asks[index].total_qty,
              expected_asks[index].new_total_qty);
    EXPECT_EQ(snapshot.asks[index].order_count,
              expected_asks[index].new_order_count);
  }
}

TEST(L2OrderBookTest, MatchesMatchCoreTopFiveSnapshot) {
  matchcore::OrderBook<64> core{1};
  feedhub::L2OrderBook book{1};
  ApplyingDeltaSink sink{book};

  trading::OrderId order_id = 1;
  for (int level = 0; level < 12; ++level) {
    EXPECT_TRUE(core.Process(
        MakeNewOrder(order_id++, trading::Side::kBuy,
                     static_cast<trading::Price>(101 - level),
                     static_cast<trading::Qty>(10 + level)),
        sink));
  }
  EXPECT_TRUE(core.Process(
      MakeNewOrder(order_id++, trading::Side::kBuy, 101, 5), sink));
  for (int level = 0; level < 12; ++level) {
    EXPECT_TRUE(core.Process(
        MakeNewOrder(order_id++, trading::Side::kSell,
                     static_cast<trading::Price>(110 + level),
                     static_cast<trading::Qty>(20 + level)),
        sink));
  }
  ExpectMatchesMatchCore(core, book, 5);

  EXPECT_TRUE(core.Process(MakeCancel(1), sink));
  EXPECT_TRUE(core.Process(MakeCancel(13), sink));
  ExpectMatchesMatchCore(core, book, 5);
  EXPECT_EQ(book.BestBid(), 100);
}

TEST(L2OrderBookTest, ExposesBestPricesMidPriceAndSpread) {
  feedhub::L2OrderBook book{1};
  EXPECT_FALSE(book.MidPrice().has_value());
  EXPECT_FALSE(book.Spread().has_value());

  EXPECT_TRUE(book.ApplyDelta(
      MakeLevel(trading::Side::kBuy, 100, 10, 2), 1, 1));
  EXPECT_FALSE(book.MidPrice().has_value());
  EXPECT_TRUE(book.ApplyDelta(
      MakeLevel(trading::Side::kSell, 110, 20, 3), 2, 2));

  EXPECT_EQ(book.BestBid(), 100);
  EXPECT_EQ(book.BestAsk(), 110);
  EXPECT_DOUBLE_EQ(*book.MidPrice(), 105.0);
  EXPECT_EQ(book.Spread(), 10);
}

TEST(L2OrderBookTest, RejectsInvalidAndCrossingDeltasAtomically) {
  feedhub::L2OrderBook book{1};
  ASSERT_TRUE(book.ApplyDelta(
      MakeLevel(trading::Side::kBuy, 100, 10, 1), 1, 1));
  ASSERT_TRUE(book.ApplyDelta(
      MakeLevel(trading::Side::kSell, 110, 20, 1), 2, 2));

  EXPECT_FALSE(book.ApplyDelta(
      MakeLevel(trading::Side::kBuy, 100, 10, 1, 2), 3, 3));
  EXPECT_FALSE(book.ApplyDelta(
      MakeLevel(trading::Side::kBuy, 111, 5, 1), 4, 4));
  EXPECT_FALSE(book.ApplyDelta(
      MakeLevel(trading::Side::kBuy, 100, -1, 1), 5, 5));
  EXPECT_FALSE(book.ApplyDelta(
      MakeLevel(trading::Side::kBuy, 100, 0, 1), 6, 6));
  EXPECT_FALSE(book.ApplyDelta(
      MakeLevel(trading::Side::kBuy, 100, 1, 0), 7, 7));

  const auto snapshot = book.GetTopN();
  EXPECT_EQ(snapshot.last_feed_seq_num, 2U);
  EXPECT_EQ(snapshot.bids[0].price, 100);
  EXPECT_EQ(snapshot.asks[0].price, 110);
}

TEST(L2OrderBookTest, AuthoritativeDeltaAllowsAuctionCrossingState) {
  feedhub::L2OrderBook book{1};
  ASSERT_TRUE(book.ApplyDeltaAuthoritative(
      MakeLevel(trading::Side::kBuy, 100, 10, 1), 1, 1));
  ASSERT_TRUE(book.ApplyDeltaAuthoritative(
      MakeLevel(trading::Side::kSell, 100, 10, 1), 2, 2));

  const feedhub::L2Snapshot crossed = book.GetTopN();
  EXPECT_EQ(crossed.bid_count, 1U);
  EXPECT_EQ(crossed.ask_count, 1U);
  EXPECT_EQ(crossed.bids[0].price, 100);
  EXPECT_EQ(crossed.asks[0].price, 100);

  ASSERT_TRUE(book.ApplyDeltaAuthoritative(
      MakeLevel(trading::Side::kSell, 100, 0, 0), 3, 3));
  const feedhub::L2Snapshot settled = book.GetTopN();
  EXPECT_EQ(settled.bid_count, 1U);
  EXPECT_EQ(settled.ask_count, 0U);
  EXPECT_EQ(settled.last_feed_seq_num, 3U);
}

TEST(L2OrderBookTest, SamplesByMarketTimeWithoutDuplicatePeriods) {
  feedhub::L2OrderBook book{1};
  std::vector<feedhub::L2Snapshot> samples;
  book.SetSnapshotCallback(
      [&samples, &book](const feedhub::L2Snapshot& snapshot) {
        EXPECT_EQ(book.GetTopN(1).last_feed_seq_num,
                  snapshot.last_feed_seq_num);
        samples.push_back(snapshot);
      },
      std::chrono::seconds{1});

  constexpr std::uint64_t kSecond = 1'000'000'000ULL;
  EXPECT_TRUE(book.ApplyDelta(
      MakeLevel(trading::Side::kBuy, 100, 1, 1), 1, kSecond / 10));
  EXPECT_TRUE(samples.empty());
  EXPECT_TRUE(book.ApplyDelta(
      MakeLevel(trading::Side::kBuy, 100, 2, 1), 2,
      kSecond + kSecond / 10 - 1));
  EXPECT_TRUE(samples.empty());
  EXPECT_TRUE(book.ApplyDelta(
      MakeLevel(trading::Side::kBuy, 100, 3, 1), 3,
      kSecond + kSecond / 10));
  ASSERT_EQ(samples.size(), 1U);
  EXPECT_EQ(samples[0].last_feed_seq_num, 3U);
  EXPECT_EQ(samples[0].bids[0].total_qty, 3);

  EXPECT_TRUE(book.ApplyDelta(
      MakeLevel(trading::Side::kBuy, 100, 4, 1), 4,
      2 * kSecond));
  EXPECT_EQ(samples.size(), 1U);
  EXPECT_TRUE(book.ApplyDelta(
      MakeLevel(trading::Side::kBuy, 100, 5, 1), 5,
      3 * kSecond + kSecond / 10));
  ASSERT_EQ(samples.size(), 2U);
  EXPECT_EQ(samples[1].last_feed_seq_num, 5U);

  book.SetSnapshotCallback({}, std::chrono::nanoseconds::zero());
  EXPECT_TRUE(book.ApplyDelta(
      MakeLevel(trading::Side::kBuy, 100, 6, 1), 6,
      5 * kSecond));
  EXPECT_EQ(samples.size(), 2U);
}

TEST(L2OrderBookTest, ResetReplacesStateOrLeavesItUntouched) {
  feedhub::L2OrderBook book{1};
  ASSERT_TRUE(book.ApplyDelta(
      MakeLevel(trading::Side::kBuy, 90, 1, 1), 1, 1));

  const std::array replacement{
      MakeLevel(trading::Side::kBuy, 101, 11, 2),
      MakeLevel(trading::Side::kBuy, 100, 10, 1),
      MakeLevel(trading::Side::kSell, 110, 20, 3),
  };
  ASSERT_TRUE(book.ResetFromSnapshot(replacement, 50, 100));
  auto snapshot = book.GetTopN(2);
  EXPECT_EQ(snapshot.last_feed_seq_num, 50U);
  EXPECT_EQ(snapshot.timestamp_ns, 100U);
  EXPECT_EQ(snapshot.bid_count, 2U);
  EXPECT_EQ(snapshot.bids[0].price, 101);
  EXPECT_EQ(snapshot.bids[1].price, 100);

  const std::array invalid{
      MakeLevel(trading::Side::kBuy, 120, 1, 1),
      MakeLevel(trading::Side::kSell, 110, 1, 1),
  };
  EXPECT_FALSE(book.ResetFromSnapshot(invalid, 51, 101));
  snapshot = book.GetTopN();
  EXPECT_EQ(snapshot.last_feed_seq_num, 50U);
  EXPECT_EQ(snapshot.bids[0].price, 101);
}

TEST(L2OrderBookTest, ConcurrentQueriesObserveCompleteSnapshots) {
  constexpr std::uint64_t kUpdateCount = 100'000;
  feedhub::L2OrderBook book{1};
  const std::array baseline{
      MakeLevel(trading::Side::kBuy, 100, 1, 1),
      MakeLevel(trading::Side::kSell, 110, 1, 1),
  };
  ASSERT_TRUE(book.ResetFromSnapshot(baseline, 0, 0));

  std::atomic<bool> done{false};
  std::atomic<std::uint64_t> query_errors{0};
  std::array<std::jthread, 2> readers;
  for (auto& reader : readers) {
    reader = std::jthread([&book, &done, &query_errors] {
      while (!done.load(std::memory_order_acquire)) {
        const auto snapshot = book.GetTopN();
        if (snapshot.symbol_id != 1 || snapshot.bid_count != 1 ||
            snapshot.ask_count != 1 || snapshot.bids[0].price != 100 ||
            snapshot.asks[0].price != 110) {
          query_errors.fetch_add(1, std::memory_order_relaxed);
        }
      }
    });
  }

  for (std::uint64_t update = 1; update <= kUpdateCount; ++update) {
    ASSERT_TRUE(book.ApplyDelta(
        MakeLevel(trading::Side::kBuy, 100,
                  static_cast<trading::Qty>(update % 1000 + 1), 1),
        update, update));
  }
  done.store(true, std::memory_order_release);
  for (auto& reader : readers) {
    reader.join();
  }
  EXPECT_EQ(query_errors.load(std::memory_order_relaxed), 0U);
}

TEST(L2OrderBookTest, UpdatesDeepLevelWithoutChangingTopTen) {
  feedhub::L2OrderBook book{1};
  trading::SeqNum sequence = 0;
  for (trading::Price price = 112; price > 100; --price) {
    ++sequence;
    ASSERT_TRUE(book.ApplyDelta(
        MakeLevel(trading::Side::kBuy, price, 1, 1),
        sequence, sequence));
  }

  ++sequence;
  ASSERT_TRUE(book.ApplyDelta(
      MakeLevel(trading::Side::kBuy, 102, 90, 2),
      sequence, sequence));
  feedhub::L2Snapshot snapshot = book.GetTopN();
  EXPECT_EQ(snapshot.last_feed_seq_num, sequence);
  EXPECT_EQ(snapshot.bid_count, feedhub::kMaxL2Depth);
  EXPECT_EQ(snapshot.bids[0].price, 112);
  EXPECT_EQ(snapshot.bids[9].price, 103);

  ++sequence;
  ASSERT_TRUE(book.ApplyDelta(
      MakeLevel(trading::Side::kBuy, 103, 0, 0),
      sequence, sequence));
  snapshot = book.GetTopN();
  EXPECT_EQ(snapshot.bids[9].price, 102);
  EXPECT_EQ(snapshot.bids[9].total_qty, 90);
  EXPECT_EQ(snapshot.bids[9].order_count, 2);

  ++sequence;
  ASSERT_TRUE(book.ApplyDelta(
      MakeLevel(trading::Side::kBuy, 101, 0, 0),
      sequence, sequence));
  EXPECT_EQ(book.GetTopN().last_feed_seq_num, sequence);
  EXPECT_EQ(book.GetTopN().bids[9].price, 102);
}

TEST(L2OrderBookTest, BuffersAndReplaysRecoveryEvents) {
  feedhub::L2OrderBook book{1};
  ASSERT_TRUE(book.ApplyDelta(
      MakeLevel(trading::Side::kBuy, 95, 1, 1), 2, 2));

  book.BeginRecovery();
  EXPECT_EQ(book.state(), feedhub::L2BookState::kRecovering);
  EXPECT_FALSE(book.BestBid().has_value());
  EXPECT_EQ(book.GetTopN().bid_count, 0U);
  EXPECT_EQ(book.GetTopN().ask_count, 0U);

  ASSERT_TRUE(book.ApplyDelta(
      MakeLevel(trading::Side::kBuy, 98, 7, 1), 6, 6));
  ASSERT_TRUE(book.ApplyDelta(
      MakeLevel(trading::Side::kSell, 111, 9, 1), 9, 9));
  EXPECT_EQ(book.pending_delta_count(), 2U);

  const std::array snapshot{
      MakeLevel(trading::Side::kBuy, 100, 10, 2),
      MakeLevel(trading::Side::kSell, 110, 20, 3),
  };
  const std::array recovered{
      feedhub::L2RecoveryDelta{
          .delta =
              MakeLevel(trading::Side::kBuy, 99, 5, 1),
          .feed_seq_num = 8,
          .timestamp_ns = 8,
      },
  };
  ASSERT_TRUE(book.CompleteRecovery(snapshot, 7, 7, recovered));

  EXPECT_EQ(book.state(), feedhub::L2BookState::kNormal);
  EXPECT_EQ(book.pending_delta_count(), 0U);
  const feedhub::L2Snapshot loaded = book.GetTopN();
  EXPECT_EQ(loaded.last_feed_seq_num, 9U);
  EXPECT_EQ(loaded.timestamp_ns, 9U);
  ASSERT_EQ(loaded.bid_count, 2U);
  EXPECT_EQ(loaded.bids[0].price, 100);
  EXPECT_EQ(loaded.bids[0].total_qty, 10);
  EXPECT_EQ(loaded.bids[1].price, 99);
  EXPECT_EQ(loaded.asks[0].price, 110);
  ASSERT_EQ(loaded.ask_count, 2U);
  EXPECT_EQ(loaded.asks[1].price, 111);
}

TEST(L2OrderBookTest, FailedRecoveryKeepsPendingDeltasAndRecoveringState) {
  feedhub::L2OrderBook book{1};
  book.BeginRecovery();
  ASSERT_TRUE(book.ApplyDelta(
      MakeLevel(trading::Side::kBuy, 99, 5, 1), 8, 8));

  const std::array snapshot{
      MakeLevel(trading::Side::kBuy, 100, 10, 2),
      MakeLevel(trading::Side::kSell, 110, 20, 3),
  };
  const std::array duplicate_recovered{
      feedhub::L2RecoveryDelta{
          .delta =
              MakeLevel(trading::Side::kBuy, 98, 4, 1),
          .feed_seq_num = 8,
          .timestamp_ns = 8,
      },
  };
  EXPECT_FALSE(book.CompleteRecovery(
      snapshot, 7, 7, duplicate_recovered));
  EXPECT_EQ(book.state(), feedhub::L2BookState::kRecovering);
  EXPECT_EQ(book.pending_delta_count(), 1U);
  EXPECT_FALSE(book.BestBid().has_value());

  EXPECT_TRUE(book.CompleteRecovery(snapshot, 7, 7, {}));
  EXPECT_EQ(book.state(), feedhub::L2BookState::kNormal);
  EXPECT_EQ(book.GetTopN().bids[0].price, 100);
  EXPECT_EQ(book.GetTopN().bids[1].price, 99);
}

}  // namespace

