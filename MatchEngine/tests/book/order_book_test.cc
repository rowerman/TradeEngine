#include <cstdint>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#include "matchcore/book/order_book.h"

namespace {

struct EventCollector {
  std::vector<trading::MatchEvent> events;

  void OnMatchEvent(const trading::MatchEvent& event) {
    events.push_back(event);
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

}  // namespace
