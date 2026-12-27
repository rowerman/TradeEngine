#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "gateway/protocol/order_wire.h"
#include "mm/quote_manager.h"
#include "mm/transport.h"
#include "trading_common/types.h"

namespace {

using gateway::wire::CancelOrderMessage;
using gateway::wire::ExecReportMessage;
using gateway::wire::ExecType;
using gateway::wire::NewOrderMessage;
using gateway::wire::RejectMessage;
using trading::CmdType;
using trading::Price;
using trading::Qty;
using trading::Side;
using trading::SymbolId;

constexpr SymbolId kSymbol = 7;
constexpr SymbolId kOtherSymbol = 8;
constexpr std::uint64_t kAccount = 42;

using SlotState = mm::QuoteSlotState;

class StubTransport final : public mm::IStrategyTransport {
 public:
  bool SendLogon(const gateway::wire::LogonMessage&) override { return true; }
  bool SendHeartbeat(const gateway::wire::HeartbeatMessage&) override {
    return true;
  }
  bool SendTestRequest(const gateway::wire::TestRequestMessage&) override {
    return true;
  }
  bool SendResendRequest(
      const gateway::wire::ResendRequestMessage&) override {
    return true;
  }
  bool SendNewOrder(const NewOrderMessage& message) override {
    new_orders.push_back(message);
    return accept_new_orders;
  }
  bool SendCancelOrder(const CancelOrderMessage& message) override {
    cancel_orders.push_back(message);
    return accept_cancel_orders;
  }
  std::size_t Poll(std::size_t) override { return 0; }
  bool IsConnected() const noexcept override { return true; }

  std::vector<NewOrderMessage> new_orders;
  std::vector<CancelOrderMessage> cancel_orders;
  bool accept_new_orders{true};
  bool accept_cancel_orders{true};
};

mm::QuoteTarget BidTarget(Price price, Qty qty) {
  mm::QuoteTarget target;
  target.bid_price = price;
  target.bid_qty = qty;
  return target;
}

mm::QuoteTarget AskTarget(Price price, Qty qty) {
  mm::QuoteTarget target;
  target.ask_price = price;
  target.ask_qty = qty;
  return target;
}

mm::QuoteTarget BothTargets(Price bid_price, Qty bid_qty, Price ask_price,
                            Qty ask_qty) {
  mm::QuoteTarget target;
  target.bid_price = bid_price;
  target.bid_qty = bid_qty;
  target.ask_price = ask_price;
  target.ask_qty = ask_qty;
  return target;
}

ExecReportMessage MakeExec(ExecType type, Side side, std::uint64_t order_id,
                           std::uint64_t request_id, Price price, Qty qty,
                           Qty leaves_qty, std::uint64_t timestamp_ns,
                           SymbolId symbol_id) {
  return ExecReportMessage{
      .order_id = order_id,
      .request_id = request_id,
      .trade_id = 0,
      .timestamp_ns = timestamp_ns,
      .account_id = kAccount,
      .price = price,
      .qty = qty,
      .exec_price = price,
      .exec_qty = qty - leaves_qty,
      .leaves_qty = leaves_qty,
      .symbol_id = symbol_id,
      .side = side,
      .order_type = trading::OrderType::kLimit,
      .exec_type = type,
  };
}

ExecReportMessage MakeAck(Side side, std::uint64_t order_id,
                          std::uint64_t request_id, Price price, Qty qty,
                          Qty leaves_qty, std::uint64_t timestamp_ns = 0,
                          SymbolId symbol_id = kSymbol) {
  return MakeExec(ExecType::kAck, side, order_id, request_id, price, qty,
                  leaves_qty, timestamp_ns, symbol_id);
}

ExecReportMessage MakeFill(Side side, std::uint64_t order_id,
                           std::uint64_t request_id, Price price, Qty qty,
                           Qty leaves_qty, std::uint64_t timestamp_ns = 0,
                           SymbolId symbol_id = kSymbol) {
  return MakeExec(ExecType::kFill, side, order_id, request_id, price, qty,
                  leaves_qty, timestamp_ns, symbol_id);
}

ExecReportMessage MakeCanceled(Side side, std::uint64_t order_id,
                               std::uint64_t request_id, Price price, Qty qty,
                               std::uint64_t timestamp_ns = 0,
                               SymbolId symbol_id = kSymbol) {
  return MakeExec(ExecType::kCanceled, side, order_id, request_id, price, qty,
                  0, timestamp_ns, symbol_id);
}

RejectMessage MakeReject(CmdType cmd_type, Side side,
                         std::uint64_t request_id, std::uint64_t order_id,
                         Price price = 0, Qty qty = 0,
                         SymbolId symbol_id = kSymbol) {
  return RejectMessage{
      .request_id = request_id,
      .order_id = order_id,
      .timestamp_ns = 0,
      .price = price,
      .qty = qty,
      .symbol_id = symbol_id,
      .side = side,
      .cmd_type = cmd_type,
      .reason = trading::RejectReason::kNone,
  };
}

class QuoteManagerTest : public ::testing::Test {
 protected:
  QuoteManagerTest()
      : manager_(mm::QuoteManagerConfig{kSymbol, kAccount}, transport_) {}

  std::uint64_t QuoteAndAck(Side side, Price price, Qty qty,
                            std::uint64_t order_id, std::uint64_t now = 10) {
    const mm::QuoteTarget target =
        side == Side::kBuy ? BidTarget(price, qty) : AskTarget(price, qty);
    const std::size_t before = transport_.new_orders.size();
    const mm::QuoteUpdateResult result = manager_.UpdateQuotes(target, now);
    EXPECT_TRUE(side == Side::kBuy ? result.sent_bid_new
                                   : result.sent_ask_new);
    if (transport_.new_orders.size() != before + 1) {
      return 0;
    }
    const NewOrderMessage& order = transport_.new_orders.back();
    EXPECT_EQ(order.side, side);
    EXPECT_EQ(order.price, price);
    EXPECT_EQ(order.qty, qty);
    EXPECT_TRUE(manager_.OnExecReport(
        MakeAck(side, order_id, order.request_id, price, qty, qty, now), now));
    EXPECT_EQ(manager_.slot(side).state, SlotState::kLive);
    return order.request_id;
  }

  StubTransport transport_;
  mm::QuoteManager manager_;
};

TEST_F(QuoteManagerTest, FullLifecycle) {
  mm::QuoteUpdateResult result =
      manager_.UpdateQuotes(BothTargets(9990, 10, 10010, 20), 100);
  EXPECT_TRUE(result.sent_bid_new);
  EXPECT_TRUE(result.sent_ask_new);
  EXPECT_FALSE(result.sent_bid_cancel);
  EXPECT_FALSE(result.sent_ask_cancel);
  EXPECT_FALSE(result.blocked_self_trade_bid);
  EXPECT_FALSE(result.blocked_self_trade_ask);
  ASSERT_EQ(transport_.new_orders.size(), 2U);

  const NewOrderMessage& bid_order = transport_.new_orders[0];
  EXPECT_EQ(bid_order.request_id, 1U);
  EXPECT_EQ(bid_order.account_id, kAccount);
  EXPECT_EQ(bid_order.symbol_id, kSymbol);
  EXPECT_EQ(bid_order.side, Side::kBuy);
  EXPECT_EQ(bid_order.price, 9990);
  EXPECT_EQ(bid_order.qty, 10);
  EXPECT_EQ(bid_order.timestamp_ns, 100U);
  EXPECT_EQ(bid_order.order_type, trading::OrderType::kLimit);
  EXPECT_EQ(bid_order.client_order_id,
            mm::QuoteManager::MakeClientOrderId(1));
  const NewOrderMessage& ask_order = transport_.new_orders[1];
  EXPECT_EQ(ask_order.request_id, 2U);
  EXPECT_EQ(ask_order.side, Side::kSell);
  EXPECT_EQ(ask_order.price, 10010);
  EXPECT_EQ(ask_order.qty, 20);
  EXPECT_EQ(ask_order.timestamp_ns, 100U);
  EXPECT_EQ(ask_order.client_order_id,
            mm::QuoteManager::MakeClientOrderId(2));

  const mm::QuoteSlotSnapshot& bid_slot = manager_.slot(Side::kBuy);
  EXPECT_EQ(bid_slot.state, SlotState::kPendingNew);
  EXPECT_TRUE(bid_slot.IsNonTerminal());
  EXPECT_EQ(bid_slot.request_id, 1U);
  EXPECT_EQ(bid_slot.order_id, 0U);
  EXPECT_EQ(bid_slot.cancel_request_id, 0U);
  EXPECT_EQ(bid_slot.price, 9990);
  EXPECT_EQ(bid_slot.qty, 10);
  EXPECT_EQ(bid_slot.leaves_qty, 10);
  EXPECT_FALSE(bid_slot.cancel_requested);
  EXPECT_EQ(bid_slot.timestamp_ns, 100U);
  EXPECT_EQ(manager_.slot(Side::kSell).state, SlotState::kPendingNew);
  EXPECT_EQ(manager_.slot(Side::kSell).request_id, 2U);
  EXPECT_EQ(manager_.slot(Side::kSell).leaves_qty, 20);
  EXPECT_EQ(manager_.non_terminal_qty(Side::kBuy), 10);
  EXPECT_EQ(manager_.non_terminal_qty(Side::kSell), 20);
  EXPECT_EQ(manager_.non_terminal_price(Side::kBuy), std::optional<Price>(9990));
  EXPECT_EQ(manager_.non_terminal_price(Side::kSell),
            std::optional<Price>(10010));

  EXPECT_TRUE(manager_.OnExecReport(
      MakeAck(Side::kBuy, 101, 1, 9990, 10, 10, 150), 150));
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kLive);
  EXPECT_EQ(manager_.slot(Side::kBuy).order_id, 101U);
  EXPECT_EQ(manager_.slot(Side::kBuy).timestamp_ns, 150U);
  EXPECT_TRUE(manager_.OnExecReport(
      MakeAck(Side::kSell, 102, 2, 10010, 20, 20, 151), 151));
  EXPECT_EQ(manager_.slot(Side::kSell).state, SlotState::kLive);
  EXPECT_EQ(manager_.slot(Side::kSell).order_id, 102U);

