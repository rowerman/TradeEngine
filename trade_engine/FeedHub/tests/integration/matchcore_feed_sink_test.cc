#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <thread>
#include <variant>

#include <gtest/gtest.h>

#include "feedhub/integration/matchcore_feed_sink.h"
#include "matchcore/engine/egress_router.h"

namespace {

using trading::MarketFeedFrame;
using trading::MarketFeedFrameType;

trading::MarketFeedFrame MakeFrame(std::size_t index) {
  const bool is_l2 = index % 2 == 0;
  const bool deleted = is_l2 && index % 7 == 0;
  trading::MarketFeedFrame frame{
      .feed_seq_num = index + 1,
      .timestamp_ns = index * 10 + 3,
      .price = static_cast<trading::Price>(1000 + index % 997),
      .qty = static_cast<trading::Qty>(
          is_l2 ? (deleted ? 0 : index % 500) : index % 500 + 1),
      .snapshot_id = index / 100,
      .symbol_id = static_cast<trading::SymbolId>(index % 17),
      .frame_type = is_l2 ? MarketFeedFrameType::kL2LevelUpdate
                          : MarketFeedFrameType::kTrade,
      .side = index % 2 == 0 ? trading::Side::kBuy : trading::Side::kSell,
      .flags = static_cast<std::uint8_t>(
          (deleted ? trading::kMarketFeedFlagDelete : 0) |
          (index % 5 == 0 ? trading::kMarketFeedFlagSnapshot : 0)),
  };
  return frame;
}

void ExpectFrameBytesEqual(const MarketFeedFrame& expected,
                           const MarketFeedFrame& actual) {
  EXPECT_EQ(std::memcmp(&expected, &actual, sizeof(expected)), 0);
}

class FakeTradeIdAllocator : public matchcore::TradeIdRangeAllocator {
 public:
  bool Acquire(std::size_t min_count,
               matchcore::TradeIdRange& output) override {
    output = {.first = 100, .last = 100 + min_count - 1};
    return true;
  }
};

class NullEventSink : public matchcore::MatchEventSink {
 public:
  void PublishMatchEvent(const trading::MatchEvent&) override {}
};

TEST(MatchCoreFeedSinkAdapterTest, RejectsZeroCapacity) {
  EXPECT_THROW(
      feedhub::MatchCoreFeedSinkAdapter{0},
      std::invalid_argument);
}

TEST(MatchCoreFeedSinkAdapterTest, CopiesAllFieldsWithoutLifetimeDependency) {
  feedhub::MatchCoreFeedSinkAdapter sink{4};
  MarketFeedFrame source{
      .feed_seq_num = 42,
      .timestamp_ns = 123456,
      .price = -987,
      .qty = 654,
      .snapshot_id = 77,
      .symbol_id = 9,
      .frame_type = MarketFeedFrameType::kSnapshotEnd,
      .side = trading::Side::kSell,
      .flags = static_cast<std::uint8_t>(
          trading::kMarketFeedFlagDelete |
          trading::kMarketFeedFlagSnapshot),
  };
  const MarketFeedFrame expected = source;

  sink.PublishMarketFeed(source);
  source = MakeFrame(999);

  const auto actual = sink.WaitPop();
  ASSERT_TRUE(actual.has_value());
  ExpectFrameBytesEqual(expected, *actual);
  EXPECT_EQ(sink.size(), 0U);
}

TEST(MatchCoreFeedSinkAdapterTest, IntegratesWithEgressRouter) {
  matchcore::EgressQueue output_queue;
  std::array<matchcore::EgressQueue*, 1> queues{&output_queue};
  FakeTradeIdAllocator allocator;
  NullEventSink risk_sink;
  NullEventSink oms_sink;
  feedhub::MatchCoreFeedSinkAdapter feed_sink{4};
  matchcore::EgressRouter router(
      queues, allocator, feed_sink, risk_sink, oms_sink, 501, 8);

  ASSERT_TRUE(output_queue.TryPush(matchcore::ShardOutput{
      .seq_num = 1,
      .payload = trading::L2LevelDelta{
          .symbol_id = 7,
          .side = trading::Side::kBuy,
          .price = 123,
          .new_total_qty = 15,
          .new_order_count = 2,
      },
  }));
  ASSERT_TRUE(output_queue.TryPush(matchcore::ShardOutput{
      .seq_num = 2,
      .payload = trading::MatchEvent{trading::TradeEvent{
          .trade_id = 1,
          .symbol_id = 8,
          .aggressor_side = trading::Side::kSell,
          .exec_price = 456,
          .exec_qty = 3,
          .timestamp_ns = 789,
      }},
  }));
  ASSERT_TRUE(output_queue.TryPush(matchcore::ShardOutput{
      .seq_num = 3,
      .payload = trading::L2LevelDelta{
          .symbol_id = 7,
          .side = trading::Side::kSell,
          .price = 124,
          .new_total_qty = 0,
          .new_order_count = 0,
      },
  }));

  ASSERT_EQ(router.DrainAvailable(3), 3U);
  const auto first = feed_sink.WaitPop();
  const auto second = feed_sink.WaitPop();
  const auto third = feed_sink.WaitPop();
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(second.has_value());
  ASSERT_TRUE(third.has_value());

  EXPECT_EQ(first->feed_seq_num, 501U);
  EXPECT_EQ(first->frame_type, MarketFeedFrameType::kL2LevelUpdate);
  EXPECT_EQ(first->side, trading::Side::kBuy);
  EXPECT_EQ(first->price, 123);
  EXPECT_EQ(first->qty, 15);
  EXPECT_EQ(first->flags, 0);

  EXPECT_EQ(second->feed_seq_num, 502U);
  EXPECT_EQ(second->frame_type, MarketFeedFrameType::kTrade);
  EXPECT_EQ(second->side, trading::Side::kSell);
  EXPECT_EQ(second->price, 456);
  EXPECT_EQ(second->qty, 3);
  EXPECT_EQ(second->timestamp_ns, 789U);

  EXPECT_EQ(third->feed_seq_num, 503U);
  EXPECT_EQ(third->frame_type, MarketFeedFrameType::kL2LevelUpdate);
  EXPECT_EQ(third->flags, trading::kMarketFeedFlagDelete);
  EXPECT_EQ(third->qty, 0);
}

TEST(MatchCoreFeedSinkAdapterTest, PreservesOrderUnderBackpressure) {
  constexpr std::size_t kFrameCount = 100'000;
  constexpr std::size_t kCapacity = 64;
  feedhub::MatchCoreFeedSinkAdapter sink{kCapacity};

  std::jthread producer([&sink] {
    for (std::size_t index = 0; index < kFrameCount; ++index) {
      sink.PublishMarketFeed(MakeFrame(index));
    }
  });

  bool lost_frame = false;
  std::size_t mismatched_frames = 0;
  for (std::size_t index = 0; index < kFrameCount; ++index) {
    const auto actual = sink.WaitPop();
    if (!actual.has_value()) {
      lost_frame = true;
      break;
    }
    const auto expected = MakeFrame(index);
    if (std::memcmp(&expected, &*actual, sizeof(expected)) != 0) {
      ++mismatched_frames;
    }
    EXPECT_LE(sink.size(), kCapacity);
  }
  producer.join();

  EXPECT_FALSE(lost_frame);
  EXPECT_EQ(mismatched_frames, 0U);
  EXPECT_TRUE(sink.empty());
}

TEST(MatchCoreFeedSinkAdapterTest, CloseWakesConsumerAndAllowsDrain) {
  feedhub::MatchCoreFeedSinkAdapter sink{2};
  const MarketFeedFrame expected = MakeFrame(7);
  sink.PublishMarketFeed(expected);
  sink.Close();

  const auto actual = sink.WaitPop();
  ASSERT_TRUE(actual.has_value());
  ExpectFrameBytesEqual(expected, *actual);
  EXPECT_FALSE(sink.WaitPop().has_value());

  sink.PublishMarketFeed(MakeFrame(8));
  MarketFeedFrame ignored;
  EXPECT_FALSE(sink.TryPop(ignored));
}

}  // namespace

