#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "feedhub/aggregator/bar_aggregator.h"

namespace {

constexpr std::uint64_t kSecond = 1'000'000'000ULL;
constexpr std::uint64_t kMinute = 60 * kSecond;
constexpr std::uint64_t kFiveMinutes = 5 * kMinute;
constexpr std::uint64_t kDay = 86'400 * kSecond;

feedhub::TradeTick MakeTrade(
    std::uint64_t timestamp_ns,
    trading::Price price,
    trading::Qty qty,
    trading::SymbolId symbol_id = 1,
    bool is_test = false) {
  return {
      .symbol_id = symbol_id,
      .timestamp_ns = timestamp_ns,
      .price = price,
      .qty = qty,
      .is_test = is_test,
  };
}

TEST(BarAggregatorTest, AggregatesMultiplePeriodsWithExactVwap) {
  feedhub::BarAggregator aggregator{
      1, {feedhub::BarPeriod::k1s, feedhub::BarPeriod::k1m}};
  std::vector<feedhub::OhlcvBar> closed;
  [[maybe_unused]] const auto observer_id =
      aggregator.AddBarClosedCallback(
          [&closed](const feedhub::OhlcvBar& bar) {
            closed.push_back(bar);
          });

  ASSERT_TRUE(aggregator.OnTrade(MakeTrade(0, 100, 10)));
  ASSERT_TRUE(aggregator.OnTrade(MakeTrade(200'000'000, 110, 5)));
  ASSERT_TRUE(aggregator.OnTrade(MakeTrade(500'000'000, 90, 15)));
  ASSERT_TRUE(aggregator.OnTrade(MakeTrade(1'200'000'000, 105, 2)));
  ASSERT_TRUE(aggregator.OnTrade(MakeTrade(kMinute, 120, 3)));

  ASSERT_EQ(closed.size(), 3U);
  const auto first_second = closed[0];
  EXPECT_EQ(first_second.symbol_id, 1U);
  EXPECT_EQ(first_second.period, feedhub::BarPeriod::k1s);
  EXPECT_EQ(first_second.start_time_ns, 0U);
  EXPECT_EQ(first_second.end_time_ns, kSecond);
  EXPECT_EQ(first_second.open, 100);
  EXPECT_EQ(first_second.high, 110);
  EXPECT_EQ(first_second.low, 90);
  EXPECT_EQ(first_second.close, 90);
  EXPECT_EQ(first_second.volume, 30);
  EXPECT_EQ(first_second.turnover, 2'900);
  ASSERT_TRUE(first_second.Vwap().has_value());
  EXPECT_DOUBLE_EQ(*first_second.Vwap(), 2'900.0 / 30.0);

  const auto second_second = closed[1];
  EXPECT_EQ(second_second.start_time_ns, kSecond);
  EXPECT_EQ(second_second.open, 105);
  EXPECT_EQ(second_second.volume, 2);

  const auto first_minute = closed[2];
  EXPECT_EQ(first_minute.period, feedhub::BarPeriod::k1m);
  EXPECT_EQ(first_minute.start_time_ns, 0U);
  EXPECT_EQ(first_minute.end_time_ns, kMinute);
  EXPECT_EQ(first_minute.open, 100);
  EXPECT_EQ(first_minute.high, 110);
  EXPECT_EQ(first_minute.low, 90);
  EXPECT_EQ(first_minute.close, 105);
  EXPECT_EQ(first_minute.volume, 32);
  EXPECT_EQ(first_minute.turnover, 3'110);
}

TEST(BarAggregatorTest, ClosesFiveMinuteAndUtcDayAtAlignedBoundary) {
  feedhub::BarAggregator aggregator{
      1, {feedhub::BarPeriod::k5m, feedhub::BarPeriod::k1d}};
  std::vector<feedhub::OhlcvBar> closed;
  [[maybe_unused]] const auto observer_id =
      aggregator.AddBarClosedCallback(
          [&closed](const feedhub::OhlcvBar& bar) {
            closed.push_back(bar);
          });

  ASSERT_TRUE(aggregator.OnTrade(MakeTrade(kDay - 1, 10, 1)));
  ASSERT_TRUE(aggregator.OnTrade(MakeTrade(kDay, 11, 2)));

  ASSERT_EQ(closed.size(), 2U);
  EXPECT_EQ(closed[0].period, feedhub::BarPeriod::k5m);
  EXPECT_EQ(closed[0].start_time_ns, kDay - kFiveMinutes);
  EXPECT_EQ(closed[0].end_time_ns, kDay);
  EXPECT_EQ(closed[1].period, feedhub::BarPeriod::k1d);
  EXPECT_EQ(closed[1].start_time_ns, 0U);
  EXPECT_EQ(closed[1].end_time_ns, kDay);
}

TEST(BarAggregatorTest, FiltersInvalidBatchAndMulticastsObservers) {
  feedhub::BarAggregator aggregator{1, {feedhub::BarPeriod::k1s}};
  std::vector<std::uint64_t> first_observer;
  std::vector<std::uint64_t> second_observer;
  std::vector<int> callback_order;
  const auto first_id = aggregator.AddBarClosedCallback(
      [&first_observer, &callback_order](const feedhub::OhlcvBar& bar) {
        first_observer.push_back(bar.start_time_ns);
        callback_order.push_back(1);
      });
  const auto second_id = aggregator.AddBarClosedCallback(
      [&second_observer, &callback_order](const feedhub::OhlcvBar& bar) {
        second_observer.push_back(bar.start_time_ns);
        callback_order.push_back(2);
      });

  const std::array trades{
      MakeTrade(0, 100, 1),
      MakeTrade(0, 100, 1, 2),
      MakeTrade(0, 100, 1, 1, true),
      MakeTrade(0, 0, 1),
      MakeTrade(0, 100, 0),
      MakeTrade(kSecond, 101, 1),
  };
  EXPECT_EQ(aggregator.OnTrades(trades), 2U);
  EXPECT_EQ(first_observer, (std::vector<std::uint64_t>{0}));
  EXPECT_EQ(second_observer, (std::vector<std::uint64_t>{0}));
  EXPECT_EQ(callback_order, (std::vector<int>{1, 2}));

  EXPECT_TRUE(aggregator.RemoveBarClosedCallback(first_id));
  EXPECT_FALSE(aggregator.RemoveBarClosedCallback(first_id));
  EXPECT_FALSE(aggregator.RemoveBarClosedCallback(0));
  ASSERT_TRUE(aggregator.OnTrade(MakeTrade(2 * kSecond, 102, 1)));
  EXPECT_EQ(first_observer.size(), 1U);
  EXPECT_EQ(second_observer,
            (std::vector<std::uint64_t>{0, kSecond}));
  EXPECT_EQ(callback_order, (std::vector<int>{1, 2, 2}));
  EXPECT_TRUE(aggregator.RemoveBarClosedCallback(second_id));
}

TEST(BarAggregatorTest, MarksOnlyCurrentBarsIncomplete) {
  feedhub::BarAggregator aggregator{
      1, {feedhub::BarPeriod::k1s, feedhub::BarPeriod::k1m}};
  EXPECT_EQ(aggregator.MarkCurrentBarsIncomplete(), 0U);

  ASSERT_TRUE(aggregator.OnTrade(MakeTrade(0, 100, 1)));
  EXPECT_EQ(aggregator.MarkCurrentBarsIncomplete(), 2U);
  std::vector<feedhub::OhlcvBar> closed;
  [[maybe_unused]] const auto observer_id =
      aggregator.AddBarClosedCallback(
          [&closed](const feedhub::OhlcvBar& bar) {
            closed.push_back(bar);
          });

  ASSERT_TRUE(aggregator.OnTrade(MakeTrade(kSecond, 101, 1)));
  ASSERT_EQ(closed.size(), 1U);
  EXPECT_EQ(closed[0].period, feedhub::BarPeriod::k1s);
  EXPECT_TRUE(closed[0].is_incomplete);

  ASSERT_TRUE(aggregator.OnTrade(MakeTrade(kMinute, 102, 1)));
  ASSERT_EQ(closed.size(), 3U);
  EXPECT_EQ(closed[1].period, feedhub::BarPeriod::k1s);
  EXPECT_FALSE(closed[1].is_incomplete);
  EXPECT_EQ(closed[2].period, feedhub::BarPeriod::k1m);
  EXPECT_TRUE(closed[2].is_incomplete);
}

TEST(BarAggregatorTest, RejectsInvalidTimesAndOverflowAtomically) {
  feedhub::BarAggregator aggregator{1, {feedhub::BarPeriod::k1s}};
  std::vector<feedhub::OhlcvBar> closed;
  [[maybe_unused]] const auto observer_id =
      aggregator.AddBarClosedCallback(
          [&closed](const feedhub::OhlcvBar& bar) {
            closed.push_back(bar);
          });

  ASSERT_TRUE(aggregator.OnTrade(MakeTrade(kSecond, 100, 1)));
  EXPECT_FALSE(aggregator.OnTrade(MakeTrade(0, 100, 1)));
  EXPECT_FALSE(aggregator.OnTrade(MakeTrade(2 * kSecond, 0, 1)));
  EXPECT_FALSE(aggregator.OnTrade(MakeTrade(2 * kSecond, 100, 0)));
  EXPECT_FALSE(aggregator.OnTrade(
      MakeTrade(2 * kSecond, 100, 1, 2)));
  EXPECT_FALSE(aggregator.OnTrade(
      MakeTrade(2 * kSecond, 100, 1, 1, true)));
  EXPECT_TRUE(closed.empty());

  ASSERT_TRUE(aggregator.OnTrade(MakeTrade(2 * kSecond, 101, 1)));
  ASSERT_EQ(closed.size(), 1U);
  EXPECT_EQ(closed[0].start_time_ns, kSecond);
  EXPECT_EQ(closed[0].volume, 1);
  EXPECT_EQ(closed[0].open, 100);
  EXPECT_EQ(closed[0].close, 100);
}

TEST(BarAggregatorTest, RejectsQuantityAndTurnoverOverflow) {
  constexpr trading::Qty kMaxQty =
      std::numeric_limits<trading::Qty>::max();
  constexpr trading::Price kMaxPrice =
      std::numeric_limits<trading::Price>::max();

  {
    feedhub::BarAggregator aggregator{1, {feedhub::BarPeriod::k1s}};
    ASSERT_TRUE(aggregator.OnTrade(MakeTrade(0, kMaxPrice, 1)));
    EXPECT_FALSE(aggregator.OnTrade(MakeTrade(0, kMaxPrice, 1)));
    EXPECT_FALSE(aggregator.OnTrade(MakeTrade(0, 1, kMaxQty)));
  }
  {
    feedhub::BarAggregator aggregator{1, {feedhub::BarPeriod::k1s}};
    ASSERT_TRUE(aggregator.OnTrade(MakeTrade(0, 1, kMaxQty)));
    EXPECT_FALSE(aggregator.OnTrade(MakeTrade(0, 1, 1)));
  }
}

TEST(BarAggregatorTest, RejectsInvalidConfigurationAndEmptyCallback) {
  EXPECT_THROW(
      feedhub::BarAggregator(
          1, std::span<const feedhub::BarPeriod>{}),
      std::invalid_argument);
  EXPECT_THROW(
      feedhub::BarAggregator(
          1, {feedhub::BarPeriod::k1s, feedhub::BarPeriod::k1s}),
      std::invalid_argument);
  EXPECT_THROW(
      feedhub::BarAggregator(
          1, {static_cast<feedhub::BarPeriod>(99)}),
      std::invalid_argument);

  feedhub::BarAggregator aggregator{1, {feedhub::BarPeriod::k1s}};
  EXPECT_EQ(aggregator.symbol_id(), 1U);
  EXPECT_FALSE(feedhub::OhlcvBar{}.Vwap().has_value());
  EXPECT_THROW(
      static_cast<void>(aggregator.AddBarClosedCallback({})),
      std::invalid_argument);
}

TEST(BarAggregatorTest, MergesRecoveredAndBufferedTrades) {
  feedhub::BarAggregator aggregator{1, {feedhub::BarPeriod::k1s}};
  std::vector<feedhub::OhlcvBar> closed;
  [[maybe_unused]] const auto observer_id =
      aggregator.AddBarClosedCallback(
          [&closed](const feedhub::OhlcvBar& bar) {
            closed.push_back(bar);
          });

  ASSERT_TRUE(aggregator.OnTrade(MakeTrade(0, 100, 1)));
  aggregator.BeginTradeRecovery();
  EXPECT_TRUE(aggregator.is_recovering());
  ASSERT_TRUE(aggregator.OnTrade(MakeTrade(2 * kSecond, 103, 2)));
  EXPECT_EQ(aggregator.pending_trade_count(), 1U);
  EXPECT_TRUE(closed.empty());

  const std::array recovered{
      MakeTrade(kSecond / 2, 101, 3),
  };
  ASSERT_TRUE(aggregator.CompleteTradeRecovery(recovered));
  EXPECT_FALSE(aggregator.is_recovering());
  EXPECT_EQ(aggregator.pending_trade_count(), 0U);
  ASSERT_EQ(closed.size(), 1U);
  EXPECT_FALSE(closed[0].is_incomplete);
  EXPECT_EQ(closed[0].open, 100);
  EXPECT_EQ(closed[0].high, 101);
  EXPECT_EQ(closed[0].low, 100);
  EXPECT_EQ(closed[0].close, 101);
  EXPECT_EQ(closed[0].volume, 4);

  ASSERT_TRUE(aggregator.OnTrade(MakeTrade(3 * kSecond, 104, 1)));
  ASSERT_EQ(closed.size(), 2U);
  EXPECT_EQ(closed[1].start_time_ns, 2 * kSecond);
  EXPECT_EQ(closed[1].open, 103);
  EXPECT_EQ(closed[1].close, 103);
}

TEST(BarAggregatorTest, FailedRecoveryKeepsBufferedTradesAndDirtyBars) {
  feedhub::BarAggregator aggregator{1, {feedhub::BarPeriod::k1s}};
  std::vector<feedhub::OhlcvBar> closed;
  [[maybe_unused]] const auto observer_id =
      aggregator.AddBarClosedCallback(
          [&closed](const feedhub::OhlcvBar& bar) {
            closed.push_back(bar);
          });

  ASSERT_TRUE(aggregator.OnTrade(MakeTrade(kSecond, 100, 1)));
  aggregator.BeginTradeRecovery();
  ASSERT_TRUE(aggregator.OnTrade(MakeTrade(3 * kSecond, 102, 1)));
  const std::array invalid_recovered{
      MakeTrade(kSecond / 2, 101, 1),
  };
  EXPECT_FALSE(aggregator.CompleteTradeRecovery(invalid_recovered));
  EXPECT_TRUE(aggregator.is_recovering());
  EXPECT_EQ(aggregator.pending_trade_count(), 1U);
  EXPECT_TRUE(closed.empty());
  EXPECT_TRUE(closed.empty());

  ASSERT_TRUE(aggregator.CompleteTradeRecovery({}));
  ASSERT_EQ(closed.size(), 1U);
  EXPECT_FALSE(closed[0].is_incomplete);
}

TEST(BarAggregatorTest, CallbackCanReplaceObserverDuringDelivery) {
  feedhub::BarAggregator aggregator{1, {feedhub::BarPeriod::k1s}};
  std::vector<std::uint64_t> original_bars;
  std::vector<std::uint64_t> replacement_bars;
  feedhub::BarObserverId original_id = 0;
  original_id = aggregator.AddBarClosedCallback(
      [&](const feedhub::OhlcvBar& bar) {
        original_bars.push_back(bar.start_time_ns);
        ASSERT_TRUE(aggregator.RemoveBarClosedCallback(original_id));
        [[maybe_unused]] const auto replacement_id =
            aggregator.AddBarClosedCallback(
                [&replacement_bars](const feedhub::OhlcvBar& next) {
                  replacement_bars.push_back(next.start_time_ns);
                });
      });

  ASSERT_TRUE(aggregator.OnTrade(MakeTrade(0, 100, 1)));
  ASSERT_TRUE(aggregator.OnTrade(MakeTrade(kSecond, 101, 1)));
  ASSERT_TRUE(aggregator.OnTrade(MakeTrade(2 * kSecond, 102, 1)));

  EXPECT_EQ(original_bars,
            (std::vector<std::uint64_t>{0}));
  EXPECT_EQ(replacement_bars,
            (std::vector<std::uint64_t>{kSecond}));
}

TEST(BarAggregatorTest, ObserverChangesDoNotBlockTradeUpdates) {
  constexpr std::size_t kTradeCount = 20'000;
  feedhub::BarAggregator aggregator{1, {feedhub::BarPeriod::k1s}};
  std::atomic<bool> done{false};
  std::atomic<std::size_t> removed{0};
  std::jthread observer_thread([&] {
    while (!done.load(std::memory_order_acquire)) {
      const auto observer_id = aggregator.AddBarClosedCallback(
          [](const feedhub::OhlcvBar&) {});
      if (aggregator.RemoveBarClosedCallback(observer_id)) {
        removed.fetch_add(1, std::memory_order_relaxed);
      }
    }
  });

  for (std::size_t index = 0; index < kTradeCount; ++index) {
    ASSERT_TRUE(aggregator.OnTrade(
        MakeTrade(index * kSecond, 100, 1)));
  }
  done.store(true, std::memory_order_release);
  observer_thread.join();
  EXPECT_GT(removed.load(std::memory_order_relaxed), 0U);
}

}  // namespace