  // Matching target is a no-op.
  result = manager_.UpdateQuotes(BothTargets(9990, 10, 10010, 20), 160);
  EXPECT_FALSE(result.sent_bid_new);
  EXPECT_FALSE(result.sent_bid_cancel);
  EXPECT_FALSE(result.sent_ask_new);
  EXPECT_FALSE(result.sent_ask_cancel);
  EXPECT_EQ(transport_.new_orders.size(), 2U);
  EXPECT_TRUE(transport_.cancel_orders.empty());

  // Change bid only: cancel bid, ask untouched.
  result = manager_.UpdateQuotes(BothTargets(9995, 10, 10010, 20), 200);
  EXPECT_FALSE(result.sent_bid_new);
  EXPECT_TRUE(result.sent_bid_cancel);
  EXPECT_FALSE(result.sent_ask_new);
  EXPECT_FALSE(result.sent_ask_cancel);
  ASSERT_EQ(transport_.cancel_orders.size(), 1U);
  EXPECT_EQ(transport_.cancel_orders[0].request_id, 3U);
  EXPECT_EQ(transport_.cancel_orders[0].order_id, 101U);
  EXPECT_EQ(transport_.cancel_orders[0].symbol_id, kSymbol);
  EXPECT_EQ(transport_.cancel_orders[0].timestamp_ns, 200U);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingCancel);
  EXPECT_EQ(manager_.slot(Side::kBuy).cancel_request_id, 3U);
  EXPECT_EQ(manager_.slot(Side::kBuy).order_id, 101U);
  EXPECT_EQ(manager_.slot(Side::kSell).state, SlotState::kLive);

  // Further target changes while kPendingCancel emit nothing.
  result = manager_.UpdateQuotes(BothTargets(9996, 10, 10010, 20), 210);
  EXPECT_FALSE(result.sent_bid_new);
  EXPECT_FALSE(result.sent_bid_cancel);
  EXPECT_FALSE(result.sent_ask_new);
  EXPECT_FALSE(result.sent_ask_cancel);
  EXPECT_EQ(transport_.new_orders.size(), 2U);
  ASSERT_EQ(transport_.cancel_orders.size(), 1U);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingCancel);
  EXPECT_EQ(manager_.slot(Side::kBuy).cancel_request_id, 3U);

  EXPECT_TRUE(manager_.OnExecReport(
      MakeCanceled(Side::kBuy, 101, 1, 9990, 10, 220), 220));
  const mm::QuoteSlotSnapshot& idle_bid = manager_.slot(Side::kBuy);
  EXPECT_EQ(idle_bid.state, SlotState::kIdle);
  EXPECT_FALSE(idle_bid.IsNonTerminal());
  EXPECT_EQ(idle_bid.request_id, 0U);
  EXPECT_EQ(idle_bid.order_id, 0U);
  EXPECT_EQ(idle_bid.cancel_request_id, 0U);
  EXPECT_EQ(idle_bid.price, 0);
  EXPECT_EQ(idle_bid.qty, 0);
  EXPECT_EQ(idle_bid.leaves_qty, 0);
  EXPECT_FALSE(idle_bid.cancel_requested);
  EXPECT_EQ(idle_bid.timestamp_ns, 0U);
  EXPECT_EQ(manager_.non_terminal_qty(Side::kBuy), 0);
  EXPECT_EQ(manager_.non_terminal_price(Side::kBuy), std::nullopt);

  // Quote again on the now-idle side.
  result = manager_.UpdateQuotes(BothTargets(9995, 10, 10010, 20), 230);
  EXPECT_TRUE(result.sent_bid_new);
  EXPECT_FALSE(result.sent_bid_cancel);
  EXPECT_FALSE(result.sent_ask_new);
  EXPECT_FALSE(result.sent_ask_cancel);
  ASSERT_EQ(transport_.new_orders.size(), 3U);
  EXPECT_EQ(transport_.new_orders[2].request_id, 4U);
  EXPECT_EQ(transport_.new_orders[2].price, 9995);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingNew);
  EXPECT_EQ(manager_.slot(Side::kBuy).request_id, 4U);
}

TEST_F(QuoteManagerTest, StrictSingleSlotNeverDuplicatesNewOrder) {
  // kPendingNew: changes only mark cancel_requested.
  mm::QuoteUpdateResult result =
      manager_.UpdateQuotes(BidTarget(100, 10), 10);
  EXPECT_TRUE(result.sent_bid_new);
  ASSERT_EQ(transport_.new_orders.size(), 1U);

  result = manager_.UpdateQuotes(BidTarget(101, 10), 20);
  EXPECT_FALSE(result.sent_bid_new);
  EXPECT_FALSE(result.sent_bid_cancel);
  EXPECT_EQ(transport_.new_orders.size(), 1U);
  EXPECT_TRUE(transport_.cancel_orders.empty());
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingNew);
  EXPECT_TRUE(manager_.slot(Side::kBuy).cancel_requested);

  result = manager_.UpdateQuotes(BidTarget(102, 20), 30);
  EXPECT_FALSE(result.sent_bid_new);
  EXPECT_FALSE(result.sent_bid_cancel);
  EXPECT_EQ(transport_.new_orders.size(), 1U);
  EXPECT_TRUE(transport_.cancel_orders.empty());

  // Ack triggers the deferred cancel and enters kPendingCancel.
  EXPECT_TRUE(manager_.OnExecReport(
      MakeAck(Side::kBuy, 500, 1, 100, 10, 10, 40), 40));
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingCancel);
  ASSERT_EQ(transport_.cancel_orders.size(), 1U);
  EXPECT_EQ(transport_.cancel_orders[0].request_id, 2U);
  EXPECT_EQ(transport_.cancel_orders[0].order_id, 500U);

  // kPendingCancel: ignores new prices, no new order, no extra cancel.
  result = manager_.UpdateQuotes(BidTarget(103, 10), 50);
  EXPECT_FALSE(result.sent_bid_new);
  EXPECT_FALSE(result.sent_bid_cancel);
  EXPECT_EQ(transport_.new_orders.size(), 1U);
  ASSERT_EQ(transport_.cancel_orders.size(), 1U);

  EXPECT_TRUE(manager_.OnExecReport(
      MakeCanceled(Side::kBuy, 500, 1, 100, 10, 60), 60));
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kIdle);
  result = manager_.UpdateQuotes(BidTarget(103, 10), 70);
  EXPECT_TRUE(result.sent_bid_new);
  ASSERT_EQ(transport_.new_orders.size(), 2U);
  EXPECT_EQ(transport_.new_orders[1].request_id, 3U);
  EXPECT_EQ(transport_.new_orders[1].price, 103);

  // kLive: price change sends cancel only, never a second new order.
  EXPECT_TRUE(manager_.OnExecReport(
      MakeAck(Side::kBuy, 501, 3, 103, 10, 10, 75), 75));
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kLive);
  result = manager_.UpdateQuotes(BidTarget(104, 10), 80);
  EXPECT_TRUE(result.sent_bid_cancel);
  EXPECT_FALSE(result.sent_bid_new);
  EXPECT_EQ(transport_.new_orders.size(), 2U);
  ASSERT_EQ(transport_.cancel_orders.size(), 2U);
  EXPECT_EQ(transport_.cancel_orders[1].request_id, 4U);
  EXPECT_EQ(transport_.cancel_orders[1].order_id, 501U);

  result = manager_.UpdateQuotes(BidTarget(105, 10), 90);
  EXPECT_FALSE(result.sent_bid_new);
  EXPECT_FALSE(result.sent_bid_cancel);
  EXPECT_EQ(transport_.new_orders.size(), 2U);
  EXPECT_EQ(transport_.cancel_orders.size(), 2U);
}

