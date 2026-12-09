#include "omsledger/state/state_machine.h"

#include <limits>
#include <variant>

#include <gtest/gtest.h>

namespace {

constexpr trading::OrderId kOrderId = 42;
constexpr trading::AccountId kAccountId = 11;
constexpr trading::SymbolId kSymbolId = 7;

oms::OrderMachineContext MakeContext(
    trading::Side side = trading::Side::kBuy) {
  oms::OrderMachineContext context;
  context.order_id = kOrderId;
  context.account_id = kAccountId;
  context.symbol_id = kSymbolId;
  context.side = side;
  context.orig_freeze_price = 10'000;
  context.frozen_cash = 1'005'000;
  context.fee_terms =
      trading::OrderFeeTerms{
          .maker_fee_rate_ppm = 20,
          .taker_fee_rate_ppm = 50,
      };
  return context;
}

trading::OrderAckEvent MakeAck(trading::Qty qty = 100) {
  trading::OrderAckEvent event;
  event.req_id = 1;
  event.order_id = kOrderId;
  event.account_id = kAccountId;
  event.symbol_id = kSymbolId;
  event.side = trading::Side::kBuy;
  event.price = 10'000;
  event.qty = qty;
  event.timestamp_ns = 1;
  return event;
}

trading::TradeEvent MakeTrade(trading::TradeId trade_id,
                              trading::Qty exec_qty,
                              trading::Qty leaves_qty,
                              trading::Price price = 10'000,
                              bool is_maker = false,
                              trading::Side order_side =
                                  trading::Side::kBuy) {
  trading::TradeEvent event;
  event.trade_id = trade_id;
  event.symbol_id = kSymbolId;
  event.exec_price = price;
  event.exec_qty = exec_qty;
  event.timestamp_ns = trade_id;
  if (is_maker) {
    event.aggressor_side =
        order_side == trading::Side::kBuy ? trading::Side::kSell
                                         : trading::Side::kBuy;
    event.maker_order_id = kOrderId;
    event.maker_account_id = kAccountId;
    event.maker_leaves_qty = leaves_qty;
    event.taker_order_id = 99;
    event.taker_account_id = 22;
    event.taker_leaves_qty = 50;
  } else {
    event.aggressor_side = order_side;
    event.taker_order_id = kOrderId;
    event.taker_account_id = kAccountId;
    event.taker_leaves_qty = leaves_qty;
    event.maker_order_id = 99;
    event.maker_account_id = 22;
    event.maker_leaves_qty = 50;
  }
  return event;
}

trading::OrderCanceledEvent MakeCancel(trading::Qty canceled_qty) {
  trading::OrderCanceledEvent event;
  event.req_id = 2;
  event.order_id = kOrderId;
  event.account_id = kAccountId;
  event.symbol_id = kSymbolId;
  event.side = trading::Side::kBuy;
  event.canceled_qty = canceled_qty;
  event.timestamp_ns = 2;
  return event;
}

trading::OrderRejectedEvent MakeReject(
    trading::CmdType cmd_type,
    trading::RejectReason reason =
        trading::RejectReason::kInvalidOrder) {
  trading::OrderRejectedEvent event;
  event.req_id = 3;
  event.order_id = kOrderId;
  event.account_id = kAccountId;
  event.symbol_id = kSymbolId;
  event.side = trading::Side::kBuy;
  event.reason = reason;
  event.cmd_type = cmd_type;
  event.price = 10'000;
  event.qty = 100;
  event.timestamp_ns = 3;
  return event;
}

TEST(OrderStateMachineTest, AcknowledgesCreatedOrder) {
  oms::OrderStateMachine machine(MakeContext(), oms::StateCreated{});

  EXPECT_EQ(machine.Apply(MakeAck()), oms::EventApplyResult::kApplied);

  const auto* working = std::get_if<oms::StateWorking>(&machine.state());
  ASSERT_NE(working, nullptr);
  EXPECT_EQ(working->leaves_qty, 100);
  EXPECT_EQ(working->cum_qty, 0);
  EXPECT_EQ(working->orig_freeze_price, 10'000);
  EXPECT_EQ(working->frozen_cash, 1'005'000);
  EXPECT_EQ(working->fee_terms.maker_fee_rate_ppm, 20U);
}

TEST(OrderStateMachineTest, PartialFillThenCancelUsesRemainingQuantity) {
  oms::OrderStateMachine machine(MakeContext(), oms::StateCreated{});
  ASSERT_EQ(machine.Apply(MakeAck()), oms::EventApplyResult::kApplied);
  ASSERT_EQ(machine.Apply(MakeTrade(1, 30, 70)),
            oms::EventApplyResult::kApplied);

  EXPECT_EQ(machine.Apply(MakeCancel(70)),
            oms::EventApplyResult::kApplied);

  const auto* canceled =
      std::get_if<oms::StateCanceled>(&machine.state());
  ASSERT_NE(canceled, nullptr);
  EXPECT_EQ(canceled->filled_qty, 30);
  EXPECT_EQ(canceled->canceled_qty, 70);
}

TEST(OrderStateMachineTest, IgnoresLateCancelAfterFullFill) {
  oms::OrderStateMachine machine(MakeContext(), oms::StateCreated{});
  ASSERT_EQ(machine.Apply(MakeAck()), oms::EventApplyResult::kApplied);
  ASSERT_EQ(machine.Apply(MakeTrade(1, 100, 0)),
            oms::EventApplyResult::kApplied);

  EXPECT_EQ(machine.Apply(MakeCancel(100)),
            oms::EventApplyResult::kIgnored);
  EXPECT_TRUE(std::holds_alternative<oms::StateFilled>(machine.state()));
}

TEST(OrderStateMachineTest, IgnoresLateAckTradeAndRejectAfterFullFill) {
  oms::OrderStateMachine machine(MakeContext(), oms::StateCreated{});
  ASSERT_EQ(machine.Apply(MakeAck()), oms::EventApplyResult::kApplied);
  ASSERT_EQ(machine.Apply(MakeTrade(1, 100, 0)),
            oms::EventApplyResult::kApplied);

  EXPECT_EQ(machine.Apply(MakeAck()), oms::EventApplyResult::kIgnored);
  EXPECT_EQ(machine.Apply(MakeTrade(2, 10, 0)),
            oms::EventApplyResult::kIgnored);
  EXPECT_EQ(machine.Apply(
                MakeReject(trading::CmdType::kNewOrder,
                           trading::RejectReason::kRateLimited)),
            oms::EventApplyResult::kIgnored);
  EXPECT_TRUE(std::holds_alternative<oms::StateFilled>(machine.state()));
}

TEST(OrderStateMachineTest, DuplicateTradeIdDoesNotAccumulateTwice) {
  oms::OrderStateMachine machine(MakeContext(), oms::StateCreated{});
  ASSERT_EQ(machine.Apply(MakeAck()), oms::EventApplyResult::kApplied);
  const trading::TradeEvent trade = MakeTrade(9, 30, 70);
  ASSERT_EQ(machine.Apply(trade), oms::EventApplyResult::kApplied);

  EXPECT_EQ(machine.Apply(trade), oms::EventApplyResult::kDuplicate);
  EXPECT_TRUE(machine.HasProcessedTrade(9));

  const auto* working = std::get_if<oms::StateWorking>(&machine.state());
  ASSERT_NE(working, nullptr);
  EXPECT_EQ(working->cum_qty, 30);
  EXPECT_EQ(working->leaves_qty, 70);
}

TEST(OrderStateMachineTest, ComputesVolumeWeightedFillPrice) {
  oms::OrderStateMachine machine(MakeContext(), oms::StateCreated{});
  ASSERT_EQ(machine.Apply(MakeAck()), oms::EventApplyResult::kApplied);
  ASSERT_EQ(machine.Apply(MakeTrade(1, 30, 70, 10'000)),
            oms::EventApplyResult::kApplied);
  ASSERT_EQ(machine.Apply(MakeTrade(2, 70, 0, 9'000)),
            oms::EventApplyResult::kApplied);

  const auto* filled = std::get_if<oms::StateFilled>(&machine.state());
  ASSERT_NE(filled, nullptr);
  EXPECT_EQ(filled->filled_qty, 100);
  EXPECT_EQ(filled->avg_price, 9'300);
}

TEST(OrderStateMachineTest, RejectsNonContinuousTradeUpdate) {
  oms::OrderStateMachine machine(MakeContext(), oms::StateCreated{});
  ASSERT_EQ(machine.Apply(MakeAck()), oms::EventApplyResult::kApplied);

  EXPECT_EQ(machine.Apply(MakeTrade(1, 30, 60)),
            oms::EventApplyResult::kInvalidEvent);
  const auto* working = std::get_if<oms::StateWorking>(&machine.state());
  ASSERT_NE(working, nullptr);
  EXPECT_EQ(working->cum_qty, 0);
  EXPECT_EQ(working->leaves_qty, 100);
}

TEST(OrderStateMachineTest, IgnoresOutOfOrderOlderTrade) {
  oms::OrderStateMachine machine(MakeContext(), oms::StateCreated{});
  ASSERT_EQ(machine.Apply(MakeAck()), oms::EventApplyResult::kApplied);
  ASSERT_EQ(machine.Apply(MakeTrade(2, 30, 70)),
            oms::EventApplyResult::kApplied);

  EXPECT_EQ(machine.Apply(MakeTrade(1, 10, 80)),
            oms::EventApplyResult::kIgnored);
  const auto* working = std::get_if<oms::StateWorking>(&machine.state());
  ASSERT_NE(working, nullptr);
  EXPECT_EQ(working->cum_qty, 30);
  EXPECT_EQ(working->leaves_qty, 70);
}

TEST(OrderStateMachineTest, RejectsEventForAnotherAccount) {
  oms::OrderStateMachine machine(MakeContext(), oms::StateCreated{});
  ASSERT_EQ(machine.Apply(MakeAck()), oms::EventApplyResult::kApplied);
  trading::TradeEvent trade = MakeTrade(1, 10, 90);
  trade.taker_account_id = 999;

  EXPECT_EQ(machine.Apply(trade),
            oms::EventApplyResult::kInvalidEvent);
  EXPECT_TRUE(std::holds_alternative<oms::StateWorking>(machine.state()));
}

TEST(OrderStateMachineTest, RejectsNotionalOverflowWithoutMutation) {
  oms::OrderMachineContext context = MakeContext();
  oms::OrderStateMachine machine(
      context,
      oms::StateWorking{
          .leaves_qty = 100,
          .cum_qty = 0,
          .orig_freeze_price = 10'000,
          .frozen_cash = 1'005'000,
          .fee_terms = context.fee_terms,
      });
  trading::TradeEvent trade = MakeTrade(
      1, 2, 98, std::numeric_limits<trading::Price>::max());

  EXPECT_EQ(machine.Apply(trade),
            oms::EventApplyResult::kInvalidEvent);
  const auto* working = std::get_if<oms::StateWorking>(&machine.state());
  ASSERT_NE(working, nullptr);
  EXPECT_EQ(working->cum_qty, 0);
  EXPECT_EQ(working->leaves_qty, 100);
}

TEST(OrderStateMachineTest, NewOrderRejectMovesToRejected) {
  oms::OrderStateMachine machine(MakeContext(), oms::StateCreated{});

  EXPECT_EQ(machine.Apply(
                MakeReject(trading::CmdType::kNewOrder,
                           trading::RejectReason::kPriceOutsideLimit)),
            oms::EventApplyResult::kApplied);

  const auto* rejected =
      std::get_if<oms::StateRejected>(&machine.state());
  ASSERT_NE(rejected, nullptr);
  EXPECT_EQ(rejected->reject_reason,
            trading::RejectReason::kPriceOutsideLimit);
}

TEST(OrderStateMachineTest, CancelRejectLeavesOrderWorking) {
  oms::OrderStateMachine machine(MakeContext(), oms::StateCreated{});
  ASSERT_EQ(machine.Apply(MakeAck()), oms::EventApplyResult::kApplied);

  EXPECT_EQ(machine.Apply(
                MakeReject(trading::CmdType::kCancelOrder,
                           trading::RejectReason::kInvalidOrder)),
            oms::EventApplyResult::kIgnored);
  EXPECT_TRUE(std::holds_alternative<oms::StateWorking>(machine.state()));
}

TEST(OrderStateMachineTest, DuplicateAckDoesNotResetFilledQuantity) {
  oms::OrderStateMachine machine(MakeContext(), oms::StateCreated{});
  ASSERT_EQ(machine.Apply(MakeAck()), oms::EventApplyResult::kApplied);
  ASSERT_EQ(machine.Apply(MakeTrade(1, 30, 70)),
            oms::EventApplyResult::kApplied);

  EXPECT_EQ(machine.Apply(MakeAck()),
            oms::EventApplyResult::kDuplicate);
  const auto* working = std::get_if<oms::StateWorking>(&machine.state());
  ASSERT_NE(working, nullptr);
  EXPECT_EQ(working->cum_qty, 30);
  EXPECT_EQ(working->leaves_qty, 70);
}

TEST(OrderStateMachineTest, AcceptsMakerFillForSellOrder) {
  oms::OrderStateMachine machine(MakeContext(trading::Side::kSell),
                                 oms::StateCreated{});
  trading::OrderAckEvent ack = MakeAck();
  ack.side = trading::Side::kSell;
  ASSERT_EQ(machine.Apply(ack), oms::EventApplyResult::kApplied);

  EXPECT_EQ(machine.Apply(
                MakeTrade(1, 40, 60, 10'000, true,
                          trading::Side::kSell)),
            oms::EventApplyResult::kApplied);
  const auto* working = std::get_if<oms::StateWorking>(&machine.state());
  ASSERT_NE(working, nullptr);
  EXPECT_EQ(working->cum_qty, 40);
  EXPECT_EQ(working->leaves_qty, 60);
}

}  // namespace
