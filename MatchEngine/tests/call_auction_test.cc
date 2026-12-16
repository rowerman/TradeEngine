#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#include "matchcore/auction/call_auction.h"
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

  void Clear() {
    events.clear();
    deltas.clear();
  }
};

trading::OrderCommand MakeLimitOrder(
    trading::OrderId order_id, trading::Side side,
    trading::Price price, trading::Qty qty,
    trading::SymbolId symbol_id = 1) {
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

template <typename Book>
void StageLimitOrder(
    Book& book,
    trading::OrderId order_id, trading::SeqNum seq_num,
    trading::Side side, trading::Price price, trading::Qty qty,
    EventCollector& events) {
  ASSERT_TRUE(book.StageCallAuctionOrder(
      MakeLimitOrder(order_id, side, price, qty), seq_num, events));
}

std::vector<trading::TradeEvent> Trades(
    const EventCollector& collector) {
  std::vector<trading::TradeEvent> trades;
  for (const auto& event : collector.events) {
    if (const auto* trade =
            std::get_if<trading::TradeEvent>(&event)) {
      trades.push_back(*trade);
    }
  }
  return trades;
}

TEST(CallAuctionTest, StagesLimitOrdersWithoutMatching) {
  matchcore::OrderBook<16> book{1};
  EventCollector events;
  StageLimitOrder(book, 1, 1, trading::Side::kSell, 100, 10, events);
  StageLimitOrder(book, 2, 2, trading::Side::kBuy, 110, 20, events);

  EXPECT_TRUE(Trades(events).empty());
  EXPECT_EQ(book.ActiveOrderCount(), 2U);
  EXPECT_EQ(book.BestBid(), 110);
  EXPECT_EQ(book.BestAsk(), 100);

  events.Clear();
  auto market = MakeLimitOrder(
      3, trading::Side::kBuy, 0, 5);
  market.order_type = trading::OrderType::kMarket;
  EXPECT_FALSE(book.StageCallAuctionOrder(market, 3, events));
  EXPECT_EQ(book.ActiveOrderCount(), 2U);
}

TEST(CallAuctionTest, ReturnsNoPriceForEmptyUncrossedOrSingleSidedBooks) {
  {
    matchcore::OrderBook<16> book{1};
    EventCollector events;
    EXPECT_EQ(matchcore::ComputeEquilibriumPrice(book, 100),
              std::nullopt);
    const auto result =
        matchcore::ExecuteCallAuction(book, 100, events);
    EXPECT_EQ(result.equilibrium_price, std::nullopt);
    EXPECT_EQ(result.executed_qty, 0);
    EXPECT_TRUE(events.events.empty());
  }
  {
    matchcore::OrderBook<16> book{1};
    EventCollector events;
    StageLimitOrder(
        book, 1, 1, trading::Side::kBuy, 100, 10, events);
    EXPECT_EQ(matchcore::ComputeEquilibriumPrice(book, 100),
              std::nullopt);
  }
  {
    matchcore::OrderBook<16> book{1};
    EventCollector events;
    StageLimitOrder(
        book, 1, 1, trading::Side::kBuy, 100, 10, events);
    StageLimitOrder(
        book, 2, 2, trading::Side::kSell, 101, 10, events);
    EXPECT_EQ(matchcore::ComputeEquilibriumPrice(book, 100),
              std::nullopt);
    events.Clear();
    const auto result =
        matchcore::ExecuteCallAuction(book, 100, events);
    EXPECT_EQ(result.equilibrium_price, std::nullopt);
    EXPECT_EQ(result.executed_qty, 0);
    EXPECT_TRUE(events.events.empty());
    EXPECT_TRUE(events.deltas.empty());
  }
}

TEST(CallAuctionTest, SelectsMaximumVolumePrice) {
  matchcore::OrderBook<16> book{1};
  EventCollector events;
  StageLimitOrder(book, 1, 1, trading::Side::kSell, 105, 50, events);
  StageLimitOrder(book, 2, 2, trading::Side::kSell, 109, 60, events);
  StageLimitOrder(book, 3, 3, trading::Side::kBuy, 110, 100, events);
  StageLimitOrder(book, 4, 4, trading::Side::kBuy, 109, 20, events);

  EXPECT_EQ(matchcore::ComputeEquilibriumPrice(book, 108), 109);
}

TEST(CallAuctionTest, UsesMinimumImbalanceForEqualExecutableVolumes) {
  matchcore::OrderBook<16> book{1};
  EventCollector events;
  StageLimitOrder(
      book, 1, 1, trading::Side::kBuy, 120, 120, events);
  StageLimitOrder(
      book, 2, 2, trading::Side::kBuy, 100, 30, events);
  StageLimitOrder(
      book, 3, 3, trading::Side::kSell, 100, 100, events);

  EXPECT_EQ(matchcore::ComputeEquilibriumPrice(book, 100), 120);
}

TEST(CallAuctionTest, UsesReferencePriceThenLowerPriceAsTieBreaks) {
  for (const auto& [reference, expected] :
       std::vector<std::pair<trading::Price, trading::Price>>{
           {102, 100},
           {108, 110},
           {105, 100},
       }) {
    matchcore::OrderBook<16> book{1};
    EventCollector events;
    StageLimitOrder(
        book, 1, 1, trading::Side::kBuy, 110, 100, events);
    StageLimitOrder(
        book, 2, 2, trading::Side::kBuy, 100, 50, events);
    StageLimitOrder(
        book, 3, 3, trading::Side::kSell, 100, 100, events);
    StageLimitOrder(
        book, 4, 4, trading::Side::kSell, 110, 50, events);

    EXPECT_EQ(
        matchcore::ComputeEquilibriumPrice(book, reference),
        expected)
        << "reference=" << reference;
  }
}

TEST(CallAuctionTest, ExecutesByPriceTimePriorityAtOnePrice) {
  matchcore::OrderBook<32> book{1, 77};
  EventCollector events;
  StageLimitOrder(
      book, 2, 2, trading::Side::kBuy, 110, 40, events);
  StageLimitOrder(
      book, 3, 4, trading::Side::kBuy, 110, 30, events);
  StageLimitOrder(
      book, 4, 6, trading::Side::kBuy, 105, 50, events);
  StageLimitOrder(
      book, 6, 1, trading::Side::kSell, 100, 50, events);
  StageLimitOrder(
      book, 7, 3, trading::Side::kSell, 105, 30, events);
  StageLimitOrder(
      book, 8, 5, trading::Side::kSell, 105, 40, events);
  events.Clear();

  const auto result =
      matchcore::ExecuteCallAuction(book, 105, events, 999);

  ASSERT_EQ(result.equilibrium_price, 105);
  EXPECT_EQ(result.executed_qty, 120);
  const auto trades = Trades(events);
  ASSERT_EQ(trades.size(), 5U);
  EXPECT_EQ(events.deltas.size(), trades.size() * 2);
  EXPECT_EQ(events.deltas.front().side, trading::Side::kBuy);
  EXPECT_EQ(events.deltas.front().price, 110);
  EXPECT_EQ(events.deltas.front().new_total_qty, 30);
  EXPECT_EQ(events.deltas.front().new_order_count, 1U);
  EXPECT_EQ(events.deltas[1].side, trading::Side::kSell);
  EXPECT_EQ(events.deltas[1].price, 100);
  EXPECT_EQ(events.deltas[1].new_total_qty, 10);
  EXPECT_EQ(events.deltas.back().side, trading::Side::kSell);
  EXPECT_EQ(events.deltas.back().price, 105);
  EXPECT_EQ(events.deltas.back().new_total_qty, 0);
  EXPECT_EQ(events.deltas.back().new_order_count, 0U);

  std::map<trading::OrderId, trading::Qty> filled;
  trading::Qty total_executed = 0;
  trading::Price total_value = 0;
  const std::vector<std::pair<trading::OrderId, trading::Qty>>
      expected_buyer_fills{{2, 40}, {3, 10}, {3, 20}, {4, 10},
                           {4, 40}};
  const std::vector<std::pair<trading::OrderId, trading::Qty>>
      expected_seller_fills{{6, 40}, {6, 10}, {7, 20}, {7, 10},
                            {8, 40}};
  for (std::size_t index = 0; index < trades.size(); ++index) {
    const auto& trade = trades[index];
    EXPECT_EQ(trade.trade_id, 77U + index);
    EXPECT_EQ(trade.exec_price, 105);
    EXPECT_EQ(trade.timestamp_ns, 999U);
    EXPECT_GT(trade.exec_qty, 0);
    EXPECT_EQ(trade.BuyerOrderId(), expected_buyer_fills[index].first);
    EXPECT_EQ(trade.exec_qty, expected_buyer_fills[index].second);
    EXPECT_EQ(trade.SellerOrderId(), expected_seller_fills[index].first);
    EXPECT_EQ(trade.exec_qty, expected_seller_fills[index].second);
    total_executed += trade.exec_qty;
    total_value += trade.exec_qty * trade.exec_price;
    filled[trade.BuyerOrderId()] += trade.exec_qty;
    filled[trade.SellerOrderId()] += trade.exec_qty;
  }
  EXPECT_EQ(total_executed, 120);
  EXPECT_EQ(total_value, 12'600);
  EXPECT_EQ(filled[2], 40);
  EXPECT_EQ(filled[3], 30);
  EXPECT_EQ(filled[4], 50);
  EXPECT_EQ(filled[6], 50);
  EXPECT_EQ(filled[7], 30);
  EXPECT_EQ(filled[8], 40);
  EXPECT_EQ(book.ActiveOrderCount(), 0U);
  EXPECT_EQ(book.BestBid(), std::nullopt);
  EXPECT_EQ(book.BestAsk(), std::nullopt);
}

TEST(CallAuctionTest, KeepsPartialOrderForContinuousTrading) {
  matchcore::OrderBook<16> book{1};
  EventCollector events;
  StageLimitOrder(
      book, 1, 1, trading::Side::kSell, 105, 80, events);
  StageLimitOrder(
      book, 2, 2, trading::Side::kBuy, 110, 100, events);
  StageLimitOrder(
      book, 3, 3, trading::Side::kBuy, 100, 30, events);
  events.Clear();

  const auto result =
      matchcore::ExecuteCallAuction(book, 100, events);
  ASSERT_EQ(result.equilibrium_price, 105);
  EXPECT_EQ(result.executed_qty, 80);
  EXPECT_EQ(book.LevelQuantity(trading::Side::kBuy, 110), 20);
  EXPECT_EQ(book.OrderSequence(2), 2U);

  events.Clear();
  ASSERT_TRUE(book.Process(
      MakeLimitOrder(
          50, trading::Side::kSell, 108, 25),
      events));
  const auto trades = Trades(events);
  ASSERT_EQ(trades.size(), 1U);
  EXPECT_EQ(trades.front().exec_price, 110);
  EXPECT_EQ(trades.front().exec_qty, 20);
  EXPECT_EQ(trades.front().maker_order_id, 2U);
  EXPECT_EQ(book.BestAsk(), 108);
  EXPECT_EQ(book.LevelQuantity(trading::Side::kSell, 108), 5);
}

TEST(CallAuctionTest, PreservesPreAuctionSnapshotVersion) {
  matchcore::OrderBook<16> book{1};
  EventCollector events;
  StageLimitOrder(
      book, 1, 1, trading::Side::kBuy, 100, 10, events);
  book.BeginOrderSnapshot();
  StageLimitOrder(
      book, 2, 2, trading::Side::kSell, 90, 20, events);
  events.Clear();

  const auto result =
      matchcore::ExecuteCallAuction(book, 95, events);
  ASSERT_EQ(result.equilibrium_price, 90);
  EXPECT_EQ(result.executed_qty, 10);
  const auto trades = Trades(events);
  ASSERT_EQ(trades.size(), 1U);
  EXPECT_EQ(trades.front().aggressor_side, trading::Side::kSell);
  EXPECT_EQ(trades.front().maker_order_id, 1U);
  EXPECT_EQ(trades.front().taker_order_id, 2U);
  EXPECT_EQ(trades.front().maker_leaves_qty, 0);
  EXPECT_EQ(trades.front().taker_leaves_qty, 10);

  std::vector<matchcore::OrderSnapshot> snapshots;
  EXPECT_TRUE(book.AdvanceOrderSnapshot(8, snapshots));
  ASSERT_EQ(snapshots.size(), 1U);
  EXPECT_EQ(snapshots.front().order_id, 1U);
  EXPECT_EQ(snapshots.front().leaves_qty, 10);
  EXPECT_FALSE(book.ContainsOrder(1));
  EXPECT_EQ(book.LevelQuantity(trading::Side::kSell, 90), 10);
}

TEST(CallAuctionTest, SupportsSparseOrderedLevelLayout) {
  using SparseBook =
      matchcore::OrderBook<16, matchcore::OrderPool<matchcore::OrderNode, 16>,
                           matchcore::PriceLevelLayout::kSparseOrdered>;
  SparseBook book{1};
  EventCollector events;
  StageLimitOrder(
      book, 1, 1, trading::Side::kSell, 105, 50, events);
  StageLimitOrder(
      book, 2, 2, trading::Side::kBuy, 110, 60, events);
  events.Clear();

  const auto result =
      matchcore::ExecuteCallAuction(book, 105, events);
  ASSERT_EQ(result.equilibrium_price, 105);
  EXPECT_EQ(result.executed_qty, 50);
  EXPECT_EQ(book.LevelQuantity(trading::Side::kBuy, 110), 10);
  EXPECT_EQ(book.BestAsk(), std::nullopt);
}

}  // namespace