TEST_F(QuoteManagerTest, BlocksCrossingBidWhileAskPendingCancel) {
  QuoteAndAck(Side::kSell, 100, 10, 700, 10);
  ASSERT_EQ(transport_.new_orders.size(), 1U);

  mm::QuoteUpdateResult result = manager_.UpdateQuotes(mm::QuoteTarget{}, 20);
  EXPECT_TRUE(result.sent_ask_cancel);
  EXPECT_EQ(manager_.slot(Side::kSell).state, SlotState::kPendingCancel);
  ASSERT_EQ(transport_.cancel_orders.size(), 1U);
  EXPECT_EQ(transport_.cancel_orders[0].request_id, 2U);
  EXPECT_EQ(transport_.cancel_orders[0].order_id, 700U);

  // Crossing/equal bid against a kPendingCancel ask is blocked.
  result = manager_.UpdateQuotes(BidTarget(100, 10), 30);
  EXPECT_TRUE(result.blocked_self_trade_bid);
  EXPECT_FALSE(result.sent_bid_new);
  EXPECT_EQ(transport_.new_orders.size(), 1U);
  EXPECT_EQ(transport_.cancel_orders.size(), 1U);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kIdle);

  result = manager_.UpdateQuotes(BidTarget(105, 10), 40);
  EXPECT_TRUE(result.blocked_self_trade_bid);
  EXPECT_FALSE(result.sent_bid_new);
  EXPECT_EQ(transport_.new_orders.size(), 1U);

  // Once the ask reaches terminal, the previously blocked price is allowed.
  EXPECT_TRUE(manager_.OnExecReport(
      MakeCanceled(Side::kSell, 700, 1, 100, 10, 60), 60));
  EXPECT_EQ(manager_.slot(Side::kSell).state, SlotState::kIdle);
  result = manager_.UpdateQuotes(BidTarget(100, 10), 70);
  EXPECT_FALSE(result.blocked_self_trade_bid);
  EXPECT_TRUE(result.sent_bid_new);
  ASSERT_EQ(transport_.new_orders.size(), 2U);
  EXPECT_EQ(transport_.new_orders[1].request_id, 3U);
  EXPECT_EQ(transport_.new_orders[1].price, 100);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingNew);
}

TEST_F(QuoteManagerTest, BlocksCrossingAskWhileBidPendingNew) {
  mm::QuoteUpdateResult result =
      manager_.UpdateQuotes(BidTarget(100, 10), 10);
  EXPECT_TRUE(result.sent_bid_new);
  ASSERT_EQ(transport_.new_orders.size(), 1U);
  const std::uint64_t bid_request_id = transport_.new_orders[0].request_id;

  // Bid target is absent (so bid withdrawal is requested), but bid is still
  // non-terminal at 100, so an equal/crossing ask must be blocked.
  result = manager_.UpdateQuotes(AskTarget(100, 10), 20);
  EXPECT_TRUE(result.blocked_self_trade_ask);
  EXPECT_FALSE(result.sent_ask_new);
  EXPECT_EQ(transport_.new_orders.size(), 1U);
  EXPECT_EQ(manager_.slot(Side::kSell).state, SlotState::kIdle);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingNew);
  EXPECT_TRUE(manager_.slot(Side::kBuy).cancel_requested);

  result = manager_.UpdateQuotes(AskTarget(99, 10), 30);
  EXPECT_TRUE(result.blocked_self_trade_ask);
  EXPECT_FALSE(result.sent_ask_new);
  EXPECT_EQ(transport_.new_orders.size(), 1U);

  // Full fill while kPendingNew (with cancel_requested) reaches terminal
  // without sending a cancel, releasing the blocked ask price.
  EXPECT_TRUE(manager_.OnExecReport(
      MakeFill(Side::kBuy, 600, bid_request_id, 100, 10, 0, 40), 40));
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kIdle);
  EXPECT_TRUE(transport_.cancel_orders.empty());

  result = manager_.UpdateQuotes(AskTarget(100, 10), 50);
  EXPECT_FALSE(result.blocked_self_trade_ask);
  EXPECT_TRUE(result.sent_ask_new);
  ASSERT_EQ(transport_.new_orders.size(), 2U);
  EXPECT_EQ(transport_.new_orders[1].request_id, 2U);
  EXPECT_EQ(transport_.new_orders[1].price, 100);
  EXPECT_EQ(manager_.slot(Side::kSell).state, SlotState::kPendingNew);
}

TEST_F(QuoteManagerTest, BlocksCrossingBidWhileAskLive) {
  QuoteAndAck(Side::kSell, 100, 10, 700, 10);
  ASSERT_EQ(transport_.new_orders.size(), 1U);
  EXPECT_EQ(manager_.slot(Side::kSell).state, SlotState::kLive);

  // Bid is processed first and sees the ask slot as kLive at 100; ask target
  // is absent so the ask then moves to kPendingCancel.
  mm::QuoteUpdateResult result =
      manager_.UpdateQuotes(BidTarget(100, 10), 20);
  EXPECT_TRUE(result.blocked_self_trade_bid);
  EXPECT_FALSE(result.sent_bid_new);
  EXPECT_EQ(transport_.new_orders.size(), 1U);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kIdle);
  EXPECT_TRUE(result.sent_ask_cancel);
  EXPECT_EQ(manager_.slot(Side::kSell).state, SlotState::kPendingCancel);
  ASSERT_EQ(transport_.cancel_orders.size(), 1U);
  EXPECT_EQ(transport_.cancel_orders[0].order_id, 700U);
}

TEST_F(QuoteManagerTest, AllowsNonCrossingBidWhileAskLive) {
  QuoteAndAck(Side::kSell, 100, 10, 700, 10);
  mm::QuoteUpdateResult result =
      manager_.UpdateQuotes(BothTargets(99, 10, 100, 10), 20);
  EXPECT_FALSE(result.blocked_self_trade_bid);
  EXPECT_TRUE(result.sent_bid_new);
  EXPECT_FALSE(result.sent_ask_new);
  EXPECT_FALSE(result.sent_ask_cancel);
  EXPECT_TRUE(transport_.cancel_orders.empty());
  EXPECT_EQ(manager_.slot(Side::kSell).state, SlotState::kLive);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingNew);
}

TEST_F(QuoteManagerTest, CrossedTargetPairEmitsNoOrders) {
  mm::QuoteUpdateResult result =
      manager_.UpdateQuotes(BothTargets(100, 10, 100, 10), 10);
  EXPECT_TRUE(result.blocked_self_trade_bid);
  EXPECT_TRUE(result.blocked_self_trade_ask);
  EXPECT_FALSE(result.sent_bid_new);
  EXPECT_FALSE(result.sent_ask_new);
  EXPECT_TRUE(transport_.new_orders.empty());
  EXPECT_TRUE(transport_.cancel_orders.empty());
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kIdle);
  EXPECT_EQ(manager_.slot(Side::kSell).state, SlotState::kIdle);

  result = manager_.UpdateQuotes(BothTargets(105, 10, 100, 10), 20);
  EXPECT_TRUE(result.blocked_self_trade_bid);
  EXPECT_TRUE(result.blocked_self_trade_ask);
  EXPECT_FALSE(result.sent_bid_new);
  EXPECT_FALSE(result.sent_ask_new);
  EXPECT_TRUE(transport_.new_orders.empty());
  EXPECT_TRUE(transport_.cancel_orders.empty());
}

TEST_F(QuoteManagerTest, DeferredCancelInPendingNew) {
  mm::QuoteUpdateResult result =
      manager_.UpdateQuotes(BidTarget(100, 10), 10);
  EXPECT_TRUE(result.sent_bid_new);
  ASSERT_EQ(transport_.new_orders.size(), 1U);
  const std::uint64_t request_id = transport_.new_orders[0].request_id;

  result = manager_.UpdateQuotes(BidTarget(101, 10), 20);
  EXPECT_FALSE(result.sent_bid_new);
  EXPECT_FALSE(result.sent_bid_cancel);
  EXPECT_TRUE(transport_.cancel_orders.empty());
  const mm::QuoteSlotSnapshot& slot = manager_.slot(Side::kBuy);
  EXPECT_EQ(slot.state, SlotState::kPendingNew);
  EXPECT_EQ(slot.order_id, 0U);
  EXPECT_TRUE(slot.cancel_requested);
  EXPECT_EQ(slot.price, 100);
  EXPECT_EQ(slot.qty, 10);
  EXPECT_EQ(slot.leaves_qty, 10);

  // Returning to the same target keeps cancel_requested (conservative).
  result = manager_.UpdateQuotes(BidTarget(100, 10), 25);
  EXPECT_FALSE(result.sent_bid_new);
  EXPECT_FALSE(result.sent_bid_cancel);
  EXPECT_TRUE(manager_.slot(Side::kBuy).cancel_requested);
  EXPECT_TRUE(transport_.cancel_orders.empty());

  // Ack supplies the order_id; deferred cancel is emitted immediately.
  EXPECT_TRUE(manager_.OnExecReport(
      MakeAck(Side::kBuy, 700, request_id, 100, 10, 10, 30), 30));
  const mm::QuoteSlotSnapshot& after_ack = manager_.slot(Side::kBuy);
  EXPECT_EQ(after_ack.state, SlotState::kPendingCancel);
  EXPECT_EQ(after_ack.order_id, 700U);
  EXPECT_EQ(after_ack.cancel_request_id, 2U);
  EXPECT_FALSE(after_ack.cancel_requested);
  EXPECT_EQ(after_ack.leaves_qty, 10);
  EXPECT_EQ(after_ack.timestamp_ns, 30U);
  ASSERT_EQ(transport_.cancel_orders.size(), 1U);
  EXPECT_EQ(transport_.cancel_orders[0].request_id, 2U);
  EXPECT_EQ(transport_.cancel_orders[0].order_id, 700U);
  EXPECT_EQ(transport_.cancel_orders[0].symbol_id, kSymbol);
  EXPECT_EQ(transport_.cancel_orders[0].timestamp_ns, 30U);
}

