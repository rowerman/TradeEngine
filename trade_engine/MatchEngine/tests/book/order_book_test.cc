#include <cstdint>
#include <map>
#include <memory>
#include <memory_resource>
#include <random>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#include "matchcore/book/order_book.h"

namespace {

struct EventCollector {
  std::vector<trading::MatchEvent> events;
  std::vector<trading::L2LevelDelta> deltas;

  void OnMatchEvent(const trading::MatchEvent& event) {
    events.push_back(event);
  }

  void OnL2Delta(const trading::L2LevelDelta& delta) {
    deltas.push_back(delta);
  }
};

struct DeltaCollector {
  std::vector<trading::L2LevelDelta> deltas;

  void OnMatchEvent(const trading::MatchEvent&) {}

  void OnL2Delta(const trading::L2LevelDelta& delta) {
    deltas.push_back(delta);
  }
};

template <typename Event>
std::vector<Event> EventsOfType(const EventCollector& collector) {
  std::vector<Event> result;
  for (const auto& event : collector.events) {
    if (const auto* typed = std::get_if<Event>(&event)) {
      result.push_back(*typed);
    }
  }
  return result;
}

trading::OrderCommand MakeNewOrder(
    trading::OrderId order_id, trading::Side side, trading::OrderType order_type,
    trading::Price price, trading::Qty qty,
    trading::AccountId account_id = 1000) {
  return {
      .req_id = order_id,
      .cmd_type = trading::CmdType::kNewOrder,
      .side = side,
      .order_type = order_type,
      .symbol_id = 1,
      .order_id = order_id,
      .account_id = account_id,
      .price = price,
      .qty = qty,
      .timestamp_ns = order_id,
  };
}

trading::OrderCommand MakeCancel(trading::OrderId order_id,
                                 trading::AccountId account_id = 1000) {
  return {
      .req_id = order_id + 10'000,
      .cmd_type = trading::CmdType::kCancelOrder,
      .symbol_id = 1,
      .order_id = order_id,
      .account_id = account_id,
      .timestamp_ns = order_id + 10'000,
  };
}

TEST(OrderBookTest, AcksAndRestsLimitBuyOrder) {
  matchcore::OrderBook<64> book{1};
  EventCollector events;

  EXPECT_TRUE(book.Process(
      MakeNewOrder(1, trading::Side::kBuy, trading::OrderType::kLimit, 100,
                   10, 7),
      events));

  ASSERT_EQ(events.events.size(), 1U);
  const auto ack = std::get<trading::OrderAckEvent>(events.events.front());
  EXPECT_EQ(ack.order_id, 1U);
  EXPECT_EQ(ack.account_id, 7U);
  EXPECT_EQ(ack.qty, 10);
  EXPECT_EQ(book.BestBid(), 100);
  EXPECT_EQ(book.BestAsk(), std::nullopt);
  EXPECT_EQ(book.LevelQuantity(trading::Side::kBuy, 100), 10);
  EXPECT_EQ(book.ActiveOrderCount(), 1U);
  EXPECT_TRUE(book.ContainsOrder(1));
}

TEST(OrderBookTest, AcksAndRestsLimitSellOrder) {
  matchcore::OrderBook<64> book{1};
  EventCollector events;

  EXPECT_TRUE(book.Process(
      MakeNewOrder(1, trading::Side::kSell, trading::OrderType::kLimit, 200,
                   20),
      events));

  EXPECT_EQ(EventsOfType<trading::OrderAckEvent>(events).size(), 1U);
  EXPECT_EQ(book.BestAsk(), 200);
  EXPECT_EQ(book.LevelQuantity(trading::Side::kSell, 200), 20);
}

TEST(OrderBookTest, RejectsInvalidQuantity) {
  matchcore::OrderBook<64> book{1};
  EventCollector events;

  for (const trading::Qty qty : {0, -1}) {
    events.events.clear();
    EXPECT_FALSE(book.Process(
        MakeNewOrder(1, trading::Side::kBuy, trading::OrderType::kLimit, 100,
                     qty),
        events));
    const auto rejected =
        EventsOfType<trading::OrderRejectedEvent>(events);
    ASSERT_EQ(rejected.size(), 1U);
    EXPECT_EQ(rejected.front().reason,
              trading::RejectReason::kInvalidOrder);
  }
  EXPECT_EQ(book.ActiveOrderCount(), 0U);
}

TEST(OrderBookTest, RejectsInvalidLimitPrice) {
  matchcore::OrderBook<64> book{1};
  EventCollector events;

  EXPECT_FALSE(book.Process(
      MakeNewOrder(1, trading::Side::kBuy, trading::OrderType::kLimit, 0, 10),
      events));
  EXPECT_EQ(EventsOfType<trading::OrderRejectedEvent>(events).size(), 1U);
  EXPECT_EQ(book.BestBid(), std::nullopt);
}

TEST(OrderBookTest, RejectsMarketOrderWithNonZeroPrice) {
  matchcore::OrderBook<64> book{1};
  EventCollector events;

  EXPECT_FALSE(book.Process(
      MakeNewOrder(1, trading::Side::kBuy, trading::OrderType::kMarket, 100,
                   10),
      events));
  EXPECT_EQ(EventsOfType<trading::OrderRejectedEvent>(events).size(), 1U);
}

TEST(OrderBookTest, RejectsInvalidSideAndOrderType) {
  matchcore::OrderBook<64> book{1};
  EventCollector events;

  auto invalid_side =
      MakeNewOrder(1, trading::Side::kBuy, trading::OrderType::kLimit, 100, 10);
  invalid_side.side = static_cast<trading::Side>(9);
  EXPECT_FALSE(book.Process(invalid_side, events));

  events.events.clear();
  auto invalid_type =
      MakeNewOrder(2, trading::Side::kBuy, trading::OrderType::kLimit, 100, 10);
  invalid_type.order_type = static_cast<trading::OrderType>(9);
  EXPECT_FALSE(book.Process(invalid_type, events));

  EXPECT_EQ(EventsOfType<trading::OrderRejectedEvent>(events).size(), 1U);
}

TEST(OrderBookTest, RejectsInvalidCommandType) {
  matchcore::OrderBook<64> book{1};
  EventCollector events;
  auto command =
      MakeNewOrder(1, trading::Side::kBuy, trading::OrderType::kLimit, 100, 10);
  command.cmd_type = static_cast<trading::CmdType>(9);

  EXPECT_FALSE(book.Process(command, events));
  EXPECT_EQ(EventsOfType<trading::OrderRejectedEvent>(events).size(), 1U);
}

TEST(OrderBookTest, RejectsSymbolMismatch) {
  matchcore::OrderBook<64> book{1};
  EventCollector events;
  auto command =
      MakeNewOrder(1, trading::Side::kBuy, trading::OrderType::kLimit, 100, 10);
  command.symbol_id = 2;

  EXPECT_FALSE(book.Process(command, events));
  EXPECT_EQ(EventsOfType<trading::OrderRejectedEvent>(events).size(), 1U);
}

TEST(OrderBookTest, RejectsDuplicateActiveOrderId) {
  matchcore::OrderBook<64> book{1};
  EventCollector events;
  EXPECT_TRUE(book.Process(
      MakeNewOrder(1, trading::Side::kBuy, trading::OrderType::kLimit, 100, 10),
      events));

  events.events.clear();
  EXPECT_FALSE(book.Process(
      MakeNewOrder(1, trading::Side::kBuy, trading::OrderType::kLimit, 101, 20),
      events));

  EXPECT_EQ(EventsOfType<trading::OrderRejectedEvent>(events).size(), 1U);
  EXPECT_EQ(book.ActiveOrderCount(), 1U);
  EXPECT_EQ(book.BestBid(), 100);
  EXPECT_EQ(book.LevelQuantity(trading::Side::kBuy, 100), 10);
}

TEST(OrderBookTest, RejectsCancelForUnknownOrder) {
  matchcore::OrderBook<64> book{1};
  EventCollector events;

  EXPECT_FALSE(book.Process(MakeCancel(99), events));
  EXPECT_EQ(EventsOfType<trading::OrderRejectedEvent>(events).size(), 1U);
}

TEST(OrderBookTest, RejectsCancelForDifferentAccount) {
  matchcore::OrderBook<64> book{1};
  EventCollector events;
  EXPECT_TRUE(book.Process(
      MakeNewOrder(1, trading::Side::kSell, trading::OrderType::kLimit, 100, 10,
                   7),
      events));

  events.events.clear();
  EXPECT_FALSE(book.Process(MakeCancel(1, 8), events));
  EXPECT_EQ(EventsOfType<trading::OrderRejectedEvent>(events).size(), 1U);
  EXPECT_TRUE(book.ContainsOrder(1));
}

TEST(OrderBookTest, LimitBuyMatchesBestAskAtMakerPrice) {
  matchcore::OrderBook<64> book{1};
  EventCollector events;
  EXPECT_TRUE(book.Process(
      MakeNewOrder(10, trading::Side::kSell, trading::OrderType::kLimit, 100,
                   100, 20),
      events));

  events.events.clear();
  EXPECT_TRUE(book.Process(
      MakeNewOrder(20, trading::Side::kBuy, trading::OrderType::kLimit, 110, 40,
                   10),
      events));

  const auto trades = EventsOfType<trading::TradeEvent>(events);
  ASSERT_EQ(trades.size(), 1U);
  const auto& trade = trades.front();
  EXPECT_EQ(trade.trade_id, 1U);
  EXPECT_EQ(trade.aggressor_side, trading::Side::kBuy);
  EXPECT_EQ(trade.exec_price, 100);
  EXPECT_EQ(trade.exec_qty, 40);
  EXPECT_EQ(trade.maker_order_id, 10U);
  EXPECT_EQ(trade.maker_account_id, 20U);
  EXPECT_EQ(trade.maker_leaves_qty, 60);
  EXPECT_EQ(trade.taker_order_id, 20U);
  EXPECT_EQ(trade.taker_account_id, 10U);
  EXPECT_EQ(trade.taker_leaves_qty, 0);
  EXPECT_EQ(trade.BuyerOrderId(), 20U);
  EXPECT_EQ(trade.SellerOrderId(), 10U);
  EXPECT_EQ(book.BestAsk(), 100);
  EXPECT_EQ(book.LevelQuantity(trading::Side::kSell, 100), 60);
  EXPECT_EQ(book.ActiveOrderCount(), 1U);
}

TEST(OrderBookTest, LimitSellMatchesBestBidAtMakerPrice) {
  matchcore::OrderBook<64> book{1};
  EventCollector events;
  EXPECT_TRUE(book.Process(
      MakeNewOrder(10, trading::Side::kBuy, trading::OrderType::kLimit, 200,
                   100, 20),
      events));

  events.events.clear();
  EXPECT_TRUE(book.Process(
      MakeNewOrder(20, trading::Side::kSell, trading::OrderType::kLimit, 190,
                   30, 10),
      events));

  const auto trades = EventsOfType<trading::TradeEvent>(events);
  ASSERT_EQ(trades.size(), 1U);
  EXPECT_EQ(trades.front().exec_price, 200);
  EXPECT_EQ(trades.front().maker_leaves_qty, 70);
  EXPECT_EQ(trades.front().taker_leaves_qty, 0);
  EXPECT_EQ(book.BestBid(), 200);
  EXPECT_EQ(book.LevelQuantity(trading::Side::kBuy, 200), 70);
}

TEST(OrderBookTest, MatchesByPriceThenTimePriority) {
  matchcore::OrderBook<64> book{1};
  EventCollector events;
  EXPECT_TRUE(book.Process(
      MakeNewOrder(2, trading::Side::kSell, trading::OrderType::kLimit, 101,
                   50, 20),
      events));
  EXPECT_TRUE(book.Process(
      MakeNewOrder(3, trading::Side::kSell, trading::OrderType::kLimit, 100,
                   30, 30),
      events));
  EXPECT_TRUE(book.Process(
      MakeNewOrder(4, trading::Side::kSell, trading::OrderType::kLimit, 100,
                   30, 40),
      events));

  events.events.clear();
  EXPECT_TRUE(book.Process(
      MakeNewOrder(1, trading::Side::kBuy, trading::OrderType::kLimit, 101,
                   100, 10),
      events));

  const auto trades = EventsOfType<trading::TradeEvent>(events);
  ASSERT_EQ(trades.size(), 3U);
  EXPECT_EQ(trades[0].maker_order_id, 3U);
  EXPECT_EQ(trades[0].exec_qty, 30);
  EXPECT_EQ(trades[0].exec_price, 100);
  EXPECT_EQ(trades[1].maker_order_id, 4U);
  EXPECT_EQ(trades[1].exec_qty, 30);
  EXPECT_EQ(trades[1].exec_price, 100);
  EXPECT_EQ(trades[2].maker_order_id, 2U);
  EXPECT_EQ(trades[2].exec_qty, 40);
  EXPECT_EQ(trades[2].exec_price, 101);
  EXPECT_EQ(trades[0].taker_leaves_qty, 70);
  EXPECT_EQ(trades[1].taker_leaves_qty, 40);
  EXPECT_EQ(trades[2].taker_leaves_qty, 0);
  EXPECT_EQ(book.BestAsk(), 101);
  EXPECT_EQ(book.LevelQuantity(trading::Side::kSell, 101), 10);
  EXPECT_EQ(book.ActiveOrderCount(), 1U);
}

TEST(OrderBookTest, LimitRemainderRestsOnBookAfterPartialFill) {
  matchcore::OrderBook<64> book{1};
  EventCollector events;
  EXPECT_TRUE(book.Process(
      MakeNewOrder(10, trading::Side::kSell, trading::OrderType::kLimit, 100,
                   30),
      events));

  events.events.clear();
  EXPECT_TRUE(book.Process(
      MakeNewOrder(20, trading::Side::kBuy, trading::OrderType::kLimit, 110,
                   100),
      events));

  EXPECT_EQ(EventsOfType<trading::TradeEvent>(events).size(), 1U);
  EXPECT_EQ(EventsOfType<trading::OrderCanceledEvent>(events).size(), 0U);
  EXPECT_EQ(book.BestBid(), 110);
  EXPECT_EQ(book.LevelQuantity(trading::Side::kBuy, 110), 70);
  EXPECT_TRUE(book.ContainsOrder(20));
}

TEST(OrderBookTest, MarketBuySweepsLevelsAndCancelsRemainder) {
  matchcore::OrderBook<64> book{1};
  EventCollector events;
  EXPECT_TRUE(book.Process(
      MakeNewOrder(2, trading::Side::kSell, trading::OrderType::kLimit, 100,
                   30),
      events));
  EXPECT_TRUE(book.Process(
      MakeNewOrder(3, trading::Side::kSell, trading::OrderType::kLimit, 101,
                   50),
      events));

  events.events.clear();
  EXPECT_TRUE(book.Process(
      MakeNewOrder(1, trading::Side::kBuy, trading::OrderType::kMarket, 0, 100),
      events));

  const auto trades = EventsOfType<trading::TradeEvent>(events);
  const auto canceled = EventsOfType<trading::OrderCanceledEvent>(events);
  ASSERT_EQ(trades.size(), 2U);
  ASSERT_EQ(canceled.size(), 1U);
  EXPECT_EQ(trades[0].exec_price, 100);
  EXPECT_EQ(trades[1].exec_price, 101);
  EXPECT_EQ(trades[1].taker_leaves_qty, 20);
  EXPECT_EQ(canceled.front().canceled_qty, 20);
  EXPECT_EQ(book.BestAsk(), std::nullopt);
  EXPECT_EQ(book.ActiveOrderCount(), 0U);
}

TEST(OrderBookTest, MarketSellSweepsBidLevels) {
  matchcore::OrderBook<64> book{1};
  EventCollector events;
  EXPECT_TRUE(book.Process(
      MakeNewOrder(2, trading::Side::kBuy, trading::OrderType::kLimit, 200, 40),
      events));
  EXPECT_TRUE(book.Process(
      MakeNewOrder(3, trading::Side::kBuy, trading::OrderType::kLimit, 199, 20),
      events));

  events.events.clear();
  EXPECT_TRUE(book.Process(
      MakeNewOrder(1, trading::Side::kSell, trading::OrderType::kMarket, 0, 50),
      events));

  const auto trades = EventsOfType<trading::TradeEvent>(events);
  ASSERT_EQ(trades.size(), 2U);
  EXPECT_EQ(trades[0].exec_price, 200);
  EXPECT_EQ(trades[0].exec_qty, 40);
  EXPECT_EQ(trades[1].exec_price, 199);
  EXPECT_EQ(trades[1].exec_qty, 10);
  EXPECT_EQ(book.BestBid(), 199);
  EXPECT_EQ(book.LevelQuantity(trading::Side::kBuy, 199), 10);
}

TEST(OrderBookTest, MarketOrderWithEmptyBookCancelsEntireQuantity) {
  matchcore::OrderBook<64> book{1};
  EventCollector events;

  EXPECT_TRUE(book.Process(
      MakeNewOrder(1, trading::Side::kBuy, trading::OrderType::kMarket, 0, 50),
      events));

  EXPECT_EQ(EventsOfType<trading::OrderAckEvent>(events).size(), 1U);
  EXPECT_EQ(EventsOfType<trading::TradeEvent>(events).size(), 0U);
  const auto canceled = EventsOfType<trading::OrderCanceledEvent>(events);
  ASSERT_EQ(canceled.size(), 1U);
  EXPECT_EQ(canceled.front().canceled_qty, 50);
  EXPECT_EQ(book.ActiveOrderCount(), 0U);
}

TEST(OrderBookTest, IocMatchesAndCancelsRemainder) {
  matchcore::OrderBook<64> book{1};
  EventCollector events;
  EXPECT_TRUE(book.Process(
      MakeNewOrder(10, trading::Side::kSell, trading::OrderType::kLimit, 100,
                   40),
      events));

  events.events.clear();
  EXPECT_TRUE(book.Process(
      MakeNewOrder(20, trading::Side::kBuy, trading::OrderType::kIOC, 100, 100),
      events));

  const auto trades = EventsOfType<trading::TradeEvent>(events);
  const auto canceled = EventsOfType<trading::OrderCanceledEvent>(events);
  ASSERT_EQ(trades.size(), 1U);
  ASSERT_EQ(canceled.size(), 1U);
  EXPECT_EQ(trades.front().taker_leaves_qty, 60);
  EXPECT_EQ(canceled.front().canceled_qty, 60);
  EXPECT_EQ(book.ActiveOrderCount(), 0U);
}

TEST(OrderBookTest, IocWithoutCrossCancelsEntireQuantity) {
  matchcore::OrderBook<64> book{1};
  EventCollector events;
  EXPECT_TRUE(book.Process(
      MakeNewOrder(10, trading::Side::kSell, trading::OrderType::kLimit, 100,
                   40),
      events));

  events.events.clear();
  EXPECT_TRUE(book.Process(
      MakeNewOrder(20, trading::Side::kBuy, trading::OrderType::kIOC, 90, 100),
      events));

  EXPECT_EQ(EventsOfType<trading::TradeEvent>(events).size(), 0U);
  const auto canceled = EventsOfType<trading::OrderCanceledEvent>(events);
  ASSERT_EQ(canceled.size(), 1U);
  EXPECT_EQ(canceled.front().canceled_qty, 100);
  EXPECT_EQ(book.BestAsk(), 100);
  EXPECT_EQ(book.LevelQuantity(trading::Side::kSell, 100), 40);
}

TEST(OrderBookTest, IocSellMatchesBidAndCancelsRemainder) {
  matchcore::OrderBook<64> book{1};
  EventCollector events;
  EXPECT_TRUE(book.Process(
      MakeNewOrder(10, trading::Side::kBuy, trading::OrderType::kLimit, 200, 30),
      events));

  events.events.clear();
  EXPECT_TRUE(book.Process(
      MakeNewOrder(20, trading::Side::kSell, trading::OrderType::kIOC, 200, 50),
      events));

  const auto trades = EventsOfType<trading::TradeEvent>(events);
  const auto canceled = EventsOfType<trading::OrderCanceledEvent>(events);
  ASSERT_EQ(trades.size(), 1U);
  ASSERT_EQ(canceled.size(), 1U);
  EXPECT_EQ(trades.front().exec_price, 200);
  EXPECT_EQ(trades.front().taker_leaves_qty, 20);
  EXPECT_EQ(canceled.front().canceled_qty, 20);
  EXPECT_EQ(book.ActiveOrderCount(), 0U);
}

TEST(OrderBookTest, FokFailureLeavesBookUnchanged) {
  matchcore::OrderBook<64> book{1};
  EventCollector events;
  EXPECT_TRUE(book.Process(
      MakeNewOrder(10, trading::Side::kSell, trading::OrderType::kLimit, 100,
                   50),
      events));

  events.events.clear();
  EXPECT_FALSE(book.Process(
      MakeNewOrder(20, trading::Side::kBuy, trading::OrderType::kFOK, 100, 60),
      events));

  EXPECT_EQ(EventsOfType<trading::OrderRejectedEvent>(events).size(), 1U);
  EXPECT_EQ(EventsOfType<trading::OrderAckEvent>(events).size(), 0U);
  EXPECT_EQ(EventsOfType<trading::TradeEvent>(events).size(), 0U);
  EXPECT_EQ(book.BestAsk(), 100);
  EXPECT_EQ(book.LevelQuantity(trading::Side::kSell, 100), 50);
  EXPECT_EQ(book.ActiveOrderCount(), 1U);
}

TEST(OrderBookTest, FokMatchesAcrossLevels) {
  matchcore::OrderBook<64> book{1};
  EventCollector events;
  EXPECT_TRUE(book.Process(
      MakeNewOrder(2, trading::Side::kSell, trading::OrderType::kLimit, 100,
                   30),
      events));
  EXPECT_TRUE(book.Process(
      MakeNewOrder(3, trading::Side::kSell, trading::OrderType::kLimit, 101,
                   30),
      events));

  events.events.clear();
  EXPECT_TRUE(book.Process(
      MakeNewOrder(1, trading::Side::kBuy, trading::OrderType::kFOK, 101, 60),
      events));

  const auto trades = EventsOfType<trading::TradeEvent>(events);
  ASSERT_EQ(trades.size(), 2U);
  EXPECT_EQ(trades[0].maker_order_id, 2U);
  EXPECT_EQ(trades[1].maker_order_id, 3U);
  EXPECT_EQ(trades[1].taker_leaves_qty, 0);
  EXPECT_EQ(EventsOfType<trading::OrderCanceledEvent>(events).size(), 0U);
  EXPECT_EQ(book.ActiveOrderCount(), 0U);
}

TEST(OrderBookTest, FokSellMatchesAcrossBidLevels) {
  matchcore::OrderBook<64> book{1};
  EventCollector events;
  EXPECT_TRUE(book.Process(
      MakeNewOrder(2, trading::Side::kBuy, trading::OrderType::kLimit, 200, 40),
      events));
  EXPECT_TRUE(book.Process(
      MakeNewOrder(3, trading::Side::kBuy, trading::OrderType::kLimit, 199, 20),
      events));

  events.events.clear();
  EXPECT_TRUE(book.Process(
      MakeNewOrder(1, trading::Side::kSell, trading::OrderType::kFOK, 199, 60),
      events));

  const auto trades = EventsOfType<trading::TradeEvent>(events);
  ASSERT_EQ(trades.size(), 2U);
  EXPECT_EQ(trades[0].maker_order_id, 2U);
  EXPECT_EQ(trades[0].exec_price, 200);
  EXPECT_EQ(trades[1].maker_order_id, 3U);
  EXPECT_EQ(trades[1].exec_price, 199);
  EXPECT_EQ(trades[1].taker_leaves_qty, 0);
  EXPECT_EQ(EventsOfType<trading::OrderCanceledEvent>(events).size(), 0U);
  EXPECT_EQ(book.ActiveOrderCount(), 0U);
}

TEST(OrderBookTest, CancelMiddleOrderPreservesRemainingFifo) {
  matchcore::OrderBook<64> book{1};
  EventCollector events;
  for (trading::OrderId order_id = 1; order_id <= 3; ++order_id) {
    EXPECT_TRUE(book.Process(
        MakeNewOrder(order_id, trading::Side::kBuy, trading::OrderType::kLimit,
                     100, 10),
        events));
  }

  events.events.clear();
  EXPECT_TRUE(book.Process(MakeCancel(2), events));
  const auto canceled = EventsOfType<trading::OrderCanceledEvent>(events);
  ASSERT_EQ(canceled.size(), 1U);
  EXPECT_EQ(canceled.front().order_id, 2U);
  EXPECT_EQ(canceled.front().canceled_qty, 10);
  EXPECT_EQ(book.LevelQuantity(trading::Side::kBuy, 100), 20);
  EXPECT_EQ(book.ActiveOrderCount(), 2U);

  events.events.clear();
  EXPECT_TRUE(book.Process(
      MakeNewOrder(4, trading::Side::kSell, trading::OrderType::kLimit, 100,
                   20),
      events));
  const auto trades = EventsOfType<trading::TradeEvent>(events);
  ASSERT_EQ(trades.size(), 2U);
  EXPECT_EQ(trades[0].maker_order_id, 1U);
  EXPECT_EQ(trades[1].maker_order_id, 3U);
  EXPECT_EQ(book.ActiveOrderCount(), 0U);
}

TEST(OrderBookTest, CancelRemovesBestPriceLevel) {
  matchcore::OrderBook<64> book{1};
  EventCollector events;
  EXPECT_TRUE(book.Process(
      MakeNewOrder(1, trading::Side::kSell, trading::OrderType::kLimit, 100, 10),
      events));

  events.events.clear();
  EXPECT_TRUE(book.Process(MakeCancel(1), events));
  EXPECT_EQ(EventsOfType<trading::OrderCanceledEvent>(events).size(), 1U);
  EXPECT_EQ(book.BestAsk(), std::nullopt);
  EXPECT_EQ(book.LevelQuantity(trading::Side::kSell, 100), 0);
  EXPECT_FALSE(book.ContainsOrder(1));
}

TEST(OrderBookTest, EmitsL2DeltaWhenRestingOrderIsAddedAndCanceled) {
  matchcore::OrderBook<64> book{1};
  EventCollector events;

  EXPECT_TRUE(book.Process(
      MakeNewOrder(1, trading::Side::kBuy, trading::OrderType::kLimit, 100, 10),
      events));

  ASSERT_EQ(events.deltas.size(), 1U);
  EXPECT_EQ(events.deltas.front().symbol_id, 1U);
  EXPECT_EQ(events.deltas.front().side, trading::Side::kBuy);
  EXPECT_EQ(events.deltas.front().price, 100);
  EXPECT_EQ(events.deltas.front().new_total_qty, 10);
  EXPECT_EQ(events.deltas.front().new_order_count, 1U);

  events.deltas.clear();
  EXPECT_TRUE(book.Process(MakeCancel(1), events));
  ASSERT_EQ(events.deltas.size(), 1U);
  EXPECT_EQ(events.deltas.front().new_total_qty, 0);
  EXPECT_EQ(events.deltas.front().new_order_count, 0U);
}

TEST(OrderBookTest, EmitsL2DeltasForPartialFillAndLevelClear) {
  matchcore::OrderBook<64> book{1};
  EventCollector events;
  EXPECT_TRUE(book.Process(
      MakeNewOrder(10, trading::Side::kSell, trading::OrderType::kLimit, 100,
                   100),
      events));

  events.deltas.clear();
  EXPECT_TRUE(book.Process(
      MakeNewOrder(20, trading::Side::kBuy, trading::OrderType::kLimit, 100, 40),
      events));
  ASSERT_EQ(events.deltas.size(), 1U);
  EXPECT_EQ(events.deltas.front().side, trading::Side::kSell);
  EXPECT_EQ(events.deltas.front().new_total_qty, 60);
  EXPECT_EQ(events.deltas.front().new_order_count, 1U);

  events.deltas.clear();
  EXPECT_TRUE(book.Process(
      MakeNewOrder(21, trading::Side::kBuy, trading::OrderType::kLimit, 100, 60),
      events));
  ASSERT_EQ(events.deltas.size(), 1U);
  EXPECT_EQ(events.deltas.front().new_total_qty, 0);
  EXPECT_EQ(events.deltas.front().new_order_count, 0U);
}

TEST(OrderBookTest, ExportsTopNAndFullL2Snapshots) {
  matchcore::OrderBook<64> book{1};
  EventCollector events;
  EXPECT_TRUE(book.Process(
      MakeNewOrder(1, trading::Side::kBuy, trading::OrderType::kLimit, 100, 10),
      events));
  EXPECT_TRUE(book.Process(
      MakeNewOrder(2, trading::Side::kBuy, trading::OrderType::kLimit, 102, 20),
      events));
  EXPECT_TRUE(book.Process(
      MakeNewOrder(3, trading::Side::kBuy, trading::OrderType::kLimit, 101, 30),
      events));
  EXPECT_TRUE(book.Process(
      MakeNewOrder(4, trading::Side::kSell, trading::OrderType::kLimit, 105, 40),
      events));
  EXPECT_TRUE(book.Process(
      MakeNewOrder(5, trading::Side::kSell, trading::OrderType::kLimit, 103, 50),
      events));
  EXPECT_TRUE(book.Process(
      MakeNewOrder(6, trading::Side::kSell, trading::OrderType::kLimit, 104, 60),
      events));

  const auto bid_top_two = book.ExportL2Snapshot(trading::Side::kBuy, 2);
  ASSERT_EQ(bid_top_two.size(), 2U);
  EXPECT_EQ(bid_top_two[0].price, 102);
  EXPECT_EQ(bid_top_two[0].new_total_qty, 20);
  EXPECT_EQ(bid_top_two[1].price, 101);

  const auto ask_top_two = book.ExportL2Snapshot(trading::Side::kSell, 2);
  ASSERT_EQ(ask_top_two.size(), 2U);
  EXPECT_EQ(ask_top_two[0].price, 103);
  EXPECT_EQ(ask_top_two[1].price, 104);

  const auto full_bids = book.ExportL2Snapshot(trading::Side::kBuy);
  ASSERT_EQ(full_bids.size(), 3U);
  EXPECT_EQ(full_bids[2].price, 100);
}

TEST(OrderBookTest, IncrementalSnapshotKeepsTriggerPointAcrossLaterCommands) {
  matchcore::OrderBook<64> book{1};
  DeltaCollector sink;
  ASSERT_TRUE(book.Process(
      MakeNewOrder(1, trading::Side::kBuy, trading::OrderType::kLimit, 90, 10),
      1, sink));
  ASSERT_TRUE(book.Process(
      MakeNewOrder(2, trading::Side::kSell, trading::OrderType::kLimit, 100,
                   10),
      2, sink));
  ASSERT_TRUE(book.Process(
      MakeNewOrder(3, trading::Side::kBuy, trading::OrderType::kLimit, 80, 10),
      3, sink));
  ASSERT_TRUE(book.Process(
      MakeNewOrder(4, trading::Side::kSell, trading::OrderType::kLimit, 101,
                   10),
      4, sink));

  book.BeginOrderSnapshot();
  ASSERT_TRUE(book.Process(
      MakeNewOrder(5, trading::Side::kBuy, trading::OrderType::kLimit, 100, 4),
      5, sink));
  ASSERT_TRUE(book.Process(MakeCancel(3), 6, sink));
  ASSERT_TRUE(book.Process(
      MakeNewOrder(6, trading::Side::kBuy, trading::OrderType::kLimit, 70, 10),
      7, sink));

  std::vector<matchcore::OrderSnapshot> snapshot;
  bool completed = false;
  while (!completed) {
    completed = book.AdvanceOrderSnapshot(1, snapshot);
  }
  ASSERT_EQ(snapshot.size(), 4U);
  std::map<trading::OrderId, matchcore::OrderSnapshot> by_id;
  for (const auto& order : snapshot) {
    by_id.emplace(order.order_id, order);
  }
  EXPECT_EQ(by_id.size(), 4U);
  EXPECT_EQ(by_id.at(2).leaves_qty, 10);
  EXPECT_TRUE(by_id.contains(3));
  EXPECT_FALSE(by_id.contains(5));
  EXPECT_FALSE(by_id.contains(6));
}

TEST(OrderBookTest, FlatAndSparseLevelLayoutsProduceIdenticalBooks) {
  using SparseBook = matchcore::OrderBook<
      64, matchcore::OrderPool<matchcore::OrderNode, 64>,
      matchcore::PriceLevelLayout::kSparseOrdered>;
  matchcore::OrderBook<64> flat_book{1};
  SparseBook sparse_book{1};
  DeltaCollector flat_sink;
  DeltaCollector sparse_sink;

  const std::vector<trading::OrderCommand> commands{
      MakeNewOrder(1, trading::Side::kBuy, trading::OrderType::kLimit, 101, 9),
      MakeNewOrder(2, trading::Side::kBuy, trading::OrderType::kLimit, 103, 7),
      MakeNewOrder(3, trading::Side::kSell, trading::OrderType::kLimit, 105, 8),
      MakeNewOrder(4, trading::Side::kSell, trading::OrderType::kLimit, 104, 6),
      MakeNewOrder(5, trading::Side::kBuy, trading::OrderType::kLimit, 104, 4),
      MakeCancel(3),
  };
  for (const auto& command : commands) {
    EXPECT_EQ(flat_book.Process(command, flat_sink),
              sparse_book.Process(command, sparse_sink));
  }

  EXPECT_EQ(flat_book.BestBid(), sparse_book.BestBid());
  EXPECT_EQ(flat_book.BestAsk(), sparse_book.BestAsk());
  const auto flat_bids =
      flat_book.ExportL2Snapshot(trading::Side::kBuy);
  const auto sparse_bids =
      sparse_book.ExportL2Snapshot(trading::Side::kBuy);
  ASSERT_EQ(flat_bids.size(), sparse_bids.size());
  for (std::size_t index = 0; index < flat_bids.size(); ++index) {
    EXPECT_EQ(flat_bids[index].price, sparse_bids[index].price);
    EXPECT_EQ(flat_bids[index].new_total_qty,
              sparse_bids[index].new_total_qty);
    EXPECT_EQ(flat_bids[index].new_order_count,
              sparse_bids[index].new_order_count);
  }
}

TEST(OrderBookTest, ReplaysDeltasForOneHundredThousandCommands) {
  constexpr std::uint64_t kCommandCount = 100'000;
  constexpr trading::SymbolId kSymbolId = 1;
  auto book = std::make_unique<matchcore::OrderBook<8192>>(kSymbolId);
  DeltaCollector deltas;
  std::mt19937_64 random{0x4d41544348434f52ULL};
  std::uniform_int_distribution<int> action_distribution(0, 99);
  std::uniform_int_distribution<int> side_distribution(0, 1);
  std::uniform_int_distribution<int> order_type_distribution(0, 99);
  std::uniform_int_distribution<int> price_distribution(0, 200);
  std::uniform_int_distribution<trading::Qty> qty_distribution(1, 100);
  trading::OrderId next_order_id = 1;

  for (std::uint64_t index = 0; index < kCommandCount; ++index) {
    trading::OrderCommand command{};
    command.req_id = 1'000'000 + index;
    command.symbol_id = kSymbolId;
    command.account_id = 1 + index % 32;
    command.timestamp_ns = index + 1;

    const int action = action_distribution(random);
    if (action < 15 && next_order_id > 1) {
      command.cmd_type = trading::CmdType::kCancelOrder;
      command.order_id =
          1 + random() % static_cast<std::uint64_t>(next_order_id - 1);
    } else {
      const int order_type_roll = order_type_distribution(random);
      command.cmd_type = trading::CmdType::kNewOrder;
      command.order_id = next_order_id++;
      command.side = side_distribution(random) == 0
                         ? trading::Side::kBuy
                         : trading::Side::kSell;
      if (order_type_roll < 85) {
        command.order_type = trading::OrderType::kLimit;
      } else if (order_type_roll < 92) {
        command.order_type = trading::OrderType::kMarket;
      } else if (order_type_roll < 97) {
        command.order_type = trading::OrderType::kIOC;
      } else {
        command.order_type = trading::OrderType::kFOK;
      }
      command.qty = qty_distribution(random);
      command.price =
          command.order_type == trading::OrderType::kMarket
              ? 0
              : 9'000 + 10 * price_distribution(random);
    }
    static_cast<void>(book->Process(command, deltas));
  }

  using LevelKey = std::tuple<trading::Side, trading::Price>;
  using LevelValue =
      std::pair<trading::Qty, std::uint32_t>;
  std::map<LevelKey, LevelValue> replayed;
  for (const auto& delta : deltas.deltas) {
    const LevelKey key{delta.side, delta.price};
    if (delta.new_total_qty == 0 && delta.new_order_count == 0) {
      replayed.erase(key);
    } else {
      replayed[key] = {delta.new_total_qty, delta.new_order_count};
    }
  }

  const auto bids =
      book->ExportL2Snapshot(trading::Side::kBuy);
  const auto asks =
      book->ExportL2Snapshot(trading::Side::kSell);
  ASSERT_EQ(replayed.size(), bids.size() + asks.size());
  for (const auto& level : bids) {
    const auto level_it = replayed.find({level.side, level.price});
    ASSERT_NE(level_it, replayed.end());
    EXPECT_EQ(level_it->second.first, level.new_total_qty);
    EXPECT_EQ(level_it->second.second, level.new_order_count);
  }
  for (const auto& level : asks) {
    const auto level_it = replayed.find({level.side, level.price});
    ASSERT_NE(level_it, replayed.end());
    EXPECT_EQ(level_it->second.first, level.new_total_qty);
    EXPECT_EQ(level_it->second.second, level.new_order_count);
  }
}

// 计数型订单节点分配器，用于校验析构回收与幂等释放无泄漏且无重复释放。
struct CountingNodeAllocatorState {
  std::size_t acquire_count{0};
  std::size_t release_count{0};
  std::size_t double_release_count{0};
  std::size_t unknown_release_count{0};
  std::unordered_set<matchcore::OrderNode*> active_nodes;
  std::unordered_set<matchcore::OrderNode*> all_acquired_nodes;

