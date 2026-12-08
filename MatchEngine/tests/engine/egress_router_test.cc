#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stop_token>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#include "matchcore/engine/egress_router.h"
#include "matchcore/engine/matching_shard.h"
#include "matchcore/engine/sequencer.h"

namespace {

class FakeTradeIdAllocator : public matchcore::TradeIdRangeAllocator {
 public:
  explicit FakeTradeIdAllocator(trading::TradeId first = 1000)
      : next_range_first_(first) {}

  bool Acquire(std::size_t min_count,
               matchcore::TradeIdRange& output) override {
    ++requests_;
    output = {
        .first = next_range_first_,
        .last = next_range_first_ + min_count - 1,
    };
    next_range_first_ = output.last + 100;
    return true;
  }

  [[nodiscard]] std::size_t requests() const noexcept {
    return requests_;
  }

 private:
  trading::TradeId next_range_first_;
  std::size_t requests_{0};
};

class RecordingFeedSink : public matchcore::MarketFeedSink {
 public:
  explicit RecordingFeedSink(std::size_t reserve = 0) {
    frames.reserve(reserve);
  }

  void PublishMarketFeed(const trading::MarketFeedFrame& frame) override {
    frames.push_back(frame);
  }

  std::vector<trading::MarketFeedFrame> frames;
};

class RecordingEventSink : public matchcore::MatchEventSink {
 public:
  explicit RecordingEventSink(std::size_t reserve = 0) {
    events.reserve(reserve);
  }

  void PublishMatchEvent(const trading::MatchEvent& event) override {
    events.push_back(event);
  }