TEST_F(QuoteManagerTest, PartialFillBeforeAckEmitsDeferredCancel) {
  mm::QuoteUpdateResult result =
      manager_.UpdateQuotes(BidTarget(100, 10), 10);
  EXPECT_TRUE(result.sent_bid_new);
  const std::uint64_t request_id = transport_.new_orders[0].request_id;

  result = manager_.UpdateQuotes(BidTarget(99, 10), 20);
  EXPECT_FALSE(result.sent_bid_cancel);
  EXPECT_TRUE(manager_.slot(Side::kBuy).cancel_requested);
  EXPECT_TRUE(transport_.cancel_orders.empty());

  EXPECT_TRUE(manager_.OnExecReport(
      MakeFill(Side::kBuy, 800, request_id, 100, 10, 4, 30), 30));
  const mm::QuoteSlotSnapshot& slot = manager_.slot(Side::kBuy);
  EXPECT_EQ(slot.state, SlotState::kPendingCancel);
  EXPECT_EQ(slot.order_id, 800U);
  EXPECT_EQ(slot.cancel_request_id, 2U);
  EXPECT_FALSE(slot.cancel_requested);
  EXPECT_EQ(slot.leaves_qty, 4);
  EXPECT_EQ(slot.price, 100);
  EXPECT_EQ(slot.qty, 10);
  EXPECT_EQ(slot.timestamp_ns, 30U);
  ASSERT_EQ(transport_.cancel_orders.size(), 1U);
  EXPECT_EQ(transport_.cancel_orders[0].request_id, 2U);
  EXPECT_EQ(transport_.cancel_orders[0].order_id, 800U);
  EXPECT_EQ(transport_.cancel_orders[0].timestamp_ns, 30U);
}

TEST_F(QuoteManagerTest, FullFillWhilePendingNewSkipsDeferredCancel) {
  mm::QuoteUpdateResult result =
      manager_.UpdateQuotes(BidTarget(100, 10), 10);
  EXPECT_TRUE(result.sent_bid_new);
  const std::uint64_t request_id = transport_.new_orders[0].request_id;

  result = manager_.UpdateQuotes(mm::QuoteTarget{}, 20);
  EXPECT_FALSE(result.sent_bid_cancel);
  EXPECT_TRUE(manager_.slot(Side::kBuy).cancel_requested);

  EXPECT_TRUE(manager_.OnExecReport(
      MakeFill(Side::kBuy, 900, request_id, 100, 10, 0, 30), 30));
  const mm::QuoteSlotSnapshot& slot = manager_.slot(Side::kBuy);
  EXPECT_EQ(slot.state, SlotState::kIdle);
  EXPECT_EQ(slot.request_id, 0U);
  EXPECT_EQ(slot.order_id, 0U);
  EXPECT_EQ(slot.leaves_qty, 0);
  EXPECT_FALSE(slot.cancel_requested);
  EXPECT_TRUE(transport_.cancel_orders.empty());
  EXPECT_EQ(manager_.non_terminal_qty(Side::kBuy), 0);

  result = manager_.UpdateQuotes(BidTarget(98, 5), 40);
  EXPECT_TRUE(result.sent_bid_new);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingNew);
}

TEST_F(QuoteManagerTest, CancelRejectRollsBackPendingCancelToLive) {
  const std::uint64_t request_id =
      QuoteAndAck(Side::kBuy, 100, 10, 700, 10);

  mm::QuoteUpdateResult result =
      manager_.UpdateQuotes(mm::QuoteTarget{}, 20);
  EXPECT_TRUE(result.sent_bid_cancel);
  ASSERT_EQ(transport_.cancel_orders.size(), 1U);
  const std::uint64_t cancel_request_id = transport_.cancel_orders[0].request_id;
  EXPECT_EQ(cancel_request_id, 2U);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingCancel);
  EXPECT_EQ(manager_.slot(Side::kBuy).cancel_request_id, cancel_request_id);

  // Partial fill while kPendingCancel updates leaves but keeps state.
  EXPECT_TRUE(manager_.OnExecReport(
      MakeFill(Side::kBuy, 700, request_id, 100, 10, 3, 25), 25));
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingCancel);
  EXPECT_EQ(manager_.slot(Side::kBuy).leaves_qty, 3);

  // CancelReject matched by order_id rolls back to kLive, leaves preserved.
  EXPECT_TRUE(manager_.OnReject(
      MakeReject(CmdType::kCancelOrder, Side::kBuy, cancel_request_id, 700),
      30));
  const mm::QuoteSlotSnapshot& slot = manager_.slot(Side::kBuy);
  EXPECT_EQ(slot.state, SlotState::kLive);
  EXPECT_EQ(slot.cancel_request_id, 0U);
  EXPECT_FALSE(slot.cancel_requested);
  EXPECT_EQ(slot.order_id, 700U);
  EXPECT_EQ(slot.request_id, request_id);
  EXPECT_EQ(slot.leaves_qty, 3);
  EXPECT_EQ(slot.price, 100);
  EXPECT_EQ(slot.qty, 10);
  EXPECT_EQ(slot.timestamp_ns, 30U);

  // Cancel can be retried with the next request id.
  result = manager_.UpdateQuotes(mm::QuoteTarget{}, 40);
  EXPECT_TRUE(result.sent_bid_cancel);
  ASSERT_EQ(transport_.cancel_orders.size(), 2U);
  EXPECT_EQ(transport_.cancel_orders[1].request_id, 3U);
  EXPECT_EQ(transport_.cancel_orders[1].order_id, 700U);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingCancel);
  EXPECT_EQ(manager_.slot(Side::kBuy).cancel_request_id, 3U);
  EXPECT_EQ(manager_.slot(Side::kBuy).leaves_qty, 3);

  // CancelReject can also match by cancel request_id alone.
  EXPECT_TRUE(manager_.OnReject(
      MakeReject(CmdType::kCancelOrder, Side::kBuy, 3, 0), 50));
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kLive);
  EXPECT_EQ(manager_.slot(Side::kBuy).cancel_request_id, 0U);
  EXPECT_EQ(manager_.slot(Side::kBuy).leaves_qty, 3);
}

TEST_F(QuoteManagerTest, CancelRejectAfterFullFillIsNoOp) {
  const std::uint64_t request_id =
      QuoteAndAck(Side::kBuy, 100, 10, 700, 10);

  mm::QuoteUpdateResult result =
      manager_.UpdateQuotes(mm::QuoteTarget{}, 20);
  EXPECT_TRUE(result.sent_bid_cancel);
  ASSERT_EQ(transport_.cancel_orders.size(), 1U);
  const std::uint64_t cancel_request_id = transport_.cancel_orders[0].request_id;

  // Full fill wins the race before CancelReject arrives.
  EXPECT_TRUE(manager_.OnExecReport(
      MakeFill(Side::kBuy, 700, request_id, 100, 10, 0, 30), 30));
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kIdle);

  EXPECT_FALSE(manager_.OnReject(
      MakeReject(CmdType::kCancelOrder, Side::kBuy, cancel_request_id, 700),
      40));
  const mm::QuoteSlotSnapshot& slot = manager_.slot(Side::kBuy);
  EXPECT_EQ(slot.state, SlotState::kIdle);
  EXPECT_EQ(slot.request_id, 0U);
  EXPECT_EQ(slot.order_id, 0U);
  EXPECT_EQ(slot.cancel_request_id, 0U);
  EXPECT_EQ(slot.price, 0);
  EXPECT_EQ(slot.qty, 0);
  EXPECT_EQ(slot.leaves_qty, 0);
  EXPECT_FALSE(slot.cancel_requested);
  EXPECT_EQ(slot.timestamp_ns, 0U);
  EXPECT_EQ(transport_.cancel_orders.size(), 1U);
}

