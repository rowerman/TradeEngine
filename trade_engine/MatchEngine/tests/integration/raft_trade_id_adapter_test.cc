#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#include "matchcore/engine/egress_router.h"
#include "matchcore/integration/raft_trade_id_adapter.h"
#include "raftpd/metadata/id_allocator.h"

namespace {

class MemoryIdReserver {
 public:
  explicit MemoryIdReserver(trading::TradeId first_id = 1)
      : next_id_(first_id) {}

  raftkv::Status Reserve(std::uint32_t count, std::uint64_t* first_id) {
    reserved_counts_.push_back(count);
    if (fail_next_) {
      fail_next_ = false;
      return raftkv::Status::IOError("injected reservation failure");
    }
    *first_id = next_id_;
    next_id_ += count;
    return raftkv::Status::OK();
  }

  void FailNext() noexcept { fail_next_ = true; }

  [[nodiscard]] const std::vector<std::uint32_t>& reserved_counts()
      const noexcept {
    return reserved_counts_;
  }

 private:
  trading::TradeId next_id_;
  bool fail_next_{false};
  std::vector<std::uint32_t> reserved_counts_;
};

class RecordingFeedSink : public matchcore::MarketFeedSink {
 public:
  void PublishMarketFeed(const trading::MarketFeedFrame& frame) override {
    frames.push_back(frame);
  }

  std::vector<trading::MarketFeedFrame> frames;
};

class RecordingEventSink : public matchcore::MatchEventSink {
 public:
  void PublishMatchEvent(const trading::MatchEvent& event) override {
    events.push_back(event);
  }

  std::vector<trading::MatchEvent> events;
};

trading::TradeEvent MakeTrade(trading::TradeId local_trade_id) {
  return {
      .trade_id = local_trade_id,
      .symbol_id = 1,
      .aggressor_side = trading::Side::kBuy,
      .exec_price = 100,
      .exec_qty = 1,
      .maker_order_id = 10,
      .maker_account_id = 20,
      .maker_leaves_qty = 0,
      .taker_order_id = 30,
      .taker_account_id = 40,
      .taker_leaves_qty = 0,
      .timestamp_ns = local_trade_id,
  };
}

std::vector<trading::TradeId> TradeIds(const RecordingEventSink& sink) {
  std::vector<trading::TradeId> trade_ids;
  for (const trading::MatchEvent& event : sink.events) {
    if (const auto* trade = std::get_if<trading::TradeEvent>(&event)) {
      trade_ids.push_back(trade->trade_id);
    }
  }
  return trade_ids;
}

TEST(RaftPDTradeIdRangeAdapterTest,
     AllocatesMonotonicRangesAcrossReservedBatches) {
  MemoryIdReserver reserver;
  raftpd::IdAllocator allocator(
      [&reserver](std::uint32_t count, std::uint64_t* first_id) {
        return reserver.Reserve(count, first_id);
      },
      4);
  matchcore::RaftPDTradeIdRangeAdapter adapter(allocator);

  matchcore::TradeIdRange range;
  ASSERT_TRUE(adapter.Acquire(3, range));
  EXPECT_EQ(range.first, 1U);
  EXPECT_EQ(range.last, 3U);

  ASSERT_TRUE(adapter.Acquire(2, range));
  EXPECT_EQ(range.first, 5U);
  EXPECT_EQ(range.last, 6U);

  ASSERT_TRUE(adapter.Acquire(3, range));
  EXPECT_EQ(range.first, 9U);
  EXPECT_EQ(range.last, 11U);

  ASSERT_TRUE(adapter.Acquire(4, range));
  EXPECT_EQ(range.first, 13U);
  EXPECT_EQ(range.last, 16U);
  EXPECT_EQ(reserver.reserved_counts(),
            (std::vector<std::uint32_t>{4, 4, 4, 4}));
}

TEST(RaftPDTradeIdRangeAdapterTest,
     AllocatesRequestLargerThanConfiguredBatch) {
  MemoryIdReserver reserver;
  raftpd::IdAllocator allocator(
      [&reserver](std::uint32_t count, std::uint64_t* first_id) {
        return reserver.Reserve(count, first_id);
      },
      2);
  matchcore::RaftPDTradeIdRangeAdapter adapter(allocator);

  matchcore::TradeIdRange range;
  ASSERT_TRUE(adapter.Acquire(9, range));
  EXPECT_EQ(range.first, 1U);
  EXPECT_EQ(range.last, 9U);
  EXPECT_EQ(reserver.reserved_counts(),
            (std::vector<std::uint32_t>{9}));
}

TEST(RaftPDTradeIdRangeAdapterTest,
     RejectsZeroAndUnrepresentableRequestCounts) {
  MemoryIdReserver reserver;
  raftpd::IdAllocator allocator(
      [&reserver](std::uint32_t count, std::uint64_t* first_id) {
        return reserver.Reserve(count, first_id);
      });
  matchcore::RaftPDTradeIdRangeAdapter adapter(allocator);
  matchcore::TradeIdRange range{
      .first = 77,
      .last = 88,
  };

  EXPECT_FALSE(adapter.Acquire(0, range));
  EXPECT_FALSE(adapter.Acquire(
      static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max()) + 1,
      range));
  EXPECT_EQ(range.first, 77U);
  EXPECT_EQ(range.last, 88U);
  EXPECT_TRUE(reserver.reserved_counts().empty());
}