  void Reset() {
    acquire_count = 0;
    release_count = 0;
    double_release_count = 0;
    unknown_release_count = 0;
    active_nodes.clear();
    all_acquired_nodes.clear();
  }
};

class CountingNodeAllocator {
 public:
  static inline CountingNodeAllocatorState state{};

  matchcore::OrderNode* Acquire() {
    auto* node = new matchcore::OrderNode{};
    ++state.acquire_count;
    state.active_nodes.insert(node);
    state.all_acquired_nodes.insert(node);
    return node;
  }

  void Release(matchcore::OrderNode* node) noexcept {
    if (node == nullptr) {
      return;
    }
    ++state.release_count;
    if (!state.active_nodes.erase(node)) {
      if (state.all_acquired_nodes.contains(node)) {
        ++state.double_release_count;
      } else {
        ++state.unknown_release_count;
      }
      return;
    }
    delete node;
  }
};

static_assert(matchcore::OrderNodeAllocatorPolicy<CountingNodeAllocator>);

// 计数型 PMR 资源，用于校验 SparseOrdered 价位表走外部资源且无净泄漏。
class CountingMemoryResource final : public std::pmr::memory_resource {
 public:
  explicit CountingMemoryResource(
      std::pmr::memory_resource* upstream = std::pmr::new_delete_resource())
      : upstream_(upstream) {}