  std::vector<trading::MatchEvent> events;
};

trading::L2LevelDelta MakeL2Delta(trading::Qty qty,
                                  trading::SymbolId symbol_id = 1) {
  return {
      .symbol_id = symbol_id,
      .side = trading::Side::kBuy,
      .price = 100,
      .new_total_qty = qty,
      .new_order_count = qty == 0 ? 0U : 1U,
  };
}

trading::TradeEvent MakeTrade(trading::TradeId local_trade_id,
                              trading::SymbolId symbol_id = 1) {
  return {
      .trade_id = local_trade_id,
      .symbol_id = symbol_id,
      .aggressor_side = trading::Side::kBuy,
      .exec_price = 100,
      .exec_qty = 1,
      .maker_order_id = 10,
      .maker_account_id = 20,
      .maker_leaves_qty = 0,
      .taker_order_id = 30,
      .taker_account_id = 40,
      .taker_leaves_qty = 0,
      .timestamp_ns = 1234,
  };
}

trading::OrderAckEvent MakeAck(trading::SymbolId symbol_id = 1) {
  return {
      .req_id = 1,
      .order_id = 10,
      .account_id = 20,
      .symbol_id = symbol_id,
      .side = trading::Side::kBuy,
      .order_type = trading::OrderType::kLimit,
      .price = 100,
      .qty = 1,
      .timestamp_ns = 1234,
  };
}

trading::OrderCommand MakeOrder(trading::SymbolId symbol_id,
                                trading::OrderId order_id,
                                trading::Side side,
                                trading::Price price,
                                trading::Qty qty) {
  return {
      .req_id = order_id,
      .cmd_type = trading::CmdType::kNewOrder,
      .side = side,
      .order_type = trading::OrderType::kLimit,
      .symbol_id = symbol_id,
      .order_id = order_id,
      .account_id = 1000 + order_id,
      .price = price,
      .qty = qty,
      .timestamp_ns = order_id,
  };
}

std::vector<trading::TradeId> TradeIdsFromEvents(
    const RecordingEventSink& sink) {
  std::vector<trading::TradeId> trade_ids;
  for (const auto& event : sink.events) {
    if (const auto* trade = std::get_if<trading::TradeEvent>(&event)) {
      trade_ids.push_back(trade->trade_id);
    }
  }
  return trade_ids;
}

TEST(EgressRouterTest, ResumesFeedSequenceAndPublishesExpectedFrames) {
  matchcore::EgressQueue queue;
  std::array<matchcore::EgressQueue*, 1> queues{&queue};
  FakeTradeIdAllocator allocator{1000};
  RecordingFeedSink feed;
  RecordingEventSink risk;
  RecordingEventSink oms;
  matchcore::EgressRouter router(queues, allocator, feed, risk, oms, 501, 4);

  ASSERT_TRUE(queue.TryPush(matchcore::ShardOutput{
      .seq_num = 1,
      .payload = MakeL2Delta(10),
  }));
  ASSERT_TRUE(queue.TryPush(matchcore::ShardOutput{
      .seq_num = 1,
      .payload = trading::MatchEvent{MakeTrade(99)},
  }));
  ASSERT_TRUE(queue.TryPush(matchcore::ShardOutput{
      .seq_num = 1,
      .payload = trading::MatchEvent{MakeAck()},
  }));
  ASSERT_TRUE(queue.TryPush(matchcore::ShardOutput{
      .seq_num = 1,
      .payload = MakeL2Delta(0),
  }));

  EXPECT_EQ(router.DrainAvailable(4), 4U);
  ASSERT_EQ(feed.frames.size(), 3U);
  EXPECT_EQ(feed.frames[0].feed_seq_num, 501U);
  EXPECT_EQ(feed.frames[1].feed_seq_num, 502U);
  EXPECT_EQ(feed.frames[2].feed_seq_num, 503U);
  EXPECT_EQ(feed.frames[0].frame_type,
            trading::MarketFeedFrameType::kL2LevelUpdate);
  EXPECT_EQ(feed.frames[1].frame_type,
            trading::MarketFeedFrameType::kTrade);
  EXPECT_EQ(feed.frames[2].flags, trading::kMarketFeedFlagDelete);
  EXPECT_EQ(feed.frames[2].qty, 0);
  EXPECT_EQ(router.last_feed_seq_num(), 503U);

  ASSERT_EQ(risk.events.size(), 2U);
  ASSERT_EQ(oms.events.size(), 2U);
  const auto* risk_trade =
      std::get_if<trading::TradeEvent>(&risk.events[0]);
  ASSERT_NE(risk_trade, nullptr);
  EXPECT_EQ(risk_trade->trade_id, 1000U);
  EXPECT_EQ(router.last_trade_id(), 1000U);
}

TEST(EgressRouterTest, ContinuesTradeIdsAcrossPreallocatedRanges) {
  matchcore::EgressQueue queue;
  std::array<matchcore::EgressQueue*, 1> queues{&queue};
  FakeTradeIdAllocator allocator{100};
  RecordingFeedSink feed;
  RecordingEventSink risk;
  RecordingEventSink oms;
  matchcore::EgressRouter router(queues, allocator, feed, risk, oms, 1, 2);

  for (trading::TradeId local_id = 1; local_id <= 5; ++local_id) {
    ASSERT_TRUE(queue.TryPush(matchcore::ShardOutput{
        .seq_num = local_id,
        .payload = trading::MatchEvent{MakeTrade(local_id)},
    }));
  }

  EXPECT_EQ(router.DrainAvailable(5), 5U);
  ASSERT_EQ(risk.events.size(), 5U);
  ASSERT_EQ(oms.events.size(), 5U);
  EXPECT_EQ(TradeIdsFromEvents(risk),
            (std::vector<trading::TradeId>{100, 101, 201, 202, 302}));
  EXPECT_EQ(TradeIdsFromEvents(oms), TradeIdsFromEvents(risk));
  EXPECT_EQ(allocator.requests(), 3U);
  EXPECT_EQ(router.last_trade_id(), 302U);
  ASSERT_EQ(feed.frames.size(), 5U);
  for (trading::SeqNum index = 0; index < feed.frames.size(); ++index) {
    EXPECT_EQ(feed.frames[index].feed_seq_num, index + 1);
  }
}

TEST(EgressRouterTest, AggregatesConcurrentCrossLevelTradesWithoutSequenceGaps) {
  constexpr std::size_t kRoundCount = 2000;
  constexpr std::size_t kSymbolCount = 8;
  constexpr std::size_t kShardCount = 4;
  constexpr std::size_t kCycleCount = kRoundCount * kSymbolCount;
  constexpr std::size_t kCommandCount = kCycleCount * 3;
  constexpr std::size_t kTradeCount = kCycleCount * 2;
  constexpr std::size_t kFeedCount = kCycleCount * 6;
  constexpr std::size_t kRiskEventCount = kCommandCount + kTradeCount;

  matchcore::Sequencer<kShardCount, 4096, 1024> sequencer;
  using Shard = matchcore::MatchingShard<8, 1024,
                                         matchcore::kEgressQueueCapacity>;
  std::array<std::unique_ptr<Shard>, kShardCount> shards;
  std::array<matchcore::EgressQueue*, kShardCount> queues{};
  for (std::size_t shard_id = 0; shard_id < kShardCount; ++shard_id) {
    shards[shard_id] =
        std::make_unique<Shard>(sequencer.ShardQueue(shard_id));
    queues[shard_id] = &shards[shard_id]->output_queue();
    for (trading::SymbolId symbol_id = static_cast<trading::SymbolId>(shard_id);
         symbol_id < kSymbolCount;
         symbol_id += static_cast<trading::SymbolId>(kShardCount)) {
      shards[shard_id]->RegisterSymbol(symbol_id);
    }
  }

  FakeTradeIdAllocator allocator{10'000};
  RecordingFeedSink feed{kFeedCount};
  RecordingEventSink risk{kRiskEventCount};
  RecordingEventSink oms{kRiskEventCount};
  matchcore::EgressRouter router(queues, allocator, feed, risk, oms, 1, 128);

  std::array<std::jthread, kShardCount> shard_threads;
  for (std::size_t shard_id = 0; shard_id < kShardCount; ++shard_id) {
    shard_threads[shard_id] = std::jthread([&, shard_id](std::stop_token stop) {
      shards[shard_id]->Run(stop, 64);
    });
  }
  std::jthread sequencer_thread(
      [&](std::stop_token stop) { sequencer.Run(stop, 256); });
  std::jthread egress_thread(
      [&](std::stop_token stop) { router.Run(stop, 256); });

  trading::OrderId order_id = 1;
  for (std::size_t round = 0; round < kRoundCount; ++round) {
    for (trading::SymbolId symbol_id = 0; symbol_id < kSymbolCount;
         ++symbol_id) {
      for (trading::Price price : {101, 102}) {
        const auto command =
            MakeOrder(symbol_id, order_id++, trading::Side::kSell, price, 1);
        while (!sequencer.Submit(command)) {
          std::this_thread::yield();
        }
      }
      const auto command =
          MakeOrder(symbol_id, order_id++, trading::Side::kBuy, 102, 2);
      while (!sequencer.Submit(command)) {
        std::this_thread::yield();
      }
    }
  }

  std::size_t processed_total = 0;
  while (processed_total < kCommandCount) {
    processed_total = 0;
    for (const auto& shard : shards) {
      processed_total += shard->processed_count();
    }
    if (processed_total < kCommandCount) {
      std::this_thread::yield();
    }
  }

  sequencer_thread.request_stop();
  sequencer_thread.join();
  for (auto& shard_thread : shard_threads) {
    shard_thread.request_stop();
  }
  for (auto& shard_thread : shard_threads) {
    shard_thread.join();
  }
  egress_thread.request_stop();
  egress_thread.join();

  ASSERT_EQ(processed_total, kCommandCount);
  ASSERT_EQ(risk.events.size(), kRiskEventCount);
  ASSERT_EQ(oms.events.size(), kRiskEventCount);
  ASSERT_EQ(feed.frames.size(), kFeedCount);

  for (std::size_t index = 0; index < feed.frames.size(); ++index) {
    ASSERT_EQ(feed.frames[index].feed_seq_num, index + 1);
  }
  EXPECT_EQ(router.last_feed_seq_num(), kFeedCount);

  const auto risk_trade_ids = TradeIdsFromEvents(risk);
  const auto oms_trade_ids = TradeIdsFromEvents(oms);
  ASSERT_EQ(risk_trade_ids.size(), kTradeCount);
  EXPECT_EQ(oms_trade_ids, risk_trade_ids);
  EXPECT_TRUE(std::is_sorted(risk_trade_ids.begin(), risk_trade_ids.end()));
  EXPECT_EQ(std::adjacent_find(risk_trade_ids.begin(), risk_trade_ids.end()),
            risk_trade_ids.end());

  const auto trade_frame_count =
      std::count_if(feed.frames.begin(), feed.frames.end(),
                    [](const trading::MarketFeedFrame& frame) {
                      return frame.frame_type ==
                             trading::MarketFeedFrameType::kTrade;
                    });
  EXPECT_EQ(static_cast<std::size_t>(trade_frame_count), kTradeCount);
}

}  // namespace
