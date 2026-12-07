#include <gtest/gtest.h>

#include "matchcore/book/price_level.h"

namespace {

matchcore::OrderNode MakeNode(trading::OrderId order_id,
                              trading::Qty leaves_qty) {
  matchcore::OrderNode node;
  node.order_id = order_id;
  node.leaves_qty = leaves_qty;
  return node;
}

TEST(PriceLevelTest, PushBackPreservesFifoAndAggregateTotals) {
  matchcore::PriceLevel level{.price = 123};
  auto first = MakeNode(1, 100);
  auto second = MakeNode(2, 200);
  auto third = MakeNode(3, 300);

  level.PushBack(&first);
  level.PushBack(&second);
  level.PushBack(&third);

  EXPECT_FALSE(level.Empty());
  EXPECT_EQ(level.head, &first);
  EXPECT_EQ(level.tail, &third);
  EXPECT_EQ(level.total_qty, 600);
  EXPECT_EQ(level.order_count, 3U);

  EXPECT_EQ(first.prev, nullptr);
  EXPECT_EQ(first.next, &second);
  EXPECT_EQ(second.prev, &first);
  EXPECT_EQ(second.next, &third);
  EXPECT_EQ(third.prev, &second);
  EXPECT_EQ(third.next, nullptr);
  EXPECT_EQ(first.level, &level);
  EXPECT_EQ(second.level, &level);
  EXPECT_EQ(third.level, &level);
}

TEST(PriceLevelTest, RemovesHeadAndUpdatesAggregates) {
  matchcore::PriceLevel level;
  auto first = MakeNode(1, 100);
  auto second = MakeNode(2, 200);
  auto third = MakeNode(3, 300);
  level.PushBack(&first);
  level.PushBack(&second);
  level.PushBack(&third);

  level.Remove(&first);

  EXPECT_EQ(level.head, &second);
  EXPECT_EQ(level.tail, &third);
  EXPECT_EQ(level.total_qty, 500);
  EXPECT_EQ(level.order_count, 2U);
  EXPECT_EQ(second.prev, nullptr);
  EXPECT_EQ(first.prev, nullptr);
  EXPECT_EQ(first.next, nullptr);
  EXPECT_EQ(first.level, nullptr);
}

TEST(PriceLevelTest, RemovesMiddleAndUpdatesAggregates) {
  matchcore::PriceLevel level;
  auto first = MakeNode(1, 100);
  auto second = MakeNode(2, 200);
  auto third = MakeNode(3, 300);
  level.PushBack(&first);
  level.PushBack(&second);
  level.PushBack(&third);

  level.Remove(&second);

  EXPECT_EQ(level.head, &first);
  EXPECT_EQ(level.tail, &third);
  EXPECT_EQ(level.total_qty, 400);
  EXPECT_EQ(level.order_count, 2U);
  EXPECT_EQ(first.next, &third);
  EXPECT_EQ(third.prev, &first);
  EXPECT_EQ(second.prev, nullptr);
  EXPECT_EQ(second.next, nullptr);
  EXPECT_EQ(second.level, nullptr);
}

TEST(PriceLevelTest, RemovesTailAndUpdatesAggregates) {
  matchcore::PriceLevel level;
  auto first = MakeNode(1, 100);
  auto second = MakeNode(2, 200);
  auto third = MakeNode(3, 300);
  level.PushBack(&first);
  level.PushBack(&second);
  level.PushBack(&third);

  level.Remove(&third);

  EXPECT_EQ(level.head, &first);
  EXPECT_EQ(level.tail, &second);
  EXPECT_EQ(level.total_qty, 300);
  EXPECT_EQ(level.order_count, 2U);
  EXPECT_EQ(second.next, nullptr);
  EXPECT_EQ(third.prev, nullptr);
  EXPECT_EQ(third.next, nullptr);
  EXPECT_EQ(third.level, nullptr);
}

TEST(PriceLevelTest, PopFrontDrainsQueueAndResetsEmptyState) {
  matchcore::PriceLevel level;
  auto first = MakeNode(1, 100);
  auto second = MakeNode(2, 200);
  level.PushBack(&first);
  level.PushBack(&second);

  EXPECT_EQ(level.PopFront(), &first);
  EXPECT_EQ(level.PopFront(), &second);
  EXPECT_EQ(level.PopFront(), nullptr);

  EXPECT_TRUE(level.Empty());
  EXPECT_EQ(level.head, nullptr);
  EXPECT_EQ(level.tail, nullptr);
  EXPECT_EQ(level.total_qty, 0);
  EXPECT_EQ(level.order_count, 0U);
}

}  // namespace
