#include "trading_common/types.h"

#include <gtest/gtest.h>

#include <type_traits>

namespace {

static_assert(std::is_same_v<trading::Price, std::int64_t>);
static_assert(std::is_same_v<trading::Qty, std::int64_t>);
static_assert(std::is_same_v<trading::OrderId, std::uint64_t>);
static_assert(std::is_same_v<trading::TradeId, std::uint64_t>);

TEST(TypesTest, LocksPublicIdentifierWidths) {
  EXPECT_EQ(sizeof(trading::AccountId), 8U);
  EXPECT_EQ(sizeof(trading::SymbolId), 4U);
  EXPECT_EQ(sizeof(trading::SeqNum), 8U);
}

TEST(TypesTest, LocksWireEnumValues) {
  EXPECT_EQ(static_cast<std::uint8_t>(trading::Side::kBuy), 0U);
  EXPECT_EQ(static_cast<std::uint8_t>(trading::Side::kSell), 1U);
  EXPECT_EQ(static_cast<std::uint8_t>(trading::OrderType::kLimit), 0U);
  EXPECT_EQ(static_cast<std::uint8_t>(trading::OrderType::kMarket), 1U);
  EXPECT_EQ(static_cast<std::uint8_t>(trading::OrderType::kIOC), 2U);
  EXPECT_EQ(static_cast<std::uint8_t>(trading::OrderType::kFOK), 3U);
  EXPECT_EQ(static_cast<std::uint8_t>(trading::CmdType::kNewOrder), 0U);
  EXPECT_EQ(static_cast<std::uint8_t>(trading::CmdType::kCancelOrder), 1U);
  EXPECT_EQ(static_cast<std::uint8_t>(
                trading::SessionPhase::kPreOpen),
            0U);
  EXPECT_EQ(static_cast<std::uint8_t>(
                trading::SessionPhase::kOpeningAuction),
            1U);
  EXPECT_EQ(static_cast<std::uint8_t>(
                trading::SessionPhase::kContinuous),
            2U);
  EXPECT_EQ(static_cast<std::uint8_t>(trading::SessionPhase::kBreak),
            3U);
  EXPECT_EQ(static_cast<std::uint8_t>(
                trading::SessionPhase::kClosingAuction),
            4U);
  EXPECT_EQ(static_cast<std::uint8_t>(trading::SessionPhase::kClosed),
            5U);
}

}  // namespace
