#include <gtest/gtest.h>

#include <type_traits>

#include <trading_common/events.h>
#include <trading_common/fixed_point.h>

namespace {

TEST(RiskGateSmokeTest, TradingCommonContractsAreAvailable) {
  static_assert(
      std::is_trivially_copyable_v<trading::OrderCommand>);
  static_assert(
      std::is_trivially_copyable_v<trading::RiskDecision>);

  trading::OrderCommand command{};
  command.cmd_type = trading::CmdType::kNewOrder;
  command.symbol_id = 1;
  command.qty = 100;

  const trading::RiskDecision decision{};

  EXPECT_EQ(command.cmd_type, trading::CmdType::kNewOrder);
  EXPECT_EQ(command.symbol_id, 1U);
  EXPECT_EQ(command.qty, 100);
  EXPECT_FALSE(decision.approved);
  EXPECT_EQ(trading::ToFixedPrice(10.5), 105'000);
}

}  // namespace