TEST_F(QuoteManagerTest, NewOrderRejectResetsPendingNewToIdle) {
  mm::QuoteUpdateResult result =
      manager_.UpdateQuotes(BidTarget(100, 10), 10);
  EXPECT_TRUE(result.sent_bid_new);
  ASSERT_EQ(transport_.new_orders.size(), 1U);
  const std::uint64_t request_id = transport_.new_orders[0].request_id;

  // Mismatched request_id or symbol is ignored.
  EXPECT_FALSE(manager_.OnReject(
      MakeReject(CmdType::kNewOrder, Side::kBuy, request_id + 1, 0), 15));
  EXPECT_FALSE(manager_.OnReject(
      MakeReject(CmdType::kNewOrder, Side::kBuy, request_id, 0, 100, 10,
                 kOtherSymbol),
      16));
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingNew);
  EXPECT_EQ(manager_.slot(Side::kBuy).request_id, request_id);

  EXPECT_TRUE(manager_.OnReject(
      MakeReject(CmdType::kNewOrder, Side::kBuy, request_id, 0, 100, 10), 20));
  const mm::QuoteSlotSnapshot& slot = manager_.slot(Side::kBuy);
  EXPECT_EQ(slot.state, SlotState::kIdle);
  EXPECT_EQ(slot.request_id, 0U);
  EXPECT_EQ(slot.order_id, 0U);
  EXPECT_EQ(slot.price, 0);
  EXPECT_EQ(slot.qty, 0);
  EXPECT_EQ(slot.leaves_qty, 0);
  EXPECT_FALSE(slot.cancel_requested);

  // Side can quote again with the next monotonic request_id.
  result = manager_.UpdateQuotes(BidTarget(100, 10), 30);
  EXPECT_TRUE(result.sent_bid_new);
  ASSERT_EQ(transport_.new_orders.size(), 2U);
  EXPECT_EQ(transport_.new_orders[1].request_id, request_id + 1);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingNew);
}

TEST_F(QuoteManagerTest, TransportSendFailuresLeaveConsistentState) {
  // Failed NewOrder leaves the slot kIdle and retryable.
  transport_.accept_new_orders = false;
  mm::QuoteUpdateResult result =
      manager_.UpdateQuotes(BidTarget(100, 10), 10);
  EXPECT_FALSE(result.sent_bid_new);
  EXPECT_FALSE(result.blocked_self_trade_bid);
  const mm::QuoteSlotSnapshot& idle_slot = manager_.slot(Side::kBuy);
  EXPECT_EQ(idle_slot.state, SlotState::kIdle);
  EXPECT_FALSE(idle_slot.IsNonTerminal());
  EXPECT_EQ(idle_slot.request_id, 0U);
  EXPECT_EQ(idle_slot.order_id, 0U);
  EXPECT_EQ(idle_slot.price, 0);
  EXPECT_EQ(idle_slot.qty, 0);
  EXPECT_EQ(idle_slot.leaves_qty, 0);
  EXPECT_EQ(manager_.non_terminal_qty(Side::kBuy), 0);
  EXPECT_EQ(manager_.non_terminal_price(Side::kBuy), std::nullopt);
  ASSERT_EQ(transport_.new_orders.size(), 1U);
  EXPECT_EQ(transport_.new_orders[0].request_id, 1U);

  transport_.accept_new_orders = true;
  result = manager_.UpdateQuotes(BidTarget(100, 10), 20);
  EXPECT_TRUE(result.sent_bid_new);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingNew);
  EXPECT_EQ(manager_.slot(Side::kBuy).request_id, 2U);
  ASSERT_EQ(transport_.new_orders.size(), 2U);

  EXPECT_TRUE(manager_.OnExecReport(
      MakeAck(Side::kBuy, 700, 2, 100, 10, 10, 25), 25));
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kLive);

  // Failed Cancel leaves the slot kLive so it can retry.
  transport_.accept_cancel_orders = false;
  result = manager_.UpdateQuotes(mm::QuoteTarget{}, 30);
  EXPECT_FALSE(result.sent_bid_cancel);
  const mm::QuoteSlotSnapshot& live_slot = manager_.slot(Side::kBuy);
  EXPECT_EQ(live_slot.state, SlotState::kLive);
  EXPECT_EQ(live_slot.order_id, 700U);
  EXPECT_EQ(live_slot.leaves_qty, 10);
  EXPECT_EQ(live_slot.cancel_request_id, 0U);
  ASSERT_EQ(transport_.cancel_orders.size(), 1U);
  EXPECT_EQ(transport_.cancel_orders[0].request_id, 3U);
  EXPECT_EQ(transport_.cancel_orders[0].order_id, 700U);

  transport_.accept_cancel_orders = true;
  result = manager_.UpdateQuotes(mm::QuoteTarget{}, 40);
  EXPECT_TRUE(result.sent_bid_cancel);
  const mm::QuoteSlotSnapshot& cancel_slot = manager_.slot(Side::kBuy);
  EXPECT_EQ(cancel_slot.state, SlotState::kPendingCancel);
  EXPECT_EQ(cancel_slot.cancel_request_id, 4U);
  ASSERT_EQ(transport_.cancel_orders.size(), 2U);
  EXPECT_EQ(transport_.cancel_orders[1].request_id, 4U);
  EXPECT_EQ(transport_.cancel_orders[1].order_id, 700U);
}

TEST_F(QuoteManagerTest, DeferredCancelSendFailurePreservesRetry) {
  mm::QuoteUpdateResult result =
      manager_.UpdateQuotes(BidTarget(100, 10), 10);
  EXPECT_TRUE(result.sent_bid_new);
  result = manager_.UpdateQuotes(mm::QuoteTarget{}, 20);
  EXPECT_FALSE(result.sent_bid_cancel);
  EXPECT_TRUE(manager_.slot(Side::kBuy).cancel_requested);

  transport_.accept_cancel_orders = false;
  EXPECT_TRUE(manager_.OnExecReport(
      MakeAck(Side::kBuy, 700, 1, 100, 10, 10, 30), 30));
  const mm::QuoteSlotSnapshot& slot = manager_.slot(Side::kBuy);
  EXPECT_EQ(slot.state, SlotState::kLive);
  EXPECT_TRUE(slot.cancel_requested);
  EXPECT_EQ(slot.cancel_request_id, 0U);
  EXPECT_EQ(slot.order_id, 700U);
  ASSERT_EQ(transport_.cancel_orders.size(), 1U);
  EXPECT_EQ(transport_.cancel_orders[0].request_id, 2U);
  EXPECT_EQ(transport_.cancel_orders[0].order_id, 700U);

  // Retry even with matching target because cancel_requested remains set.
  transport_.accept_cancel_orders = true;
  result = manager_.UpdateQuotes(BidTarget(100, 10), 40);
  EXPECT_TRUE(result.sent_bid_cancel);
  const mm::QuoteSlotSnapshot& retried = manager_.slot(Side::kBuy);
  EXPECT_EQ(retried.state, SlotState::kPendingCancel);
  EXPECT_EQ(retried.cancel_request_id, 3U);
  EXPECT_FALSE(retried.cancel_requested);
  ASSERT_EQ(transport_.cancel_orders.size(), 2U);
  EXPECT_EQ(transport_.cancel_orders[1].request_id, 3U);
  EXPECT_EQ(transport_.cancel_orders[1].order_id, 700U);
}

TEST_F(QuoteManagerTest, CancelAllHandlesLiveAndPendingNew) {
  mm::QuoteUpdateResult result =
      manager_.UpdateQuotes(BothTargets(99, 10, 101, 20), 10);
  EXPECT_TRUE(result.sent_bid_new);
  EXPECT_TRUE(result.sent_ask_new);
  ASSERT_EQ(transport_.new_orders.size(), 2U);
  const std::uint64_t bid_request_id = transport_.new_orders[0].request_id;
  const std::uint64_t ask_request_id = transport_.new_orders[1].request_id;

  // Ack only the bid: bid is kLive, ask stays kPendingNew.
  EXPECT_TRUE(manager_.OnExecReport(
      MakeAck(Side::kBuy, 701, bid_request_id, 99, 10, 10, 15), 15));
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kLive);
  EXPECT_EQ(manager_.slot(Side::kSell).state, SlotState::kPendingNew);

  result = manager_.CancelAll(20);
  EXPECT_TRUE(result.sent_bid_cancel);
  EXPECT_FALSE(result.sent_ask_cancel);
  EXPECT_FALSE(result.sent_bid_new);
  EXPECT_FALSE(result.sent_ask_new);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingCancel);
  EXPECT_EQ(manager_.slot(Side::kBuy).cancel_request_id, 3U);
  EXPECT_EQ(manager_.slot(Side::kSell).state, SlotState::kPendingNew);
  EXPECT_TRUE(manager_.slot(Side::kSell).cancel_requested);
  ASSERT_EQ(transport_.cancel_orders.size(), 1U);
  EXPECT_EQ(transport_.cancel_orders[0].request_id, 3U);
  EXPECT_EQ(transport_.cancel_orders[0].order_id, 701U);

  // Ack on the ask emits its deferred cancel.
  EXPECT_TRUE(manager_.OnExecReport(
      MakeAck(Side::kSell, 702, ask_request_id, 101, 20, 20, 30), 30));
  EXPECT_EQ(manager_.slot(Side::kSell).state, SlotState::kPendingCancel);
  EXPECT_EQ(manager_.slot(Side::kSell).order_id, 702U);
  EXPECT_EQ(manager_.slot(Side::kSell).cancel_request_id, 4U);
  EXPECT_FALSE(manager_.slot(Side::kSell).cancel_requested);
  ASSERT_EQ(transport_.cancel_orders.size(), 2U);
  EXPECT_EQ(transport_.cancel_orders[1].request_id, 4U);
  EXPECT_EQ(transport_.cancel_orders[1].order_id, 702U);

  // Terminal reports then CancelAll on idle is a clean no-op.
  EXPECT_TRUE(manager_.OnExecReport(
      MakeCanceled(Side::kBuy, 701, bid_request_id, 99, 10, 40), 40));
  EXPECT_TRUE(manager_.OnExecReport(
      MakeCanceled(Side::kSell, 702, ask_request_id, 101, 20, 41), 41));
  result = manager_.CancelAll(50);
  EXPECT_FALSE(result.sent_bid_cancel);
  EXPECT_FALSE(result.sent_ask_cancel);
  EXPECT_EQ(transport_.cancel_orders.size(), 2U);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kIdle);
  EXPECT_EQ(manager_.slot(Side::kSell).state, SlotState::kIdle);
}

