#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <utility>

#include "bar_matcher.h"
#include "l2_queue_matcher.h"
#include "trading_common/fixed_point.h"

namespace {

using backtest::BarEvent;
using backtest::BarMatchFill;
using backtest::BarMatcher;
using backtest::BarMatcherConfig;
using backtest::BarMatcherOrder;
using backtest::BookLevel;
using backtest::BookSnapshotEvent;
using backtest::L2Fill;
using backtest::L2QueueConfig;
using backtest::L2QueueMatcher;
using backtest::PriceLimitBounds;
using backtest::RestingL2Order;
using backtest::TradeTickEvent;
using trading::OrderId;
using trading::OrderType;
using trading::Price;
using trading::Qty;
using trading::Side;
using trading::SymbolId;
using trading::ToFixedPrice;

Price Px(double yuan) { return ToFixedPrice(yuan); }

BarEvent MakeBar(SymbolId symbol, std::uint64_t ts_ns, Price open,
                 Price high, Price low, Price close, Qty volume,
                 Price limit_up = 0, Price limit_down = 0) {
  BarEvent bar;
  bar.symbol = symbol;
  bar.ts_ns = ts_ns;
  bar.open = open;
  bar.high = high;
  bar.low = low;
  bar.close = close;
  bar.volume = volume;
  bar.limit_up = limit_up;
  bar.limit_down = limit_down;
  return bar;
}

BarMatcherOrder MakeBarOrder(SymbolId symbol, Side side, OrderType type,
                             Price limit_price, Qty leaves_qty,
                             std::uint64_t submit_ts_ns = 1'000,
                             std::uint64_t arrival_ts_ns = 0,
                             OrderId id = 1) {
  BarMatcherOrder order;
  order.client_order_id = id;
  order.symbol = symbol;
  order.side = side;
  order.order_type = type;
  order.limit_price = limit_price;
  order.leaves_qty = leaves_qty;
  order.submit_ts_ns = submit_ts_ns;
  order.arrival_ts_ns = arrival_ts_ns;
  return order;
}

BookSnapshotEvent MakeBook(
    SymbolId symbol, std::uint64_t ts_ns,
    std::initializer_list<std::pair<Price, Qty>> bids,
    std::initializer_list<std::pair<Price, Qty>> asks) {
  BookSnapshotEvent book;
  book.symbol = symbol;
  book.ts_ns = ts_ns;
  std::size_t i = 0;
  for (const auto& [price, qty] : bids) {
    if (i >= backtest::kMaxBookDepth) {
      break;
    }
    book.bids[i++] = BookLevel{price, qty};
  }
  book.bid_count = static_cast<std::uint8_t>(i);
  i = 0;
  for (const auto& [price, qty] : asks) {
    if (i >= backtest::kMaxBookDepth) {
      break;
    }
    book.asks[i++] = BookLevel{price, qty};
  }
  book.ask_count = static_cast<std::uint8_t>(i);
  return book;
}

TradeTickEvent MakeTrade(SymbolId symbol, std::uint64_t ts_ns, Price price,
                         Qty qty) {
  TradeTickEvent trade;
  trade.symbol = symbol;
  trade.ts_ns = ts_ns;
  trade.price = price;
  trade.qty = qty;
  return trade;
}

// ------------------------------ BarMatcher ---------------------------------

TEST(BarMatcherTest, ComputeBarVolumeCapClampsAndFloors) {
  EXPECT_EQ(BarMatcher::ComputeBarVolumeCap(1000, 0.10), 100);
  EXPECT_EQ(BarMatcher::ComputeBarVolumeCap(1000, 0.333), 333);
  EXPECT_EQ(BarMatcher::ComputeBarVolumeCap(1000, 1.0), 1000);
  EXPECT_EQ(BarMatcher::ComputeBarVolumeCap(1000, 1.5), 1000);
  EXPECT_EQ(BarMatcher::ComputeBarVolumeCap(1000, 0.0), 0);
  EXPECT_EQ(BarMatcher::ComputeBarVolumeCap(1000, -0.5), 0);
  EXPECT_EQ(BarMatcher::ComputeBarVolumeCap(0, 0.10), 0);
  EXPECT_EQ(BarMatcher::ComputeBarVolumeCap(1000,
                                            std::numeric_limits<double>::quiet_NaN()),
            0);
}

TEST(BarMatcherTest, StrictTimestampGreaterThanSubmit) {
  const BarMatcher matcher;
  const BarEvent bar = MakeBar(1, 1'000, Px(10.0), Px(10.1), Px(9.9),
                               Px(10.0), 10'000);
  // Same timestamp as submit must NOT match.
  BarMatcherOrder order =
      MakeBarOrder(1, Side::kBuy, OrderType::kLimit, Px(10.0), 100, 1'000, 0);
  EXPECT_FALSE(matcher.Match(order, bar).has_value());

  // Strictly later bar matches.
  const BarEvent next_bar = MakeBar(1, 1'001, Px(10.0), Px(10.1), Px(9.9),
                                    Px(10.0), 10'000);
  const auto fill = matcher.Match(order, next_bar);
  ASSERT_TRUE(fill.has_value());
  EXPECT_EQ(fill->fill_price, Px(10.0));
  EXPECT_EQ(fill->fill_qty, 100);

  // Bar earlier than arrival does not match.
  order.arrival_ts_ns = 2'000;
  EXPECT_FALSE(matcher.Match(order, next_bar).has_value());
  const BarEvent arrival_bar = MakeBar(1, 2'000, Px(10.0), Px(10.1),
                                       Px(9.9), Px(10.0), 10'000);
  EXPECT_TRUE(matcher.Match(order, arrival_bar).has_value());
}

TEST(BarMatcherTest, BuyOpenImprovementAndLimitFallback) {
  const BarMatcher matcher;
  const BarMatcherOrder order =
      MakeBarOrder(1, Side::kBuy, OrderType::kLimit, Px(10.0), 100);

  // open <= limit: improve to open.
  {
    const BarEvent bar = MakeBar(1, 2'000, Px(9.8), Px(10.2), Px(9.5),
                                 Px(10.0), 10'000);
    const auto fill = matcher.Match(order, bar);
    ASSERT_TRUE(fill.has_value());
    EXPECT_EQ(fill->fill_price, Px(9.8));
    EXPECT_EQ(fill->fill_qty, 100);
  }
  // open > limit >= low: fill at limit.
  {
    const BarEvent bar = MakeBar(1, 2'000, Px(10.5), Px(10.6), Px(9.9),
                                 Px(10.2), 10'000);
    const auto fill = matcher.Match(order, bar);
    ASSERT_TRUE(fill.has_value());
    EXPECT_EQ(fill->fill_price, Px(10.0));
    EXPECT_EQ(fill->fill_qty, 100);
  }
  // low > limit: no fill.
  {
    const BarEvent bar = MakeBar(1, 2'000, Px(10.5), Px(10.6), Px(10.1),
                                 Px(10.2), 10'000);
    EXPECT_FALSE(matcher.Match(order, bar).has_value());
  }
}

TEST(BarMatcherTest, SellOpenImprovementAndLimitFallback) {
  const BarMatcher matcher;
  const BarMatcherOrder order =
      MakeBarOrder(1, Side::kSell, OrderType::kLimit, Px(10.0), 100);

  // open >= limit: improve to open.
  {
    const BarEvent bar = MakeBar(1, 2'000, Px(10.2), Px(10.5), Px(10.0),
                                 Px(10.1), 10'000);
    const auto fill = matcher.Match(order, bar);
    ASSERT_TRUE(fill.has_value());
    EXPECT_EQ(fill->fill_price, Px(10.2));
    EXPECT_EQ(fill->fill_qty, 100);
  }
  // open < limit <= high: fill at limit.
  {
    const BarEvent bar = MakeBar(1, 2'000, Px(9.8), Px(10.3), Px(9.7),
                                 Px(10.0), 10'000);
    const auto fill = matcher.Match(order, bar);
    ASSERT_TRUE(fill.has_value());
    EXPECT_EQ(fill->fill_price, Px(10.0));
    EXPECT_EQ(fill->fill_qty, 100);
  }
  // high < limit: no fill.
  {
    const BarEvent bar = MakeBar(1, 2'000, Px(9.5), Px(9.9), Px(9.4),
                                 Px(9.6), 10'000);
    EXPECT_FALSE(matcher.Match(order, bar).has_value());
  }
}

TEST(BarMatcherTest, VolumeParticipationCapAndSharedRemaining) {
  const BarMatcher matcher;
  const BarEvent bar = MakeBar(1, 2'000, Px(10.0), Px(10.1), Px(9.9),
                               Px(10.0), 1000);
  // cap = floor(1000 * 0.10) = 100.
  const BarMatcherOrder big =
      MakeBarOrder(1, Side::kBuy, OrderType::kLimit, Px(10.0), 150);
  const auto fill = matcher.Match(big, bar);
  ASSERT_TRUE(fill.has_value());
  EXPECT_EQ(fill->fill_qty, 100);
  EXPECT_EQ(fill->fill_price, Px(10.0));

  // Shared remaining cap decrements across two orders.
  Qty remaining = 100;
  const BarMatcherOrder first =
      MakeBarOrder(1, Side::kBuy, OrderType::kLimit, Px(10.0), 80, 1'000, 0,
                   2);
  const auto fill1 = matcher.Match(first, bar, &remaining);
  ASSERT_TRUE(fill1.has_value());
  EXPECT_EQ(fill1->fill_qty, 80);
  EXPECT_EQ(remaining, 20);

  const BarMatcherOrder second =
      MakeBarOrder(1, Side::kBuy, OrderType::kLimit, Px(10.0), 80, 1'000, 0,
                   3);
  const auto fill2 = matcher.Match(second, bar, &remaining);
  ASSERT_TRUE(fill2.has_value());
  EXPECT_EQ(fill2->fill_qty, 20);
  EXPECT_EQ(remaining, 0);

  const BarMatcherOrder third =
      MakeBarOrder(1, Side::kBuy, OrderType::kLimit, Px(10.0), 80, 1'000, 0,
                   4);
  EXPECT_FALSE(matcher.Match(third, bar, &remaining).has_value());
}

TEST(BarMatcherTest, LimitUpSealedBlocksBuyButUnsealedAllows) {
  const BarMatcher matcher;
  const BarMatcherOrder buy =
      MakeBarOrder(1, Side::kBuy, OrderType::kLimit, Px(11.0), 100);
  // Sealed limit-up: open == high == low == close == limit_up.
  const BarEvent sealed = MakeBar(1, 2'000, Px(11.0), Px(11.0), Px(11.0),
                                  Px(11.0), 10'000, Px(11.0), Px(9.0));
  EXPECT_FALSE(matcher.Match(buy, sealed).has_value());

  // Unsealed (low < limit_up): queued buy can fill.
  const BarEvent opened = MakeBar(1, 2'000, Px(10.8), Px(11.0), Px(10.5),
                                  Px(10.9), 10'000, Px(11.0), Px(9.0));
  const auto fill = matcher.Match(buy, opened);
  ASSERT_TRUE(fill.has_value());
  EXPECT_EQ(fill->fill_price, Px(10.8));
  EXPECT_EQ(fill->fill_qty, 100);
}

TEST(BarMatcherTest, LimitDownSealedBlocksSellButUnsealedAllows) {
  const BarMatcher matcher;
  const BarMatcherOrder sell =
      MakeBarOrder(1, Side::kSell, OrderType::kLimit, Px(9.0), 100);
  const BarEvent sealed = MakeBar(1, 2'000, Px(9.0), Px(9.0), Px(9.0),
                                  Px(9.0), 10'000, Px(11.0), Px(9.0));
  EXPECT_FALSE(matcher.Match(sell, sealed).has_value());

  const BarEvent opened = MakeBar(1, 2'000, Px(9.2), Px(9.3), Px(9.0),
                                  Px(9.1), 10'000, Px(11.0), Px(9.0));
  const auto fill = matcher.Match(sell, opened);
  ASSERT_TRUE(fill.has_value());
  EXPECT_EQ(fill->fill_price, Px(9.2));
  EXPECT_EQ(fill->fill_qty, 100);
}

TEST(BarMatcherTest, MarketOrderFillsAtOpenCappedByParticipation) {
  const BarMatcher matcher;
  const BarEvent bar = MakeBar(1, 2'000, Px(10.0), Px(10.4), Px(9.8),
                               Px(10.2), 1000);
  const BarMatcherOrder market =
      MakeBarOrder(1, Side::kBuy, OrderType::kMarket, 0, 250);
  const auto fill = matcher.Match(market, bar);
  ASSERT_TRUE(fill.has_value());
  EXPECT_EQ(fill->fill_price, Px(10.0));
  EXPECT_EQ(fill->fill_qty, 100);

  const BarMatcherOrder ioc =
      MakeBarOrder(1, Side::kBuy, OrderType::kIOC, Px(10.0), 100);
  const BarMatcherOrder fok =
      MakeBarOrder(1, Side::kBuy, OrderType::kFOK, Px(10.0), 100);
  EXPECT_FALSE(matcher.Match(ioc, bar).has_value());
  EXPECT_FALSE(matcher.Match(fok, bar).has_value());
}

TEST(BarMatcherTest, RejectsInvalidBarAndSymbolMismatch) {
  const BarMatcher matcher;
  const BarMatcherOrder order =
      MakeBarOrder(1, Side::kBuy, OrderType::kLimit, Px(10.0), 100);
  // high < max(open, close)
  const BarEvent bad_high = MakeBar(1, 2'000, Px(10.0), Px(9.9), Px(9.5),
                                    Px(10.1), 10'000);
  EXPECT_FALSE(matcher.Match(order, bad_high).has_value());
  // low > min(open, close)
  const BarEvent bad_low = MakeBar(1, 2'000, Px(10.0), Px(10.5), Px(10.05),
                                   Px(10.2), 10'000);
  EXPECT_FALSE(matcher.Match(order, bad_low).has_value());
  // Symbol mismatch
  const BarEvent other_symbol = MakeBar(2, 2'000, Px(10.0), Px(10.5),
                                        Px(9.5), Px(10.2), 10'000);
  EXPECT_FALSE(matcher.Match(order, other_symbol).has_value());
  // Zero volume
  const BarEvent zero_vol = MakeBar(1, 2'000, Px(10.0), Px(10.5), Px(9.5),
                                    Px(10.2), 0);
  EXPECT_FALSE(matcher.Match(order, zero_vol).has_value());
  // Non-positive low
  const BarEvent zero_low = MakeBar(1, 2'000, Px(10.0), Px(10.5), 0,
                                    Px(10.2), 10'000);
  EXPECT_FALSE(matcher.Match(order, zero_low).has_value());
  // Non-positive close
  const BarEvent zero_close = MakeBar(1, 2'000, Px(10.0), Px(10.5), 0, 0,
                                      10'000);
  EXPECT_FALSE(matcher.Match(order, zero_close).has_value());
}

// ---------------------------- L2QueueMatcher --------------------------------

TEST(L2QueueMatcherTest, TakerSweepMultipleLevelsAndRemainderRests) {
  L2QueueMatcher matcher;
  const BookSnapshotEvent book = MakeBook(
      1, 1'000, {{Px(10.05), 400}, {Px(10.00), 500}},
      {{Px(10.00), 100}, {Px(10.02), 100}, {Px(10.10), 500}});

  const std::vector<L2Fill> fills = matcher.ProcessNewOrder(
      42, 1, Side::kBuy, OrderType::kLimit, Px(10.05), 300, book);
  ASSERT_EQ(fills.size(), 2U);
  EXPECT_EQ(fills[0].client_order_id, 42U);
  EXPECT_EQ(fills[0].fill_price, Px(10.00));
  EXPECT_EQ(fills[0].fill_qty, 100);
  EXPECT_EQ(fills[1].fill_price, Px(10.02));
  EXPECT_EQ(fills[1].fill_qty, 100);

  const RestingL2Order* resting = matcher.FindOrder(42);
  ASSERT_NE(resting, nullptr);
  EXPECT_EQ(resting->limit_price, Px(10.05));
  EXPECT_EQ(resting->leaves_qty, 100);
  EXPECT_EQ(resting->queue_ahead, 400);

  // IOC drops the remainder instead of resting.
  L2QueueMatcher ioc_matcher;
  const std::vector<L2Fill> ioc_fills = ioc_matcher.ProcessNewOrder(
      43, 1, Side::kBuy, OrderType::kIOC, Px(10.05), 300, book);
  ASSERT_EQ(ioc_fills.size(), 2U);
  EXPECT_EQ(ioc_fills[0].fill_qty, 100);
  EXPECT_EQ(ioc_fills[1].fill_qty, 100);
  EXPECT_EQ(ioc_matcher.FindOrder(43), nullptr);
}

TEST(L2QueueMatcherTest, MarketOrderSweepsAndDropsRemainder) {
  L2QueueMatcher matcher;
  const BookSnapshotEvent book = MakeBook(
      1, 1'000, {{Px(10.00), 500}},
      {{Px(10.00), 100}, {Px(10.02), 100}, {Px(10.10), 500}});
  const std::vector<L2Fill> fills = matcher.ProcessNewOrder(
      7, 1, Side::kBuy, OrderType::kMarket, 0, 250, book);
  ASSERT_EQ(fills.size(), 3U);
  EXPECT_EQ(fills[0].fill_price, Px(10.00));
  EXPECT_EQ(fills[0].fill_qty, 100);
  EXPECT_EQ(fills[1].fill_price, Px(10.02));
  EXPECT_EQ(fills[1].fill_qty, 100);
  EXPECT_EQ(fills[2].fill_price, Px(10.10));
  EXPECT_EQ(fills[2].fill_qty, 50);
  EXPECT_EQ(matcher.FindOrder(7), nullptr);

  // Sell market order sweeps bids.
  BookSnapshotEvent book2 = MakeBook(
      1, 1'000, {{Px(10.05), 100}, {Px(10.00), 200}}, {});
  const std::vector<L2Fill> sell_fills = matcher.ProcessNewOrder(
      8, 1, Side::kSell, OrderType::kMarket, 0, 180, book2);
  ASSERT_EQ(sell_fills.size(), 2U);
  EXPECT_EQ(sell_fills[0].fill_price, Px(10.05));
  EXPECT_EQ(sell_fills[0].fill_qty, 100);
  EXPECT_EQ(sell_fills[1].fill_price, Px(10.00));
  EXPECT_EQ(sell_fills[1].fill_qty, 80);
  EXPECT_EQ(matcher.FindOrder(8), nullptr);
}

TEST(L2QueueMatcherTest, SellLimitTakerSweepAndRest) {
  L2QueueMatcher matcher;
  const BookSnapshotEvent book = MakeBook(
      1, 1'000, {{Px(10.05), 100}, {Px(10.00), 200}},
      {{Px(10.00), 300}});
  const std::vector<L2Fill> fills = matcher.ProcessNewOrder(
      11, 1, Side::kSell, OrderType::kLimit, Px(10.00), 400, book);
  ASSERT_EQ(fills.size(), 2U);
  EXPECT_EQ(fills[0].fill_price, Px(10.05));
  EXPECT_EQ(fills[0].fill_qty, 100);
  EXPECT_EQ(fills[1].fill_price, Px(10.00));
  EXPECT_EQ(fills[1].fill_qty, 200);
  const RestingL2Order* resting = matcher.FindOrder(11);
  ASSERT_NE(resting, nullptr);
  EXPECT_EQ(resting->leaves_qty, 100);
  EXPECT_EQ(resting->queue_ahead, 300);
}

TEST(L2QueueMatcherTest, FokAllOrNothing) {
  L2QueueMatcher matcher;
  const BookSnapshotEvent book = MakeBook(
      1, 1'000, {}, {{Px(10.00), 100}, {Px(10.02), 100}});

  // Crossing depth 200 < 250: fail cleanly, no partial fill, no resting.
  const std::vector<L2Fill> failed = matcher.ProcessNewOrder(
      20, 1, Side::kBuy, OrderType::kFOK, Px(10.02), 250, book);
  EXPECT_TRUE(failed.empty());
  EXPECT_EQ(matcher.FindOrder(20), nullptr);

  // Exact crossing depth: fills across two levels, no resting.
  const std::vector<L2Fill> filled = matcher.ProcessNewOrder(
      21, 1, Side::kBuy, OrderType::kFOK, Px(10.02), 200, book);
  ASSERT_EQ(filled.size(), 2U);
  EXPECT_EQ(filled[0].fill_price, Px(10.00));
  EXPECT_EQ(filled[0].fill_qty, 100);
  EXPECT_EQ(filled[1].fill_price, Px(10.02));
  EXPECT_EQ(filled[1].fill_qty, 100);
  EXPECT_EQ(matcher.FindOrder(21), nullptr);

  // Partial level consumption without resting.
  const std::vector<L2Fill> partial = matcher.ProcessNewOrder(
      22, 1, Side::kBuy, OrderType::kFOK, Px(10.02), 150, book);
  ASSERT_EQ(partial.size(), 2U);
  EXPECT_EQ(partial[0].fill_qty, 100);
  EXPECT_EQ(partial[1].fill_qty, 50);
}

TEST(L2QueueMatcherTest, MakerQueueAheadIncludesBookAndOwnOrders) {
  L2QueueMatcher matcher;
  const BookSnapshotEvent book = MakeBook(1, 1'000, {{Px(10.00), 500}}, {});
  EXPECT_TRUE(matcher
                  .ProcessNewOrder(1, 1, Side::kBuy, OrderType::kLimit,
                                   Px(10.00), 100, book)
                  .empty());
  const RestingL2Order* first = matcher.FindOrder(1);
  ASSERT_NE(first, nullptr);
  EXPECT_EQ(first->queue_ahead, 500);
  EXPECT_EQ(first->leaves_qty, 100);

  // Second own order at the same price queues behind the first own order.
  EXPECT_TRUE(matcher
                  .ProcessNewOrder(2, 1, Side::kBuy, OrderType::kLimit,
                                   Px(10.00), 200, book)
                  .empty());
  const RestingL2Order* second = matcher.FindOrder(2);
  ASSERT_NE(second, nullptr);
  EXPECT_EQ(second->queue_ahead, 500 + 100);
  EXPECT_EQ(second->leaves_qty, 200);
  EXPECT_LT(first->arrival_seq, second->arrival_seq);

  // Different price does not include own orders at 10.00.
  EXPECT_TRUE(matcher
                  .ProcessNewOrder(3, 1, Side::kBuy, OrderType::kLimit,
                                   Px(9.80), 50, book)
                  .empty());
  const RestingL2Order* other = matcher.FindOrder(3);
  ASSERT_NE(other, nullptr);
  EXPECT_EQ(other->queue_ahead, 0);
}

TEST(L2QueueMatcherTest, PriceThroughFillsFullLeavesImmediately) {
  {
    L2QueueMatcher matcher;
    const BookSnapshotEvent book =
        MakeBook(1, 1'000, {{Px(10.00), 1000}}, {});
    ASSERT_TRUE(matcher
                    .ProcessNewOrder(1, 1, Side::kBuy, OrderType::kLimit,
                                     Px(10.00), 300, book)
                    .empty());
    ASSERT_EQ(matcher.FindOrder(1)->queue_ahead, 1000);

    // Trade penetrates below the buy limit: full fill even with queue ahead.
    const std::vector<L2Fill> fills =
        matcher.OnTrade(MakeTrade(1, 2'000, Px(9.98), 10));
    ASSERT_EQ(fills.size(), 1U);
    EXPECT_EQ(fills[0].client_order_id, 1U);
    EXPECT_EQ(fills[0].fill_price, Px(10.00));
    EXPECT_EQ(fills[0].fill_qty, 300);
    EXPECT_EQ(matcher.FindOrder(1), nullptr);
  }
  {
    L2QueueMatcher matcher;
    const BookSnapshotEvent book =
        MakeBook(1, 1'000, {}, {{Px(10.00), 1000}});
    ASSERT_TRUE(matcher
                    .ProcessNewOrder(1, 1, Side::kSell, OrderType::kLimit,
                                     Px(10.00), 200, book)
                    .empty());
    ASSERT_EQ(matcher.FindOrder(1)->queue_ahead, 1000);

    // Trade penetrates above the sell limit: full fill even with queue ahead.
    const std::vector<L2Fill> fills =
        matcher.OnTrade(MakeTrade(1, 2'000, Px(10.02), 10));
    ASSERT_EQ(fills.size(), 1U);
    EXPECT_EQ(fills[0].fill_price, Px(10.00));
    EXPECT_EQ(fills[0].fill_qty, 200);
    EXPECT_EQ(matcher.FindOrder(1), nullptr);
  }
}

TEST(L2QueueMatcherTest, SamePriceTradeDepletesQueueThenFills) {
  L2QueueMatcher matcher;
  const BookSnapshotEvent book = MakeBook(1, 1'000, {{Px(10.00), 300}}, {});
  ASSERT_TRUE(matcher
                  .ProcessNewOrder(1, 1, Side::kBuy, OrderType::kLimit,
                                   Px(10.00), 100, book)
                  .empty());
  ASSERT_EQ(matcher.FindOrder(1)->queue_ahead, 300);

  // 250 shares consume queue only (300 -> 50), no fill.
  EXPECT_TRUE(matcher.OnTrade(MakeTrade(1, 2'000, Px(10.00), 250)).empty());
  ASSERT_NE(matcher.FindOrder(1), nullptr);
  EXPECT_EQ(matcher.FindOrder(1)->queue_ahead, 50);
  EXPECT_EQ(matcher.FindOrder(1)->leaves_qty, 100);

  // 70 shares consume remaining queue (50) then fill 20.
  const std::vector<L2Fill> fills =
      matcher.OnTrade(MakeTrade(1, 3'000, Px(10.00), 70));
  ASSERT_EQ(fills.size(), 1U);
  EXPECT_EQ(fills[0].fill_price, Px(10.00));
  EXPECT_EQ(fills[0].fill_qty, 20);
  ASSERT_NE(matcher.FindOrder(1), nullptr);
  EXPECT_EQ(matcher.FindOrder(1)->queue_ahead, 0);
  EXPECT_EQ(matcher.FindOrder(1)->leaves_qty, 80);

  // Large trade fills remaining leaves and removes the order.
  const std::vector<L2Fill> rest =
      matcher.OnTrade(MakeTrade(1, 4'000, Px(10.00), 1000));
  ASSERT_EQ(rest.size(), 1U);
  EXPECT_EQ(rest[0].fill_qty, 80);
  EXPECT_EQ(matcher.FindOrder(1), nullptr);
}

TEST(L2QueueMatcherTest, MultipleOwnOrdersFillStrictlyInFifoOrder) {
  L2QueueMatcher matcher;
  const BookSnapshotEvent book = MakeBook(1, 1'000, {{Px(10.00), 100}}, {});
  ASSERT_TRUE(matcher
                  .ProcessNewOrder(1, 1, Side::kBuy, OrderType::kLimit,
                                   Px(10.00), 100, book)
                  .empty());
  ASSERT_TRUE(matcher
                  .ProcessNewOrder(2, 1, Side::kBuy, OrderType::kLimit,
                                   Px(10.00), 100, book)
                  .empty());
  ASSERT_EQ(matcher.FindOrder(1)->queue_ahead, 100);
  ASSERT_EQ(matcher.FindOrder(2)->queue_ahead, 200);

  // Exactly clears order 1's queue: no fills at all.
  EXPECT_TRUE(matcher.OnTrade(MakeTrade(1, 2'000, Px(10.00), 100)).empty());
  EXPECT_EQ(matcher.FindOrder(1)->queue_ahead, 0);
  EXPECT_EQ(matcher.FindOrder(2)->queue_ahead, 100);
  EXPECT_EQ(matcher.FindOrder(1)->leaves_qty, 100);
  EXPECT_EQ(matcher.FindOrder(2)->leaves_qty, 100);

  // 150 shares: order 1 fills 100, order 2 clears its 100 queue and fills 50.
  const std::vector<L2Fill> fills =
      matcher.OnTrade(MakeTrade(1, 3'000, Px(10.00), 150));
  ASSERT_EQ(fills.size(), 2U);
  EXPECT_EQ(fills[0].client_order_id, 1U);
  EXPECT_EQ(fills[0].fill_qty, 100);
  EXPECT_EQ(fills[1].client_order_id, 2U);
  EXPECT_EQ(fills[1].fill_qty, 50);
  EXPECT_EQ(matcher.FindOrder(1), nullptr);
  ASSERT_NE(matcher.FindOrder(2), nullptr);
  EXPECT_EQ(matcher.FindOrder(2)->queue_ahead, 0);
  EXPECT_EQ(matcher.FindOrder(2)->leaves_qty, 50);

  // 200 shares: order 2 has no queue ahead and fills its remaining 50.
  const std::vector<L2Fill> fills2 =
      matcher.OnTrade(MakeTrade(1, 4'000, Px(10.00), 200));
  ASSERT_EQ(fills2.size(), 1U);
  EXPECT_EQ(fills2[0].client_order_id, 2U);
  EXPECT_EQ(fills2[0].fill_qty, 50);
  EXPECT_EQ(matcher.FindOrder(2), nullptr);
}

TEST(L2QueueMatcherTest, ApplyCancelReductionExactFormula) {
  // Conservative ratio 0.0: cancels never reduce queue_ahead.
  EXPECT_EQ(L2QueueMatcher::ApplyCancelReduction(1000, 100, 0, 200, 0.0),
            200);
  // delta_cancel = 1000 - 500 - 100 = 400; denom = max(1000, 200) = 1000;
  // delta_ahead = floor(0.5 * 400 * 200 / 1000) = 40 -> 160.
  EXPECT_EQ(L2QueueMatcher::ApplyCancelReduction(1000, 500, 100, 200, 0.5),
            160);
  // denom uses max(old_qty, queue_ahead).
  // delta = 100; denom = max(100, 1000) = 1000;
  // delta_ahead = floor(0.5 * 100 * 1000 / 1000) = 50 -> 950.
  EXPECT_EQ(L2QueueMatcher::ApplyCancelReduction(100, 0, 0, 1000, 0.5),
            950);
  // Trade volume is subtracted from delta_cancel: 1000-800-200 = 0 -> no cut.
  EXPECT_EQ(L2QueueMatcher::ApplyCancelReduction(1000, 800, 200, 500, 0.5),
            500);
  // Floor rounding: 0.5 * 10 * 100 / 1000 = 0.5 -> 0.
  EXPECT_EQ(L2QueueMatcher::ApplyCancelReduction(1000, 990, 0, 100, 0.5),
            100);
  // Full depletion clamped at zero.
  EXPECT_EQ(L2QueueMatcher::ApplyCancelReduction(1000, 0, 0, 1000, 1.0),
            0);
  // Ratio > 1.0 clamped to 1.0.
  EXPECT_EQ(L2QueueMatcher::ApplyCancelReduction(1000, 0, 0, 1000, 5.0),
            0);
  // Zero denom / zero queue safety.
  EXPECT_EQ(L2QueueMatcher::ApplyCancelReduction(0, 0, 0, 0, 0.5), 0);
  EXPECT_EQ(L2QueueMatcher::ApplyCancelReduction(0, 0, 0, 100, 0.5), 100);
  // Free wrapper forwards to the same formula.
  EXPECT_EQ(backtest::ApplyCancelReduction(1000, 500, 100, 200, 0.5), 160);
}

TEST(L2QueueMatcherTest, SmallLeavesNotUsedAsDenominator) {
  L2QueueMatcher matcher;
  const BookSnapshotEvent prev =
      MakeBook(1, 1'000, {{Px(10.00), 10'000}}, {});
  ASSERT_TRUE(matcher
                  .ProcessNewOrder(1, 1, Side::kBuy, OrderType::kLimit,
                                   Px(10.00), 1, prev)
                  .empty());
  ASSERT_EQ(matcher.FindOrder(1)->queue_ahead, 10'000);

  // delta_cancel = 1000, denom = max(10000, 10000) = 10000,
  // delta_ahead = floor(0.5 * 1000 * 10000 / 10000) = 500 -> 9500.
  const BookSnapshotEvent next =
      MakeBook(1, 2'000, {{Px(10.00), 9'000}}, {});
  matcher.OnBookSnapshot(prev, next);
  ASSERT_NE(matcher.FindOrder(1), nullptr);
  EXPECT_EQ(matcher.FindOrder(1)->queue_ahead, 9'500);
}

TEST(L2QueueMatcherTest, OnBookSnapshotAccountsForTradesSincePrevious) {
  const BookSnapshotEvent prev =
      MakeBook(1, 1'000, {{Px(10.00), 1000}}, {});
  {
    L2QueueMatcher matcher;
    ASSERT_TRUE(matcher
                    .ProcessNewOrder(1, 1, Side::kBuy, OrderType::kLimit,
                                     Px(10.00), 1, prev)
                    .empty());
    ASSERT_EQ(matcher.FindOrder(1)->queue_ahead, 1000);

    // Trade at same price: consumes 100 from queue (1000 -> 900) and is
    // recorded as trade volume at (1, 10.00).
    ASSERT_TRUE(matcher.OnTrade(MakeTrade(1, 1'500, Px(10.00), 100)).empty());
    ASSERT_EQ(matcher.FindOrder(1)->queue_ahead, 900);

    const BookSnapshotEvent next =
        MakeBook(1, 2'000, {{Px(10.00), 800}}, {});
    // delta_cancel = max(0, 1000 - 800 - 100) = 100;
    // denom = max(1000, 900) = 1000;
    // delta_ahead = floor(0.5 * 100 * 900 / 1000) = 45 -> 855.
    matcher.OnBookSnapshot(prev, next);
    ASSERT_NE(matcher.FindOrder(1), nullptr);
    EXPECT_EQ(matcher.FindOrder(1)->queue_ahead, 855);

    // Accumulated trade volume was cleared: identical next snapshot is a
    // no-op (delta_cancel = 0).
    matcher.OnBookSnapshot(next, next);
    ASSERT_NE(matcher.FindOrder(1), nullptr);
    EXPECT_EQ(matcher.FindOrder(1)->queue_ahead, 855);
  }
  {
    // Conservative mode: cancel_ahead_ratio = 0.0 leaves queue unchanged by
    // cancels (only same-price trade consumption applies).
    L2QueueMatcher matcher(L2QueueConfig{0.0});
    ASSERT_TRUE(matcher
                    .ProcessNewOrder(1, 1, Side::kBuy, OrderType::kLimit,
                                     Px(10.00), 1, prev)
                    .empty());
    ASSERT_TRUE(matcher.OnTrade(MakeTrade(1, 1'500, Px(10.00), 100)).empty());
    const BookSnapshotEvent next =
        MakeBook(1, 2'000, {{Px(10.00), 800}}, {});
    matcher.OnBookSnapshot(prev, next);
    ASSERT_NE(matcher.FindOrder(1), nullptr);
    EXPECT_EQ(matcher.FindOrder(1)->queue_ahead, 900);
  }
}

TEST(L2QueueMatcherTest, LimitUpBuyQueuesWithAllowQueueOnly) {
  const PriceLimitBounds bounds{Px(11.00), Px(9.00)};
  L2QueueMatcher matcher;
  const BookSnapshotEvent book =
      MakeBook(1, 1'000, {{Px(11.00), 300}}, {});

  // Buy at limit_up queues (does not reject) and rests with queue ahead.
  EXPECT_TRUE(matcher
                  .ProcessNewOrder(1, 1, Side::kBuy, OrderType::kLimit,
                                   Px(11.00), 200, book, bounds)
                  .empty());
  const RestingL2Order* resting = matcher.FindOrder(1);
  ASSERT_NE(resting, nullptr);
  EXPECT_EQ(resting->leaves_qty, 200);
  EXPECT_EQ(resting->queue_ahead, 300);

  // Above limit_up is rejected and never rests.
  EXPECT_TRUE(matcher
                  .ProcessNewOrder(2, 1, Side::kBuy, OrderType::kLimit,
                                   Px(11.01), 200, book, bounds)
                  .empty());
  EXPECT_EQ(matcher.FindOrder(2), nullptr);

  // Sell at limit_down also queues; below limit_down is rejected.
  const BookSnapshotEvent book_down =
      MakeBook(1, 1'000, {}, {{Px(9.00), 250}});
  EXPECT_TRUE(matcher
                  .ProcessNewOrder(3, 1, Side::kSell, OrderType::kLimit,
                                   Px(9.00), 100, book_down, bounds)
                  .empty());
  ASSERT_NE(matcher.FindOrder(3), nullptr);
  EXPECT_EQ(matcher.FindOrder(3)->queue_ahead, 250);
  EXPECT_TRUE(matcher
                  .ProcessNewOrder(4, 1, Side::kSell, OrderType::kLimit,
                                   Px(8.99), 100, book_down, bounds)
                  .empty());
  EXPECT_EQ(matcher.FindOrder(4), nullptr);
}

TEST(L2QueueMatcherTest, CancelOrderRemovesRestingCleanly) {
  L2QueueMatcher matcher;
  const BookSnapshotEvent book =
      MakeBook(1, 1'000, {{Px(10.00), 500}}, {});
  ASSERT_TRUE(matcher
                  .ProcessNewOrder(1, 1, Side::kBuy, OrderType::kLimit,
                                   Px(10.00), 100, book)
                  .empty());
  ASSERT_NE(matcher.FindOrder(1), nullptr);
  EXPECT_TRUE(matcher.CancelOrder(1));
  EXPECT_EQ(matcher.FindOrder(1), nullptr);
  EXPECT_FALSE(matcher.CancelOrder(1));

  // Cancelled order no longer contributes to own_qty_ahead.
  ASSERT_TRUE(matcher
                  .ProcessNewOrder(2, 1, Side::kBuy, OrderType::kLimit,
                                   Px(10.00), 50, book)
                  .empty());
  ASSERT_NE(matcher.FindOrder(2), nullptr);
  EXPECT_EQ(matcher.FindOrder(2)->queue_ahead, 500);
}

TEST(L2QueueMatcherTest, CancelOrderDecrementsLaterOwnOrdersQueueAhead) {
  L2QueueMatcher matcher;
  const BookSnapshotEvent book = MakeBook(
      1, 1'000, {{Px(10.00), 300}}, {{Px(10.50), 400}});
  ASSERT_TRUE(matcher
                  .ProcessNewOrder(1, 1, Side::kBuy, OrderType::kLimit,
                                   Px(10.00), 100, book)
                  .empty());
  ASSERT_TRUE(matcher
                  .ProcessNewOrder(2, 1, Side::kBuy, OrderType::kLimit,
                                   Px(10.00), 80, book)
                  .empty());
  ASSERT_TRUE(matcher
                  .ProcessNewOrder(3, 1, Side::kBuy, OrderType::kLimit,
                                   Px(9.90), 50, book)
                  .empty());
  ASSERT_TRUE(matcher
                  .ProcessNewOrder(4, 1, Side::kSell, OrderType::kLimit,
                                   Px(10.50), 60, book)
                  .empty());
  ASSERT_TRUE(matcher
                  .ProcessNewOrder(5, 1, Side::kBuy, OrderType::kLimit,
                                   Px(10.00), 70, book)
                  .empty());
  ASSERT_EQ(matcher.FindOrder(1)->queue_ahead, 300);
  ASSERT_EQ(matcher.FindOrder(2)->queue_ahead, 400);
  ASSERT_EQ(matcher.FindOrder(3)->queue_ahead, 0);
  ASSERT_EQ(matcher.FindOrder(4)->queue_ahead, 400);
  ASSERT_EQ(matcher.FindOrder(5)->queue_ahead, 480);

  // Cancelling order 1 decrements only later same-price/same-side own orders.
  EXPECT_TRUE(matcher.CancelOrder(1));
  EXPECT_EQ(matcher.FindOrder(1), nullptr);
  ASSERT_NE(matcher.FindOrder(2), nullptr);
  EXPECT_EQ(matcher.FindOrder(2)->queue_ahead, 300);
  ASSERT_NE(matcher.FindOrder(3), nullptr);
  EXPECT_EQ(matcher.FindOrder(3)->queue_ahead, 0);
  ASSERT_NE(matcher.FindOrder(4), nullptr);
  EXPECT_EQ(matcher.FindOrder(4)->queue_ahead, 400);
  ASSERT_NE(matcher.FindOrder(5), nullptr);
  EXPECT_EQ(matcher.FindOrder(5)->queue_ahead, 380);

  // Cancelling a later order leaves earlier orders untouched.
  EXPECT_TRUE(matcher.CancelOrder(5));
  ASSERT_NE(matcher.FindOrder(2), nullptr);
  EXPECT_EQ(matcher.FindOrder(2)->queue_ahead, 300);
  EXPECT_EQ(matcher.FindOrder(3)->queue_ahead, 0);
  EXPECT_EQ(matcher.FindOrder(4)->queue_ahead, 400);

  // Cancelling order 2 does not touch unrelated price/side orders.
  EXPECT_TRUE(matcher.CancelOrder(2));
  EXPECT_EQ(matcher.FindOrder(2), nullptr);
  ASSERT_NE(matcher.FindOrder(3), nullptr);
  EXPECT_EQ(matcher.FindOrder(3)->queue_ahead, 0);
  ASSERT_NE(matcher.FindOrder(4), nullptr);
  EXPECT_EQ(matcher.FindOrder(4)->queue_ahead, 400);
}

TEST(L2QueueMatcherTest, NonMarketOrdersRejectNonPositiveLimitPrice) {
  L2QueueMatcher matcher;
  const BookSnapshotEvent book = MakeBook(
      1, 1'000, {{Px(10.00), 500}}, {{Px(10.05), 500}});
  OrderId id = 1;
  for (Side side : {Side::kBuy, Side::kSell}) {
    for (OrderType type : {OrderType::kLimit, OrderType::kIOC,
                           OrderType::kFOK}) {
      for (Price limit_price : {Price{0}, Price{-1}}) {
        const std::vector<L2Fill> fills = matcher.ProcessNewOrder(
            id, 1, side, type, limit_price, 100, book);
        EXPECT_TRUE(fills.empty());
        EXPECT_EQ(matcher.FindOrder(id), nullptr);
        ++id;
      }
    }
  }
}

TEST(L2QueueMatcherTest, ConfigClampsCancelRatio) {
  EXPECT_DOUBLE_EQ(L2QueueMatcher(L2QueueConfig{2.0}).Config()
                       .cancel_ahead_ratio,
                   1.0);
  EXPECT_DOUBLE_EQ(L2QueueMatcher(L2QueueConfig{-1.0}).Config()
                       .cancel_ahead_ratio,
                   0.0);
  EXPECT_DOUBLE_EQ(
      L2QueueMatcher(
          L2QueueConfig{std::numeric_limits<double>::quiet_NaN()})
          .Config()
          .cancel_ahead_ratio,
      0.0);
  EXPECT_DOUBLE_EQ(L2QueueMatcher().Config().cancel_ahead_ratio, 0.5);
}

TEST(L2QueueMatcherTest, InvalidInputsReturnEmpty) {
  L2QueueMatcher matcher;
  const BookSnapshotEvent book =
      MakeBook(1, 1'000, {{Px(10.00), 500}}, {{Px(10.05), 500}});
  EXPECT_TRUE(matcher
                  .ProcessNewOrder(1, 1, Side::kBuy, OrderType::kLimit,
                                   Px(10.00), 0, book)
                  .empty());
  EXPECT_TRUE(
      matcher
          .ProcessNewOrder(2, 1, Side::kBuy,
                           static_cast<OrderType>(99), Px(10.00), 100, book)
          .empty());
  EXPECT_TRUE(matcher.OnTrade(MakeTrade(1, 2'000, Px(10.00), 0)).empty());
  EXPECT_TRUE(matcher.OnTrade(MakeTrade(1, 2'000, 0, 100)).empty());
}

}  // namespace