TEST(RaftPDTradeIdRangeAdapterTest,
     PropagatesStepDownWithoutChangingOutputRange) {
  MemoryIdReserver reserver;
  raftpd::IdAllocator allocator(
      [&reserver](std::uint32_t count, std::uint64_t* first_id) {
        return reserver.Reserve(count, first_id);
      },
      8);
  matchcore::RaftPDTradeIdRangeAdapter adapter(allocator);

  matchcore::TradeIdRange range;
  ASSERT_TRUE(adapter.Acquire(1, range));
  allocator.StepDown();

  range = {
      .first = 77,
      .last = 88,
  };
  EXPECT_FALSE(adapter.Acquire(1, range));
  EXPECT_EQ(range.first, 77U);
  EXPECT_EQ(range.last, 88U);
}

TEST(RaftPDTradeIdRangeAdapterTest,
     PropagatesReservationFailureWithoutChangingOutputRange) {
  MemoryIdReserver reserver;
  raftpd::IdAllocator allocator(
      [&reserver](std::uint32_t count, std::uint64_t* first_id) {
        return reserver.Reserve(count, first_id);
      },
      8);
  matchcore::RaftPDTradeIdRangeAdapter adapter(allocator);
  matchcore::TradeIdRange range{
      .first = 77,
      .last = 88,
  };

  reserver.FailNext();
  EXPECT_FALSE(adapter.Acquire(1, range));
  EXPECT_EQ(range.first, 77U);
  EXPECT_EQ(range.last, 88U);
}

TEST(RaftPDTradeIdRangeAdapterTest,
     EgressKeepsTradePendingWhenAllocatorStepsDown) {
  MemoryIdReserver reserver;
  raftpd::IdAllocator allocator(
      [&reserver](std::uint32_t count, std::uint64_t* first_id) {
        return reserver.Reserve(count, first_id);
      },
      2);
  matchcore::RaftPDTradeIdRangeAdapter adapter(allocator);
  matchcore::EgressQueue queue;
  std::array<matchcore::EgressQueue*, 1> queues{&queue};
  RecordingFeedSink feed;
  RecordingEventSink risk;
  RecordingEventSink oms;
  matchcore::EgressRouter router(queues, adapter, feed, risk, oms, 1, 2);

  ASSERT_TRUE(queue.TryPush(matchcore::ShardOutput{
      .seq_num = 1,
      .payload = trading::MatchEvent{MakeTrade(101)},
  }));
  ASSERT_TRUE(queue.TryPush(matchcore::ShardOutput{
      .seq_num = 2,
      .payload = trading::MatchEvent{MakeTrade(102)},
  }));
  EXPECT_EQ(router.DrainAvailable(2), 2U);
  const auto risk_trade_ids = TradeIds(risk);
  EXPECT_EQ(risk_trade_ids, (std::vector<trading::TradeId>{1, 2}));
  EXPECT_EQ(TradeIds(oms), risk_trade_ids);
  EXPECT_EQ(router.last_trade_id(), 2U);

  allocator.StepDown();
  ASSERT_TRUE(queue.TryPush(matchcore::ShardOutput{
      .seq_num = 3,
      .payload = trading::MatchEvent{MakeTrade(103)},
  }));

  EXPECT_EQ(router.DrainAvailable(1), 0U);
  EXPECT_EQ(TradeIds(risk), risk_trade_ids);
  EXPECT_EQ(TradeIds(oms), TradeIds(risk));
  EXPECT_EQ(feed.frames.size(), 2U);
  EXPECT_EQ(router.last_trade_id(), 2U);
}

TEST(RaftPDTradeIdRangeAdapterTest,
     RejectsEgressInitializationWhenAllocatorIsInactive) {
  MemoryIdReserver reserver;
  raftpd::IdAllocator allocator(
      [&reserver](std::uint32_t count, std::uint64_t* first_id) {
        return reserver.Reserve(count, first_id);
      },
      2);
  allocator.StepDown();
  matchcore::RaftPDTradeIdRangeAdapter adapter(allocator);
  matchcore::EgressQueue queue;
  std::array<matchcore::EgressQueue*, 1> queues{&queue};
  RecordingFeedSink feed;
  RecordingEventSink risk;
  RecordingEventSink oms;

  EXPECT_THROW(
      matchcore::EgressRouter(queues, adapter, feed, risk, oms, 1, 2),
      std::runtime_error);
}

}  // namespace