TEST_F(QuoteManagerTest, CancelSideOnlyAffectsRequestedSide) {
  mm::QuoteUpdateResult result =
      manager_.UpdateQuotes(BothTargets(99, 10, 101, 20), 10);
  EXPECT_TRUE(result.sent_bid_new);
  EXPECT_TRUE(result.sent_ask_new);
  ASSERT_EQ(transport_.new_orders.size(), 2U);
  const std::uint64_t bid_request_id = transport_.new_orders[0].request_id;
  const std::uint64_t ask_request_id = transport_.new_orders[1].request_id;
  EXPECT_TRUE(manager_.OnExecReport(
      MakeAck(Side::kBuy, 701, bid_request_id, 99, 10, 10, 15), 15));
  EXPECT_TRUE(manager_.OnExecReport(
      MakeAck(Side::kSell, 702, ask_request_id, 101, 20, 20, 16), 16));
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kLive);
  EXPECT_EQ(manager_.slot(Side::kSell).state, SlotState::kLive);

  result = manager_.CancelSide(Side::kSell, 20);
  EXPECT_FALSE(result.sent_bid_cancel);
  EXPECT_TRUE(result.sent_ask_cancel);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kLive);
  EXPECT_EQ(manager_.slot(Side::kBuy).order_id, 701U);
  EXPECT_EQ(manager_.slot(Side::kBuy).request_id, bid_request_id);
  EXPECT_EQ(manager_.slot(Side::kSell).state, SlotState::kPendingCancel);
  ASSERT_EQ(transport_.cancel_orders.size(), 1U);
  EXPECT_EQ(transport_.cancel_orders[0].order_id, 702U);
}

TEST_F(QuoteManagerTest, NonTerminalQtyTracksLifecycle) {
  EXPECT_EQ(manager_.non_terminal_qty(Side::kBuy), 0);
  EXPECT_EQ(manager_.non_terminal_qty(Side::kSell), 0);
  EXPECT_EQ(manager_.non_terminal_price(Side::kBuy), std::nullopt);
  EXPECT_EQ(manager_.non_terminal_price(Side::kSell), std::nullopt);

  mm::QuoteUpdateResult result =
      manager_.UpdateQuotes(BothTargets(99, 10, 101, 20), 10);
  EXPECT_TRUE(result.sent_bid_new);
  EXPECT_TRUE(result.sent_ask_new);
  EXPECT_EQ(manager_.non_terminal_qty(Side::kBuy), 10);
  EXPECT_EQ(manager_.non_terminal_qty(Side::kSell), 20);
  EXPECT_EQ(manager_.non_terminal_price(Side::kBuy), std::optional<Price>(99));
  EXPECT_EQ(manager_.non_terminal_price(Side::kSell), std::optional<Price>(101));
  const std::uint64_t bid_request_id = transport_.new_orders[0].request_id;
  const std::uint64_t ask_request_id = transport_.new_orders[1].request_id;

  EXPECT_TRUE(manager_.OnExecReport(
      MakeAck(Side::kBuy, 701, bid_request_id, 99, 10, 10, 20), 20));
  EXPECT_EQ(manager_.non_terminal_qty(Side::kBuy), 10);
  EXPECT_EQ(manager_.non_terminal_qty(Side::kSell), 20);

  // Partial fill reduces leaves.
  EXPECT_TRUE(manager_.OnExecReport(
      MakeFill(Side::kBuy, 701, bid_request_id, 99, 10, 4, 30), 30));
  EXPECT_EQ(manager_.non_terminal_qty(Side::kBuy), 4);
  EXPECT_EQ(manager_.non_terminal_price(Side::kBuy), std::optional<Price>(99));

  // Full fill on the ask (still kPendingNew) resets to zero.
  EXPECT_TRUE(manager_.OnExecReport(
      MakeFill(Side::kSell, 702, ask_request_id, 101, 20, 0, 35), 35));
  EXPECT_EQ(manager_.slot(Side::kSell).state, SlotState::kIdle);
  EXPECT_EQ(manager_.non_terminal_qty(Side::kSell), 0);
  EXPECT_EQ(manager_.non_terminal_price(Side::kSell), std::nullopt);

  // kPendingCancel still counts in-flight leaves until terminal.
  result = manager_.UpdateQuotes(mm::QuoteTarget{}, 40);
  EXPECT_TRUE(result.sent_bid_cancel);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingCancel);
  EXPECT_EQ(manager_.non_terminal_qty(Side::kBuy), 4);
  EXPECT_EQ(manager_.non_terminal_price(Side::kBuy), std::optional<Price>(99));

  EXPECT_TRUE(manager_.OnExecReport(
      MakeCanceled(Side::kBuy, 701, bid_request_id, 99, 10, 50), 50));
  EXPECT_EQ(manager_.non_terminal_qty(Side::kBuy), 0);
  EXPECT_EQ(manager_.non_terminal_price(Side::kBuy), std::nullopt);
}

TEST_F(QuoteManagerTest, InvalidTargetsNeverSendAndWithdrawExisting) {
  mm::QuoteUpdateResult result =
      manager_.UpdateQuotes(BidTarget(0, 10), 10);
  EXPECT_FALSE(result.sent_bid_new);
  EXPECT_TRUE(transport_.new_orders.empty());

  result = manager_.UpdateQuotes(BidTarget(-5, 10), 20);
  EXPECT_FALSE(result.sent_bid_new);
  result = manager_.UpdateQuotes(BidTarget(100, 0), 30);
  EXPECT_FALSE(result.sent_bid_new);
  result = manager_.UpdateQuotes(BidTarget(100, -1), 40);
  EXPECT_FALSE(result.sent_bid_new);
  EXPECT_TRUE(transport_.new_orders.empty());
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kIdle);

  QuoteAndAck(Side::kBuy, 100, 10, 700, 50);
  ASSERT_EQ(transport_.new_orders.size(), 1U);
  result = manager_.UpdateQuotes(BidTarget(100, 0), 60);
  EXPECT_FALSE(result.sent_bid_new);
  EXPECT_TRUE(result.sent_bid_cancel);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingCancel);
  ASSERT_EQ(transport_.cancel_orders.size(), 1U);
  EXPECT_EQ(transport_.cancel_orders[0].order_id, 700U);
}

TEST_F(QuoteManagerTest, IgnoresUnmatchedReportsAndRejects) {
  // Idle slot ignores everything.
  EXPECT_FALSE(manager_.OnExecReport(
      MakeAck(Side::kBuy, 1, 1, 100, 10, 10, 10), 10));
  EXPECT_FALSE(manager_.OnReject(
      MakeReject(CmdType::kNewOrder, Side::kBuy, 1, 0), 10));

  mm::QuoteUpdateResult result =
      manager_.UpdateQuotes(BidTarget(100, 10), 20);
  EXPECT_TRUE(result.sent_bid_new);
  const std::uint64_t request_id = transport_.new_orders[0].request_id;

  EXPECT_FALSE(manager_.OnExecReport(
      MakeAck(Side::kBuy, 700, request_id, 100, 10, 10, 25, kOtherSymbol), 25));
  EXPECT_FALSE(manager_.OnExecReport(
      MakeAck(Side::kBuy, 700, request_id + 7, 100, 10, 10, 26), 26));
  EXPECT_FALSE(manager_.OnExecReport(
      MakeAck(Side::kSell, 700, request_id, 100, 10, 10, 27), 27));
  EXPECT_FALSE(manager_.OnReject(
      MakeReject(CmdType::kNewOrder, Side::kBuy, request_id, 0, 100, 10,
                 kOtherSymbol),
      28));
  EXPECT_FALSE(manager_.OnReject(
      MakeReject(CmdType::kNewOrder, Side::kBuy, request_id + 1, 0), 29));
  EXPECT_FALSE(manager_.OnReject(
      MakeReject(CmdType::kCancelOrder, Side::kBuy, 99, 0), 30));
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingNew);
  EXPECT_EQ(manager_.slot(Side::kBuy).request_id, request_id);
  EXPECT_EQ(manager_.slot(Side::kBuy).order_id, 0U);

  EXPECT_TRUE(manager_.OnExecReport(
      MakeAck(Side::kBuy, 700, request_id, 100, 10, 10, 40), 40));
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kLive);

  result = manager_.UpdateQuotes(mm::QuoteTarget{}, 50);
  EXPECT_TRUE(result.sent_bid_cancel);
  // CancelReject with mismatched non-zero request_id is ignored even when
  // order_id matches.
  EXPECT_FALSE(manager_.OnReject(
      MakeReject(CmdType::kCancelOrder, Side::kBuy, 999, 700), 60));
  EXPECT_FALSE(manager_.OnReject(
      MakeReject(CmdType::kCancelOrder, Side::kBuy, 999, 123), 61));
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingCancel);
  // CancelReject with request_id == 0 matching by order_id rolls back.
  EXPECT_TRUE(manager_.OnReject(
      MakeReject(CmdType::kCancelOrder, Side::kBuy, 0, 700), 70));
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kLive);
}