  std::size_t alloc_count() const noexcept { return alloc_count_; }
  std::size_t dealloc_count() const noexcept { return dealloc_count_; }
  std::size_t bytes_allocated() const noexcept { return bytes_allocated_; }
  std::size_t bytes_deallocated() const noexcept { return bytes_deallocated_; }
  std::size_t live_bytes() const noexcept {
    return bytes_allocated_ - bytes_deallocated_;
  }

 private:
  void* do_allocate(std::size_t bytes, std::size_t alignment) override {
    void* ptr = upstream_->allocate(bytes, alignment);
    ++alloc_count_;
    bytes_allocated_ += bytes;
    return ptr;
  }

  void do_deallocate(void* ptr, std::size_t bytes,
                     std::size_t alignment) override {
    ++dealloc_count_;
    bytes_deallocated_ += bytes;
    upstream_->deallocate(ptr, bytes, alignment);
  }

  bool do_is_equal(const std::pmr::memory_resource& other) const
      noexcept override {
    return this == &other;
  }

  std::pmr::memory_resource* upstream_;
  std::size_t alloc_count_{0};
  std::size_t dealloc_count_{0};
  std::size_t bytes_allocated_{0};
  std::size_t bytes_deallocated_{0};
};

TEST(OrderBookTest, DestructorReleasesAllRestingOrders) {
  CountingNodeAllocator::state.Reset();
  {
    matchcore::OrderBook<64, CountingNodeAllocator> book{1};
    EventCollector events;
    // 挂入多档买单与卖单，并制造一次撤单与一次部分成交，保留活跃挂单直接析构。
    ASSERT_TRUE(book.Process(
        MakeNewOrder(1, trading::Side::kBuy, trading::OrderType::kLimit, 99, 10),
        events));
    ASSERT_TRUE(book.Process(
        MakeNewOrder(2, trading::Side::kBuy, trading::OrderType::kLimit, 100, 20),
        events));
    ASSERT_TRUE(book.Process(
        MakeNewOrder(3, trading::Side::kBuy, trading::OrderType::kLimit, 100, 15),
        events));
    ASSERT_TRUE(book.Process(
        MakeNewOrder(4, trading::Side::kSell, trading::OrderType::kLimit, 101, 30),
        events));
    ASSERT_TRUE(book.Process(
        MakeNewOrder(5, trading::Side::kSell, trading::OrderType::kLimit, 102, 25),
        events));
    ASSERT_TRUE(book.Process(MakeCancel(1), events));
    ASSERT_TRUE(book.Process(
        MakeNewOrder(6, trading::Side::kBuy, trading::OrderType::kLimit, 101, 10),
        events));
    EXPECT_EQ(book.ActiveOrderCount(), 4U);
    EXPECT_FALSE(CountingNodeAllocator::state.active_nodes.empty());
  }

  EXPECT_EQ(CountingNodeAllocator::state.acquire_count, 6U);
  EXPECT_EQ(CountingNodeAllocator::state.release_count, 6U);
  EXPECT_EQ(CountingNodeAllocator::state.double_release_count, 0U);
  EXPECT_EQ(CountingNodeAllocator::state.unknown_release_count, 0U);
  EXPECT_TRUE(CountingNodeAllocator::state.active_nodes.empty());
}

TEST(OrderBookTest, ReleaseAllIsIdempotentAndBookIsReusable) {
  CountingNodeAllocator::state.Reset();
  {
    matchcore::OrderBook<
        64, CountingNodeAllocator,
        matchcore::PriceLevelLayout::kSparseOrdered>
        book{1};
    EventCollector events;
    ASSERT_TRUE(book.Process(
        MakeNewOrder(1, trading::Side::kBuy, trading::OrderType::kLimit, 100, 10),
        events));
    ASSERT_TRUE(book.Process(
        MakeNewOrder(2, trading::Side::kSell, trading::OrderType::kLimit, 105, 20),
        events));
    book.BeginOrderSnapshot();
    ASSERT_TRUE(book.HasActiveOrderSnapshot());

    book.ReleaseAll();
    EXPECT_EQ(book.ActiveOrderCount(), 0U);
    EXPECT_EQ(book.BestBid(), std::nullopt);
    EXPECT_EQ(book.BestAsk(), std::nullopt);
    EXPECT_FALSE(book.HasActiveOrderSnapshot());
    EXPECT_EQ(CountingNodeAllocator::state.acquire_count, 2U);
    EXPECT_EQ(CountingNodeAllocator::state.release_count, 2U);
    EXPECT_EQ(CountingNodeAllocator::state.double_release_count, 0U);
    EXPECT_TRUE(CountingNodeAllocator::state.active_nodes.empty());

    // 连续第二次调用 ReleaseAll 必须幂等且不触发重复释放。
    book.ReleaseAll();
    EXPECT_EQ(CountingNodeAllocator::state.release_count, 2U);
    EXPECT_EQ(CountingNodeAllocator::state.double_release_count, 0U);
    EXPECT_EQ(CountingNodeAllocator::state.unknown_release_count, 0U);

    // 清空后订单簿应可继续复用原有订单号。
    ASSERT_TRUE(book.Process(
        MakeNewOrder(1, trading::Side::kBuy, trading::OrderType::kLimit, 101, 5),
        events));
    ASSERT_TRUE(book.Process(
        MakeNewOrder(2, trading::Side::kSell, trading::OrderType::kLimit, 102, 8),
        events));
    EXPECT_EQ(book.ActiveOrderCount(), 2U);
    EXPECT_EQ(book.BestBid(), 101);
    EXPECT_EQ(book.BestAsk(), 102);
  }

  EXPECT_EQ(CountingNodeAllocator::state.acquire_count, 4U);
  EXPECT_EQ(CountingNodeAllocator::state.release_count, 4U);
  EXPECT_EQ(CountingNodeAllocator::state.double_release_count, 0U);
  EXPECT_EQ(CountingNodeAllocator::state.unknown_release_count, 0U);
  EXPECT_TRUE(CountingNodeAllocator::state.active_nodes.empty());
}

TEST(OrderBookTest, SparseOrderBookUsesExternalMemoryResourceAndFreesAll) {
  CountingMemoryResource resource;
  using SparseBook = matchcore::OrderBook<
      64, matchcore::OrderPool<matchcore::OrderNode, 64>,
      matchcore::PriceLevelLayout::kSparseOrdered>;
  {
    SparseBook book{1, 1, &resource};
    EventCollector events;
    ASSERT_TRUE(book.Process(
        MakeNewOrder(1, trading::Side::kBuy, trading::OrderType::kLimit, 98, 10),
        events));
    ASSERT_TRUE(book.Process(
        MakeNewOrder(2, trading::Side::kBuy, trading::OrderType::kLimit, 99, 10),
        events));
    ASSERT_TRUE(book.Process(
        MakeNewOrder(3, trading::Side::kSell, trading::OrderType::kLimit, 101, 10),
        events));
    ASSERT_TRUE(book.Process(
        MakeNewOrder(4, trading::Side::kSell, trading::OrderType::kLimit, 102, 10),
        events));

    EXPECT_GT(resource.alloc_count(), 0U);
    EXPECT_GT(resource.live_bytes(), 0U);

    ASSERT_TRUE(book.Process(MakeCancel(1), events));
    EXPECT_GT(resource.dealloc_count(), 0U);
    EXPECT_GT(resource.live_bytes(), 0U);

    // 其余挂单留待析构时释放，确认外部资源净分配归零。
    EXPECT_EQ(book.ActiveOrderCount(), 3U);
  }

  EXPECT_EQ(resource.alloc_count(), resource.dealloc_count());
  EXPECT_EQ(resource.bytes_allocated(), resource.bytes_deallocated());
  EXPECT_EQ(resource.live_bytes(), 0U);
}

TEST(OrderBookTest, ReleaseAllReturnsSparseLevelsToExternalMemoryResource) {
  CountingMemoryResource resource;
  using SparseBook = matchcore::OrderBook<
      64, matchcore::OrderPool<matchcore::OrderNode, 64>,
      matchcore::PriceLevelLayout::kSparseOrdered>;
  SparseBook book{1, 1, &resource};
  EventCollector events;
  ASSERT_TRUE(book.Process(
      MakeNewOrder(1, trading::Side::kBuy, trading::OrderType::kLimit, 100, 10),
      events));
  ASSERT_TRUE(book.Process(
      MakeNewOrder(2, trading::Side::kSell, trading::OrderType::kLimit, 105, 10),
      events));
  ASSERT_GT(resource.alloc_count(), 0U);
  ASSERT_GT(resource.live_bytes(), 0U);

  book.ReleaseAll();
  EXPECT_EQ(resource.alloc_count(), resource.dealloc_count());
  EXPECT_EQ(resource.live_bytes(), 0U);
}

}  // namespace
