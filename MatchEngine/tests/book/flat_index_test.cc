#include <array>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <gtest/gtest.h>

#include "matchcore/book/flat_order_index.h"
#include "matchcore/book/price_level_table.h"

namespace {

matchcore::OrderNode MakeNode(trading::OrderId order_id,
                              trading::Qty leaves_qty = 10) {
  return {
      .order_id = order_id,
      .account_id = 1000 + order_id,
      .price = 100,
      .leaves_qty = leaves_qty,
      .seq_num = order_id,
      .side = trading::Side::kBuy,
  };
}

TEST(FlatOrderIndexTest, ReusesDeletedEntriesAcrossLongCollisionChains) {
  matchcore::FlatOrderIndex<64> index;
  std::array<matchcore::OrderNode, 96> nodes{};
  for (std::size_t offset = 0; offset < 64; ++offset) {
    nodes[offset] = MakeNode(static_cast<trading::OrderId>(offset + 1));
    ASSERT_TRUE(index.emplace(nodes[offset].order_id, &nodes[offset]));
  }

  for (std::size_t offset = 0; offset < 64; offset += 2) {
    ASSERT_TRUE(index.erase(static_cast<trading::OrderId>(offset + 1)));
  }
  EXPECT_EQ(index.size(), 32U);
  for (std::size_t offset = 0; offset < 64; ++offset) {
    const bool expected = offset % 2 != 0;
    EXPECT_EQ(index.contains(static_cast<trading::OrderId>(offset + 1)),
              expected);
  }
  for (std::size_t offset = 64; offset < nodes.size(); ++offset) {
    nodes[offset] = MakeNode(static_cast<trading::OrderId>(offset + 1));
    ASSERT_TRUE(index.emplace(nodes[offset].order_id, &nodes[offset]));
  }
  EXPECT_EQ(index.size(), 64U);
}

TEST(FlatOrderIndexTest, PreservesSnapshotPointWhileOrdersMutateAndChange) {
  matchcore::FlatOrderIndex<32> index;
  std::array<matchcore::OrderNode, 8> nodes{};
  for (std::size_t offset = 0; offset < 5; ++offset) {
    nodes[offset] = MakeNode(static_cast<trading::OrderId>(offset + 1));
    ASSERT_TRUE(index.emplace(nodes[offset].order_id, &nodes[offset]));
  }

  index.BeginSnapshot();
  index.PreserveBeforeMutation(&nodes[0]);
  nodes[0].leaves_qty = 6;
  ASSERT_TRUE(index.erase(2));
  nodes[5] = MakeNode(6);
  ASSERT_TRUE(index.emplace(6, &nodes[5]));

  std::vector<matchcore::OrderSnapshot> snapshot;
  while (!index.AdvanceSnapshot(2, snapshot)) {
  }
  ASSERT_EQ(snapshot.size(), 5U);
  std::unordered_map<trading::OrderId, trading::Qty> quantities;
  for (const auto& order : snapshot) {
    quantities.emplace(order.order_id, order.leaves_qty);
  }
  EXPECT_EQ(quantities.size(), 5U);
  EXPECT_EQ(quantities.at(1), 10);
  EXPECT_EQ(quantities.at(2), 10);
  EXPECT_EQ(quantities.count(6), 0U);
}

TEST(FlatOrderIndexTest, CompletesEmptySnapshotWithoutSpuriousOrders) {
  matchcore::FlatOrderIndex<8> index;
  index.BeginSnapshot();
  std::vector<matchcore::OrderSnapshot> snapshot;
  EXPECT_TRUE(index.AdvanceSnapshot(8, snapshot));
  EXPECT_TRUE(snapshot.empty());
  EXPECT_FALSE(index.snapshot_active());
}

TEST(FlatOrderIndexTest, DoesNotRevisitOrderRemovedAfterExport) {
  matchcore::FlatOrderIndex<16> index;
  std::array<matchcore::OrderNode, 3> nodes{
      MakeNode(1), MakeNode(2), MakeNode(3)};
  ASSERT_TRUE(index.emplace(1, &nodes[0]));
  ASSERT_TRUE(index.emplace(2, &nodes[1]));
  index.BeginSnapshot();

  std::vector<matchcore::OrderSnapshot> snapshot;
  EXPECT_FALSE(index.AdvanceSnapshot(1, snapshot));
  ASSERT_EQ(snapshot.size(), 1U);
  ASSERT_TRUE(index.erase(snapshot.front().order_id));
  ASSERT_TRUE(index.emplace(3, &nodes[2]));

  EXPECT_TRUE(index.AdvanceSnapshot(16, snapshot));
  ASSERT_EQ(snapshot.size(), 2U);
  std::unordered_set<trading::OrderId> order_ids;
  for (const auto& order : snapshot) {
    order_ids.insert(order.order_id);
  }
  EXPECT_TRUE(order_ids.contains(1));
  EXPECT_TRUE(order_ids.contains(2));
  EXPECT_FALSE(order_ids.contains(3));
}

TEST(FlatOrderIndexTest, RetainsFullSnapshotWhileActiveCapacityChurns) {
  constexpr std::size_t kCapacity = 8;
  matchcore::FlatOrderIndex<kCapacity> index;
  std::array<matchcore::OrderNode, 24> nodes{};
  for (std::size_t offset = 0; offset < kCapacity; ++offset) {
    nodes[offset] = MakeNode(static_cast<trading::OrderId>(offset + 1));
    ASSERT_TRUE(index.emplace(nodes[offset].order_id, &nodes[offset]));
  }
  index.BeginSnapshot();

  for (std::size_t offset = 0; offset < kCapacity; ++offset) {
    ASSERT_TRUE(index.erase(static_cast<trading::OrderId>(offset + 1)));
    nodes[8 + offset] = MakeNode(
        static_cast<trading::OrderId>(101 + offset));
    ASSERT_TRUE(index.emplace(101 + offset, &nodes[8 + offset]));
  }
  for (std::size_t offset = 0; offset < kCapacity; ++offset) {
    ASSERT_TRUE(index.erase(
        static_cast<trading::OrderId>(101 + offset)));
    nodes[16 + offset] = MakeNode(
        static_cast<trading::OrderId>(201 + offset));
    ASSERT_TRUE(index.emplace(201 + offset, &nodes[16 + offset]));
  }

  std::vector<matchcore::OrderSnapshot> snapshot;
  EXPECT_TRUE(index.AdvanceSnapshot(32, snapshot));
  ASSERT_EQ(snapshot.size(), kCapacity);
  for (const auto& order : snapshot) {
    EXPECT_LE(order.order_id, kCapacity);
  }
}

TEST(PriceLevelTableTest, MaintainsBestPriceAndStableLevelAddresses) {
  matchcore::PriceLevelTable<5> levels;
  ASSERT_NE(levels.TryInsert(100), nullptr);
  ASSERT_NE(levels.TryInsert(102), nullptr);
  ASSERT_NE(levels.TryInsert(101), nullptr);
  ASSERT_NE(levels.TryInsert(99), nullptr);
  EXPECT_EQ(levels.size(), 4U);

  matchcore::PriceLevel* stable_level = levels.Find(100);
  ASSERT_NE(stable_level, nullptr);
  EXPECT_EQ(levels.Best().price, 102);

  ASSERT_NE(levels.TryInsert(103), nullptr);
  EXPECT_EQ(levels.TryInsert(98), nullptr);
  EXPECT_EQ(levels.Best().price, 103);
  EXPECT_EQ(levels.Find(100), stable_level);
  std::vector<trading::Price> prices;
  levels.ForEach(
      [&prices](trading::Price price, const matchcore::PriceLevel&) {
        prices.push_back(price);
      });
  EXPECT_EQ(prices,
            (std::vector<trading::Price>{103, 102, 101, 100, 99}));

  const std::array<trading::Price, 2> erased_prices{103, 102};
  for (const trading::Price price : erased_prices) {
    ASSERT_NE(levels.Find(price), nullptr);
    EXPECT_TRUE(levels.Erase(price));
  }
  EXPECT_EQ(levels.Best().price, 101);
}

}  // namespace