TEST_F(QuoteManagerTest, AskCancelRejectWithBuySideRollsBackAsk) {
  QuoteAndAck(Side::kSell, 100, 10, 700, 10);
  mm::QuoteUpdateResult result = manager_.UpdateQuotes(mm::QuoteTarget{}, 20);
  EXPECT_TRUE(result.sent_ask_cancel);
  ASSERT_EQ(transport_.cancel_orders.size(), 1U);
  EXPECT_EQ(transport_.cancel_orders[0].request_id, 2U);
  EXPECT_EQ(manager_.slot(Side::kSell).state, SlotState::kPendingCancel);

  // Real gateway SessionFSM reports reject.side == kBuy for an ask cancel.
  EXPECT_TRUE(manager_.OnReject(
      MakeReject(CmdType::kCancelOrder, Side::kBuy, 2, 700), 30));
  const mm::QuoteSlotSnapshot& ask = manager_.slot(Side::kSell);
  EXPECT_EQ(ask.state, SlotState::kLive);
  EXPECT_EQ(ask.cancel_request_id, 0U);
  EXPECT_FALSE(ask.cancel_requested);
  EXPECT_EQ(ask.order_id, 700U);
  EXPECT_EQ(ask.leaves_qty, 10);
  EXPECT_EQ(ask.timestamp_ns, 30U);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kIdle);
  EXPECT_TRUE(transport_.cancel_orders.size() == 1U);
}

TEST_F(QuoteManagerTest, StaleNewOrderRejectIgnoredWhenLiveOrPendingCancel) {
  QuoteAndAck(Side::kBuy, 100, 10, 700, 10);
  const std::uint64_t request_id = transport_.new_orders[0].request_id;

  // kLive: NewOrder reject with matching request_id is stale.
  EXPECT_FALSE(manager_.OnReject(
      MakeReject(CmdType::kNewOrder, Side::kBuy, request_id, 0), 20));
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kLive);
  EXPECT_EQ(manager_.slot(Side::kBuy).order_id, 700U);

  // kPendingCancel: same stale reject is still ignored.
  mm::QuoteUpdateResult result = manager_.UpdateQuotes(mm::QuoteTarget{}, 30);
  EXPECT_TRUE(result.sent_bid_cancel);
  ASSERT_EQ(transport_.cancel_orders.size(), 1U);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingCancel);
  EXPECT_FALSE(manager_.OnReject(
      MakeReject(CmdType::kNewOrder, Side::kBuy, request_id, 0), 40));
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingCancel);
  EXPECT_EQ(manager_.slot(Side::kBuy).cancel_request_id, 2U);
  EXPECT_EQ(manager_.slot(Side::kBuy).order_id, 700U);
}

TEST_F(QuoteManagerTest, StaleCancelRejectWithOldRequestIdIgnored) {
  QuoteAndAck(Side::kBuy, 100, 10, 700, 10);
  mm::QuoteUpdateResult result = manager_.UpdateQuotes(mm::QuoteTarget{}, 20);
  EXPECT_TRUE(result.sent_bid_cancel);
  ASSERT_EQ(transport_.cancel_orders.size(), 1U);
  EXPECT_EQ(transport_.cancel_orders[0].request_id, 2U);

  EXPECT_TRUE(manager_.OnReject(
      MakeReject(CmdType::kCancelOrder, Side::kBuy, 2, 700), 30));
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kLive);

  // Retry: newer cancel is now in flight.
  result = manager_.UpdateQuotes(mm::QuoteTarget{}, 40);
  EXPECT_TRUE(result.sent_bid_cancel);
  ASSERT_EQ(transport_.cancel_orders.size(), 2U);
  EXPECT_EQ(transport_.cancel_orders[1].request_id, 3U);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingCancel);
  EXPECT_EQ(manager_.slot(Side::kBuy).cancel_request_id, 3U);

  // Stale CancelReject for cancel request 2 with matching order_id is ignored.
  EXPECT_FALSE(manager_.OnReject(
      MakeReject(CmdType::kCancelOrder, Side::kBuy, 2, 700), 50));
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingCancel);
  EXPECT_EQ(manager_.slot(Side::kBuy).cancel_request_id, 3U);

  EXPECT_TRUE(manager_.OnReject(
      MakeReject(CmdType::kCancelOrder, Side::kBuy, 3, 700), 60));
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kLive);
}

TEST_F(QuoteManagerTest, ZeroRequestIdCancelRejectMatchesByOrderId) {
  QuoteAndAck(Side::kBuy, 100, 10, 700, 10);
  mm::QuoteUpdateResult result = manager_.UpdateQuotes(mm::QuoteTarget{}, 20);
  EXPECT_TRUE(result.sent_bid_cancel);
  ASSERT_EQ(transport_.cancel_orders.size(), 1U);
  EXPECT_EQ(manager_.slot(Side::kBuy).cancel_request_id, 2U);

  // request_id == 0 with a mismatched order_id is ignored.
  EXPECT_FALSE(manager_.OnReject(
      MakeReject(CmdType::kCancelOrder, Side::kBuy, 0, 999), 25));
  EXPECT_FALSE(manager_.OnReject(
      MakeReject(CmdType::kCancelOrder, Side::kBuy, 0, 0), 26));
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingCancel);

  EXPECT_TRUE(manager_.OnReject(
      MakeReject(CmdType::kCancelOrder, Side::kBuy, 0, 700), 30));
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kLive);
  EXPECT_EQ(manager_.slot(Side::kBuy).cancel_request_id, 0U);
}

TEST_F(QuoteManagerTest, StaleAckAfterPartialFillDoesNotInflateLeaves) {
  QuoteAndAck(Side::kBuy, 100, 10, 700, 10);
  const std::uint64_t request_id = transport_.new_orders[0].request_id;

  EXPECT_TRUE(manager_.OnExecReport(
      MakeFill(Side::kBuy, 700, request_id, 100, 10, 4, 20), 20));
  EXPECT_EQ(manager_.non_terminal_qty(Side::kBuy), 4);

  // Out-of-order Ack reporting original leaves must not grow leaves_qty.
  EXPECT_TRUE(manager_.OnExecReport(
      MakeAck(Side::kBuy, 700, request_id, 100, 10, 10, 15), 15));
  const mm::QuoteSlotSnapshot& slot = manager_.slot(Side::kBuy);
  EXPECT_EQ(slot.state, SlotState::kLive);
  EXPECT_EQ(slot.leaves_qty, 4);
  EXPECT_EQ(manager_.non_terminal_qty(Side::kBuy), 4);
  EXPECT_EQ(slot.timestamp_ns, 20U);
}

TEST_F(QuoteManagerTest, DuplicateAckWhileLiveOrPendingCancelDoesNotRegress) {
  QuoteAndAck(Side::kBuy, 100, 10, 700, 10);
  const std::uint64_t request_id = transport_.new_orders[0].request_id;

  EXPECT_TRUE(manager_.OnExecReport(
      MakeAck(Side::kBuy, 700, request_id, 100, 10, 10, 20), 20));
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kLive);
  EXPECT_EQ(manager_.slot(Side::kBuy).leaves_qty, 10);

  mm::QuoteUpdateResult result = manager_.UpdateQuotes(mm::QuoteTarget{}, 30);
  EXPECT_TRUE(result.sent_bid_cancel);
  ASSERT_EQ(transport_.cancel_orders.size(), 1U);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingCancel);
  EXPECT_EQ(manager_.slot(Side::kBuy).cancel_request_id, 2U);

  EXPECT_TRUE(manager_.OnExecReport(
      MakeFill(Side::kBuy, 700, request_id, 100, 10, 3, 40), 40));
  EXPECT_EQ(manager_.slot(Side::kBuy).leaves_qty, 3);

  // Duplicate Ack while kPendingCancel keeps state and leaves.
  EXPECT_TRUE(manager_.OnExecReport(
      MakeAck(Side::kBuy, 700, request_id, 100, 10, 10, 50), 50));
  const mm::QuoteSlotSnapshot& slot = manager_.slot(Side::kBuy);
  EXPECT_EQ(slot.state, SlotState::kPendingCancel);
  EXPECT_EQ(slot.cancel_request_id, 2U);
  EXPECT_EQ(slot.order_id, 700U);
  EXPECT_EQ(slot.leaves_qty, 3);
  EXPECT_EQ(manager_.non_terminal_qty(Side::kBuy), 3);
  EXPECT_EQ(transport_.cancel_orders.size(), 1U);
}

