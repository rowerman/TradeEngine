#include "omsledger/state/order_state.h"

#include <cstdint>
#include <type_traits>
#include <variant>

#include <gtest/gtest.h>

namespace {

constexpr int StateKind(const oms::OrderState& state) {
  return std::visit(
      oms::overloaded{
          [](const oms::StateCreated&) constexpr { return 1; },
          [](const oms::StateWorking&) constexpr { return 2; },
          [](const oms::StateFilled&) constexpr { return 3; },
          [](const oms::StateCanceled&) constexpr { return 4; },
          [](const oms::StateRejected&) constexpr { return 5; },
      },
      state);
}

static_assert(StateKind(oms::OrderState{oms::StateCreated{}}) == 1);
static_assert(StateKind(oms::OrderState{oms::StateWorking{}}) == 2);
static_assert(StateKind(oms::OrderState{oms::StateFilled{}}) == 3);
static_assert(StateKind(oms::OrderState{oms::StateCanceled{}}) == 4);
static_assert(StateKind(oms::OrderState{oms::StateRejected{}}) == 5);

static_assert(!oms::IsTerminal(oms::OrderState{oms::StateCreated{}}));
static_assert(!oms::IsTerminal(oms::OrderState{oms::StateWorking{}}));
static_assert(oms::IsTerminal(oms::OrderState{oms::StateFilled{}}));
static_assert(oms::IsTerminal(oms::OrderState{oms::StateCanceled{}}));
static_assert(oms::IsTerminal(oms::OrderState{oms::StateRejected{}}));

static_assert(std::is_trivially_copyable_v<oms::OrderState>);

}  // namespace

TEST(OrderStateTest, StoresWorkingFreezeAndFeeTerms) {
  const oms::StateWorking working{
      .leaves_qty = 700,
      .cum_qty = 300,
      .orig_freeze_price = 10'250,
      .frozen_cash = 7'175'000,
      .fee_terms =
          trading::OrderFeeTerms{
              .maker_fee_rate_ppm = 20,
              .taker_fee_rate_ppm = 50,
          },
  };

  EXPECT_EQ(working.leaves_qty, 700);
  EXPECT_EQ(working.cum_qty, 300);
  EXPECT_EQ(working.orig_freeze_price, 10'250);
  EXPECT_EQ(working.frozen_cash, 7'175'000);
  EXPECT_EQ(working.fee_terms.maker_fee_rate_ppm, 20U);
  EXPECT_EQ(working.fee_terms.taker_fee_rate_ppm, 50U);
}

TEST(OrderStateTest, IsTerminalMatchesLifecycleMeaning) {
  const oms::OrderState created = oms::StateCreated{};
  const oms::OrderState working = oms::StateWorking{};
  const oms::OrderState filled = oms::StateFilled{};
  const oms::OrderState canceled = oms::StateCanceled{};
  const oms::OrderState rejected = oms::StateRejected{};

  EXPECT_FALSE(oms::IsTerminal(created));
  EXPECT_FALSE(oms::IsTerminal(working));
  EXPECT_TRUE(oms::IsTerminal(filled));
  EXPECT_TRUE(oms::IsTerminal(canceled));
  EXPECT_TRUE(oms::IsTerminal(rejected));
}

TEST(OrderStateTest, VariantIndexesFollowDeclaredLifecycleOrder) {
  EXPECT_EQ(oms::OrderState{oms::StateCreated{}}.index(), 0U);
  EXPECT_EQ(oms::OrderState{oms::StateWorking{}}.index(), 1U);
  EXPECT_EQ(oms::OrderState{oms::StateFilled{}}.index(), 2U);
  EXPECT_EQ(oms::OrderState{oms::StateCanceled{}}.index(), 3U);
  EXPECT_EQ(oms::OrderState{oms::StateRejected{}}.index(), 4U);
}