TEST_F(QuoteManagerTest, ReplayedPartialFillWithLargerLeavesDoesNotInflate) {
  QuoteAndAck(Side::kBuy, 100, 10, 700, 10);
  const std::uint64_t request_id = transport_.new_orders[0].request_id;

  EXPECT_TRUE(manager_.OnExecReport(
      MakeFill(Side::kBuy, 700, request_id, 100, 10, 3, 20), 20));
  EXPECT_EQ(manager_.non_terminal_qty(Side::kBuy), 3);

  // Replayed older partial fill with larger leaves must not inflate.
  EXPECT_TRUE(manager_.OnExecReport(
      MakeFill(Side::kBuy, 700, request_id, 100, 10, 8, 15), 15));
  const mm::QuoteSlotSnapshot& slot = manager_.slot(Side::kBuy);
  EXPECT_EQ(slot.state, SlotState::kLive);
  EXPECT_EQ(slot.leaves_qty, 3);
  EXPECT_EQ(manager_.non_terminal_qty(Side::kBuy), 3);
  EXPECT_EQ(slot.timestamp_ns, 20U);
}

TEST_F(QuoteManagerTest, AckWithZeroOrderIdKeepsPendingNew) {
  mm::QuoteUpdateResult result = manager_.UpdateQuotes(BidTarget(100, 10), 10);
  EXPECT_TRUE(result.sent_bid_new);
  const std::uint64_t request_id = transport_.new_orders[0].request_id;

  result = manager_.UpdateQuotes(mm::QuoteTarget{}, 20);
  EXPECT_FALSE(result.sent_bid_cancel);
  EXPECT_TRUE(manager_.slot(Side::kBuy).cancel_requested);
  EXPECT_TRUE(transport_.cancel_orders.empty());

  // Ack without an order_id cannot bind, so slot stays kPendingNew and the
  // withdrawal intent survives without emitting a cancel for order_id 0.
  EXPECT_TRUE(manager_.OnExecReport(
      MakeAck(Side::kBuy, 0, request_id, 100, 10, 10, 30), 30));
  const mm::QuoteSlotSnapshot& slot = manager_.slot(Side::kBuy);
  EXPECT_EQ(slot.state, SlotState::kPendingNew);
  EXPECT_EQ(slot.order_id, 0U);
  EXPECT_TRUE(slot.cancel_requested);
  EXPECT_EQ(slot.leaves_qty, 10);
  EXPECT_EQ(slot.timestamp_ns, 30U);
  EXPECT_TRUE(transport_.cancel_orders.empty());

  // A later Ack carrying the order_id completes the transition and emits the
  // deferred cancel.
  EXPECT_TRUE(manager_.OnExecReport(
      MakeAck(Side::kBuy, 700, request_id, 100, 10, 10, 40), 40));
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingCancel);
  EXPECT_EQ(manager_.slot(Side::kBuy).order_id, 700U);
  EXPECT_EQ(manager_.slot(Side::kBuy).cancel_request_id, 2U);
  ASSERT_EQ(transport_.cancel_orders.size(), 1U);
  EXPECT_EQ(transport_.cancel_orders[0].order_id, 700U);
}

TEST_F(QuoteManagerTest, CancelRejectRacingWithCanceledIsNoOp) {
  QuoteAndAck(Side::kBuy, 100, 10, 700, 10);
  mm::QuoteUpdateResult result = manager_.UpdateQuotes(mm::QuoteTarget{}, 20);
  EXPECT_TRUE(result.sent_bid_cancel);
  ASSERT_EQ(transport_.cancel_orders.size(), 1U);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingCancel);

  EXPECT_TRUE(manager_.OnExecReport(
      MakeCanceled(Side::kBuy, 700, 1, 100, 10, 30), 30));
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kIdle);

  EXPECT_FALSE(manager_.OnReject(
      MakeReject(CmdType::kCancelOrder, Side::kBuy, 2, 700), 40));
  const mm::QuoteSlotSnapshot& slot = manager_.slot(Side::kBuy);
  EXPECT_EQ(slot.state, SlotState::kIdle);
  EXPECT_EQ(slot.order_id, 0U);
  EXPECT_EQ(slot.cancel_request_id, 0U);
  EXPECT_EQ(transport_.cancel_orders.size(), 1U);
}

TEST_F(QuoteManagerTest, CanceledWhilePendingNewResetsWithoutCancel) {
  mm::QuoteUpdateResult result = manager_.UpdateQuotes(BidTarget(100, 10), 10);
  EXPECT_TRUE(result.sent_bid_new);
  const std::uint64_t request_id = transport_.new_orders[0].request_id;

  result = manager_.UpdateQuotes(mm::QuoteTarget{}, 20);
  EXPECT_FALSE(result.sent_bid_cancel);
  EXPECT_TRUE(manager_.slot(Side::kBuy).cancel_requested);

  EXPECT_TRUE(manager_.OnExecReport(
      MakeCanceled(Side::kBuy, 700, request_id, 100, 10, 30), 30));
  const mm::QuoteSlotSnapshot& slot = manager_.slot(Side::kBuy);
  EXPECT_EQ(slot.state, SlotState::kIdle);
  EXPECT_FALSE(slot.cancel_requested);
  EXPECT_EQ(slot.request_id, 0U);
  EXPECT_EQ(slot.order_id, 0U);
  EXPECT_TRUE(transport_.cancel_orders.empty());
}

TEST_F(QuoteManagerTest, CancelAllPendingCancelRejectPreservesRetryIntent) {
  QuoteAndAck(Side::kBuy, 100, 10, 700, 10);
  mm::QuoteUpdateResult result = manager_.UpdateQuotes(mm::QuoteTarget{}, 20);
  EXPECT_TRUE(result.sent_bid_cancel);
  ASSERT_EQ(transport_.cancel_orders.size(), 1U);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingCancel);
  EXPECT_EQ(manager_.slot(Side::kBuy).cancel_request_id, 2U);
  EXPECT_FALSE(manager_.slot(Side::kBuy).cancel_requested);

  // CancelAll while kPendingCancel records withdrawal intent without sending
  // another cancel.
  result = manager_.CancelAll(30);
  EXPECT_FALSE(result.sent_bid_cancel);
  EXPECT_EQ(transport_.cancel_orders.size(), 1U);
  EXPECT_TRUE(manager_.slot(Side::kBuy).cancel_requested);

  EXPECT_TRUE(manager_.OnReject(
      MakeReject(CmdType::kCancelOrder, Side::kBuy, 2, 700), 40));
  const mm::QuoteSlotSnapshot& rolled_back = manager_.slot(Side::kBuy);
  EXPECT_EQ(rolled_back.state, SlotState::kLive);
  EXPECT_EQ(rolled_back.cancel_request_id, 0U);
  EXPECT_TRUE(rolled_back.cancel_requested);

  // Next retry cancels even though the target matches the live quote.
  result = manager_.UpdateQuotes(BidTarget(100, 10), 50);
  EXPECT_TRUE(result.sent_bid_cancel);
  ASSERT_EQ(transport_.cancel_orders.size(), 2U);
  EXPECT_EQ(transport_.cancel_orders[1].request_id, 3U);
  EXPECT_EQ(transport_.cancel_orders[1].order_id, 700U);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingCancel);
  EXPECT_EQ(manager_.slot(Side::kBuy).cancel_request_id, 3U);
  EXPECT_FALSE(manager_.slot(Side::kBuy).cancel_requested);
}

TEST_F(QuoteManagerTest, ClientOrderIdIsDeterministicHex) {
  const auto id_one = mm::QuoteManager::MakeClientOrderId(1);
  const std::string one(id_one.begin(), id_one.end());
  EXPECT_EQ(one, "0000000000000001");

  const auto id_26 = mm::QuoteManager::MakeClientOrderId(26);
  const std::string twenty_six(id_26.begin(), id_26.end());
  EXPECT_EQ(twenty_six, "000000000000001a");

  const auto id_max = mm::QuoteManager::MakeClientOrderId(
      std::numeric_limits<std::uint64_t>::max());
  const std::string max_str(id_max.begin(), id_max.end());
  EXPECT_EQ(max_str, "ffffffffffffffff");
  EXPECT_EQ(max_str.size(), gateway::wire::kClientOrderIdBytes);
}

}  // namespace
