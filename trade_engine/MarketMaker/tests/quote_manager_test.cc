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
using gateway::wire::ResendRequestMessage;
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
  bool SendResendRequest(const ResendRequestMessage& message) override {
    resend_requests.push_back(message);
    return accept_resend_requests;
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
  std::vector<ResendRequestMessage> resend_requests;
  bool accept_new_orders{true};
  bool accept_cancel_orders{true};
  bool accept_resend_requests{true};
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

using SeqStatus = mm::SequencedReportStatus;
using Recovery = mm::RecoveryState;

class QuoteManagerRecoveryTest : public ::testing::Test {
 protected:
  QuoteManagerRecoveryTest()
      : manager_(mm::QuoteManagerConfig{
                     .symbol_id = kSymbol,
                     .account_id = kAccount,
                     .session_id = kSession,
                     .cancel_open_on_complete = false,
                 },
                 transport_) {}

  std::uint64_t QuoteLive(Side side, Price price, Qty qty,
                          std::uint64_t order_id, std::uint64_t sequence,
                          std::uint64_t now = 10) {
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
    EXPECT_EQ(manager_.OnExecReport(
                  MakeAck(side, order_id, order.request_id, price, qty, qty,
                          now),
                  sequence, now),
              SeqStatus::kApplied);
    EXPECT_EQ(manager_.slot(side).state, SlotState::kLive);
    EXPECT_EQ(manager_.last_inbound_sequence(), sequence);
    return order.request_id;
  }

  static constexpr std::uint64_t kSession = 77;
  StubTransport transport_;
  mm::QuoteManager manager_;
};

TEST_F(QuoteManagerRecoveryTest, DuplicateSequenceReportIgnored) {
  const std::uint64_t request_id = QuoteLive(Side::kBuy, 100, 10, 700, 1);
  ASSERT_NE(request_id, 0U);
  ASSERT_EQ(manager_.last_inbound_sequence(), 1U);

  EXPECT_EQ(manager_.OnExecReport(
                MakeCanceled(Side::kBuy, 700, request_id, 100, 10), 1, 20),
            SeqStatus::kDuplicate);
  EXPECT_EQ(manager_.last_inbound_sequence(), 1U);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kLive);
  EXPECT_EQ(manager_.slot(Side::kBuy).order_id, 700U);
  EXPECT_EQ(manager_.slot(Side::kBuy).leaves_qty, 10);
  EXPECT_TRUE(transport_.resend_requests.empty());

  EXPECT_EQ(manager_.OnExecReport(
                MakeFill(Side::kBuy, 700, request_id, 100, 10, 4), 1, 21),
            SeqStatus::kDuplicate);
  EXPECT_EQ(manager_.slot(Side::kBuy).leaves_qty, 10);
}

TEST_F(QuoteManagerRecoveryTest, GapTriggersResendAndBlocksNewQuotes) {
  const std::uint64_t request_id = QuoteLive(Side::kBuy, 100, 10, 700, 1);
  ASSERT_NE(request_id, 0U);

  const ExecReportMessage gap_report =
      MakeFill(Side::kBuy, 700, request_id, 100, 10, 6, 20);
  EXPECT_EQ(manager_.OnExecReport(gap_report, 3, 20), SeqStatus::kGapDetected);
  EXPECT_EQ(manager_.last_inbound_sequence(), 1U);
  EXPECT_EQ(manager_.slot(Side::kBuy).leaves_qty, 10);
  EXPECT_EQ(manager_.recovery_state(), Recovery::kResending);
  EXPECT_TRUE(manager_.resend_in_flight());
  EXPECT_FALSE(manager_.IsReadyToQuote());
  ASSERT_EQ(transport_.resend_requests.size(), 1U);
  EXPECT_EQ(transport_.resend_requests[0].session_id, kSession);
  EXPECT_EQ(transport_.resend_requests[0].begin_sequence, 2U);
  EXPECT_EQ(transport_.resend_requests[0].end_sequence, 2U);
  EXPECT_EQ(transport_.resend_requests[0].timestamp_ns, 20U);

  // Same gap is already covered: no duplicate resend request.
  EXPECT_EQ(manager_.OnExecReport(gap_report, 3, 21), SeqStatus::kGapDetected);
  EXPECT_EQ(transport_.resend_requests.size(), 1U);

  // Quoting is blocked while resending.
  const std::size_t new_before = transport_.new_orders.size();
  const std::size_t cancel_before = transport_.cancel_orders.size();
  const mm::QuoteUpdateResult result =
      manager_.UpdateQuotes(BothTargets(100, 5, 101, 5), 22);
  EXPECT_FALSE(result.sent_bid_new);
  EXPECT_FALSE(result.sent_ask_new);
  EXPECT_FALSE(result.sent_bid_cancel);
  EXPECT_FALSE(result.sent_ask_cancel);
  EXPECT_EQ(transport_.new_orders.size(), new_before);
  EXPECT_EQ(transport_.cancel_orders.size(), cancel_before);

  // A wider gap extends the resend range.
  EXPECT_EQ(manager_.OnExecReport(gap_report, 4, 23), SeqStatus::kGapDetected);
  ASSERT_EQ(transport_.resend_requests.size(), 2U);
  EXPECT_EQ(transport_.resend_requests[1].begin_sequence, 2U);
  EXPECT_EQ(transport_.resend_requests[1].end_sequence, 3U);
}

TEST_F(QuoteManagerRecoveryTest,
       ReplayMissingReportsConvergesAndResumesQuoting) {
  const mm::QuoteUpdateResult quote =
      manager_.UpdateQuotes(BothTargets(100, 10, 101, 10), 10);
  EXPECT_TRUE(quote.sent_bid_new);
  EXPECT_TRUE(quote.sent_ask_new);
  ASSERT_EQ(transport_.new_orders.size(), 2U);
  const std::uint64_t bid_request = transport_.new_orders[0].request_id;
  const std::uint64_t ask_request = transport_.new_orders[1].request_id;

  EXPECT_EQ(manager_.OnExecReport(
                MakeAck(Side::kBuy, 700, bid_request, 100, 10, 10, 10), 1, 10),
            SeqStatus::kApplied);
  EXPECT_EQ(manager_.OnExecReport(
                MakeAck(Side::kSell, 800, ask_request, 101, 10, 10, 10), 2, 10),
            SeqStatus::kApplied);
  ASSERT_EQ(manager_.last_inbound_sequence(), 2U);

  // Seq 5 arrives before 3 and 4.
  const ExecReportMessage cancel_bid =
      MakeCanceled(Side::kBuy, 700, bid_request, 100, 10, 30);
  EXPECT_EQ(manager_.OnExecReport(cancel_bid, 5, 30),
            SeqStatus::kGapDetected);
  ASSERT_EQ(transport_.resend_requests.size(), 1U);
  EXPECT_EQ(transport_.resend_requests[0].begin_sequence, 3U);
  EXPECT_EQ(transport_.resend_requests[0].end_sequence, 4U);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kLive);
  EXPECT_EQ(manager_.slot(Side::kSell).state, SlotState::kLive);

  // Replay seq 3: partial fill on bid.
  EXPECT_EQ(
      manager_.OnExecReport(
          MakeFill(Side::kBuy, 700, bid_request, 100, 10, 4, 20), 3, 31),
      SeqStatus::kApplied);
  EXPECT_EQ(manager_.last_inbound_sequence(), 3U);
  EXPECT_EQ(manager_.slot(Side::kBuy).leaves_qty, 4);
  EXPECT_EQ(manager_.recovery_state(), Recovery::kResending);

  // Replay seq 4: cancel on ask reaches resend_end_sequence_ -> kNormal.
  EXPECT_EQ(
      manager_.OnExecReport(MakeCanceled(Side::kSell, 800, ask_request, 101, 10,
                                         20),
                            4, 32),
      SeqStatus::kApplied);
  EXPECT_EQ(manager_.last_inbound_sequence(), 4U);
  EXPECT_EQ(manager_.slot(Side::kSell).state, SlotState::kIdle);
  EXPECT_FALSE(manager_.resend_in_flight());
  EXPECT_EQ(manager_.recovery_state(), Recovery::kNormal);
  EXPECT_TRUE(manager_.IsReadyToQuote());

  // Live seq 5 now applies and clears the bid slot.
  EXPECT_EQ(manager_.OnExecReport(cancel_bid, 5, 33), SeqStatus::kApplied);
  EXPECT_EQ(manager_.last_inbound_sequence(), 5U);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kIdle);
  EXPECT_EQ(manager_.slot(Side::kSell).state, SlotState::kIdle);
  EXPECT_EQ(manager_.non_terminal_qty(Side::kBuy), 0);
  EXPECT_EQ(manager_.non_terminal_qty(Side::kSell), 0);

  const mm::QuoteUpdateResult requote =
      manager_.UpdateQuotes(BothTargets(99, 5, 102, 5), 40);
  EXPECT_TRUE(requote.sent_bid_new);
  EXPECT_TRUE(requote.sent_ask_new);
}

TEST_F(QuoteManagerRecoveryTest,
       DisconnectReconnectReplayConvergesWithoutOrphans) {
  const mm::QuoteUpdateResult quote =
      manager_.UpdateQuotes(BothTargets(100, 10, 101, 10), 10);
  EXPECT_TRUE(quote.sent_bid_new);
  EXPECT_TRUE(quote.sent_ask_new);
  ASSERT_EQ(transport_.new_orders.size(), 2U);
  const std::uint64_t bid_request = transport_.new_orders[0].request_id;
  const std::uint64_t ask_request = transport_.new_orders[1].request_id;
  ASSERT_EQ(manager_.OnExecReport(
                MakeAck(Side::kBuy, 700, bid_request, 100, 10, 10, 10), 1, 10),
            SeqStatus::kApplied);
  ASSERT_EQ(manager_.OnExecReport(
                MakeAck(Side::kSell, 800, ask_request, 101, 10, 10, 10), 2, 10),
            SeqStatus::kApplied);

  manager_.OnDisconnected(50);
  EXPECT_EQ(manager_.recovery_state(), Recovery::kDisconnected);
  EXPECT_FALSE(manager_.resend_in_flight());
  EXPECT_FALSE(manager_.IsReadyToQuote());

  const std::size_t new_before = transport_.new_orders.size();
  const std::size_t cancel_before = transport_.cancel_orders.size();
  const mm::QuoteUpdateResult blocked =
      manager_.UpdateQuotes(BothTargets(99, 5, 102, 5), 51);
  EXPECT_FALSE(blocked.sent_bid_new);
  EXPECT_FALSE(blocked.sent_ask_new);
  EXPECT_FALSE(blocked.sent_bid_cancel);
  EXPECT_FALSE(blocked.sent_ask_cancel);
  EXPECT_EQ(transport_.new_orders.size(), new_before);
  EXPECT_EQ(transport_.cancel_orders.size(), cancel_before);

  const mm::QuoteUpdateResult blocked_cancel =
      manager_.CancelSide(Side::kBuy, 52);
  EXPECT_FALSE(blocked_cancel.sent_bid_cancel);
  EXPECT_EQ(transport_.cancel_orders.size(), cancel_before);

  EXPECT_TRUE(manager_.OnReconnected(100, 4));
  EXPECT_EQ(manager_.recovery_state(), Recovery::kResending);
  EXPECT_TRUE(manager_.resend_in_flight());
  ASSERT_EQ(transport_.resend_requests.size(), 1U);
  EXPECT_EQ(transport_.resend_requests[0].session_id, kSession);
  EXPECT_EQ(transport_.resend_requests[0].begin_sequence, 3U);
  EXPECT_EQ(transport_.resend_requests[0].end_sequence, 4U);
  EXPECT_EQ(transport_.resend_requests[0].timestamp_ns, 100U);

  // Still blocked until replay completes.
  const mm::QuoteUpdateResult blocked_while_resending =
      manager_.UpdateQuotes(BothTargets(98, 5, 103, 5), 101);
  EXPECT_FALSE(blocked_while_resending.sent_bid_new);
  EXPECT_FALSE(blocked_while_resending.sent_ask_new);

  // Replay seq 3: bid fully filled.
  EXPECT_EQ(manager_.OnExecReport(
                MakeFill(Side::kBuy, 700, bid_request, 100, 10, 0, 60), 3,
                102),
            SeqStatus::kApplied);
  EXPECT_EQ(manager_.last_inbound_sequence(), 3U);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kIdle);
  EXPECT_EQ(manager_.recovery_state(), Recovery::kResending);

  // Replay seq 4: ask canceled.
  EXPECT_EQ(manager_.OnExecReport(
                MakeCanceled(Side::kSell, 800, ask_request, 101, 10, 60), 4,
                103),
            SeqStatus::kApplied);
  EXPECT_EQ(manager_.last_inbound_sequence(), 4U);
  EXPECT_EQ(manager_.recovery_state(), Recovery::kNormal);
  EXPECT_FALSE(manager_.resend_in_flight());
  EXPECT_TRUE(manager_.IsReadyToQuote());

  // Exact convergence: no orphan non-terminal orders remain.
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kIdle);
  EXPECT_EQ(manager_.slot(Side::kSell).state, SlotState::kIdle);
  EXPECT_EQ(manager_.non_terminal_qty(Side::kBuy), 0);
  EXPECT_EQ(manager_.non_terminal_qty(Side::kSell), 0);

  const std::size_t new_after_replay = transport_.new_orders.size();
  const mm::QuoteUpdateResult requote =
      manager_.UpdateQuotes(BothTargets(98, 5, 103, 5), 104);
  EXPECT_TRUE(requote.sent_bid_new);
  EXPECT_TRUE(requote.sent_ask_new);
  EXPECT_EQ(transport_.new_orders.size(), new_after_replay + 2);
}

TEST_F(QuoteManagerRecoveryTest, OpenEndedResendRequiresCompleteResend) {
  const std::uint64_t request_id = QuoteLive(Side::kBuy, 100, 10, 700, 1);
  ASSERT_NE(request_id, 0U);
  manager_.OnDisconnected(50);
  EXPECT_TRUE(manager_.OnReconnected(100, 0));
  EXPECT_EQ(manager_.recovery_state(), Recovery::kResending);
  ASSERT_EQ(transport_.resend_requests.size(), 1U);
  EXPECT_EQ(transport_.resend_requests[0].begin_sequence, 2U);
  EXPECT_EQ(transport_.resend_requests[0].end_sequence, 0U);

  // An open-ended resend is not auto-completed by replay traffic.
  EXPECT_EQ(manager_.OnExecReport(
                MakeAck(Side::kBuy, 700, request_id, 100, 10, 10, 70), 2, 101),
            SeqStatus::kApplied);
  EXPECT_EQ(manager_.last_inbound_sequence(), 2U);
  EXPECT_EQ(manager_.recovery_state(), Recovery::kResending);
  EXPECT_TRUE(manager_.resend_in_flight());

  manager_.CompleteResend(102);
  EXPECT_EQ(manager_.recovery_state(), Recovery::kNormal);
  EXPECT_FALSE(manager_.resend_in_flight());
  EXPECT_TRUE(manager_.IsReadyToQuote());
  // cancel_open_on_complete is false: live order is left untouched.
  EXPECT_TRUE(transport_.cancel_orders.empty());
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kLive);
}

TEST_F(QuoteManagerRecoveryTest,
       CompleteResendWithSafetyNetCancelsRemainingLiveOrders) {
  StubTransport transport;
  mm::QuoteManager manager(
      mm::QuoteManagerConfig{
          .symbol_id = kSymbol,
          .account_id = kAccount,
          .session_id = kSession,
          .cancel_open_on_complete = true,
      },
      transport);

  const mm::QuoteUpdateResult quote =
      manager.UpdateQuotes(BothTargets(100, 10, 101, 10), 10);
  EXPECT_TRUE(quote.sent_bid_new);
  EXPECT_TRUE(quote.sent_ask_new);
  ASSERT_EQ(transport.new_orders.size(), 2U);
  const std::uint64_t bid_request = transport.new_orders[0].request_id;
  const std::uint64_t ask_request = transport.new_orders[1].request_id;
  ASSERT_EQ(manager.OnExecReport(
                MakeAck(Side::kBuy, 700, bid_request, 100, 10, 10, 10), 1, 10),
            SeqStatus::kApplied);
  ASSERT_EQ(manager.OnExecReport(
                MakeAck(Side::kSell, 800, ask_request, 101, 10, 10, 10), 2, 10),
            SeqStatus::kApplied);

  manager.OnDisconnected(50);
  EXPECT_TRUE(manager.OnReconnected(100, 0));
  EXPECT_EQ(manager.recovery_state(), Recovery::kResending);
  ASSERT_EQ(transport.resend_requests.size(), 1U);
  EXPECT_EQ(transport.resend_requests[0].begin_sequence, 3U);
  EXPECT_EQ(transport.resend_requests[0].end_sequence, 0U);

  manager.CompleteResend(110);
  EXPECT_EQ(manager.recovery_state(), Recovery::kNormal);
  EXPECT_FALSE(manager.resend_in_flight());
  ASSERT_EQ(transport.cancel_orders.size(), 2U);
  EXPECT_EQ(transport.cancel_orders[0].order_id, 700U);
  EXPECT_EQ(transport.cancel_orders[1].order_id, 800U);
  EXPECT_EQ(manager.slot(Side::kBuy).state, SlotState::kPendingCancel);
  EXPECT_EQ(manager.slot(Side::kSell).state, SlotState::kPendingCancel);
}

TEST_F(QuoteManagerRecoveryTest, SequencedRejectDuplicateGapAndContiguous) {
  const mm::QuoteUpdateResult bid_quote =
      manager_.UpdateQuotes(BidTarget(100, 10), 10);
  ASSERT_TRUE(bid_quote.sent_bid_new);
  ASSERT_EQ(transport_.new_orders.size(), 1U);
  const std::uint64_t bid_request = transport_.new_orders[0].request_id;

  const RejectMessage bid_reject =
      MakeReject(CmdType::kNewOrder, Side::kBuy, bid_request, 0);
  EXPECT_EQ(manager_.OnReject(bid_reject, 1, 10), SeqStatus::kApplied);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kIdle);
  EXPECT_EQ(manager_.last_inbound_sequence(), 1U);

  const mm::QuoteUpdateResult ask_quote =
      manager_.UpdateQuotes(AskTarget(101, 10), 20);
  ASSERT_TRUE(ask_quote.sent_ask_new);
  ASSERT_EQ(transport_.new_orders.size(), 2U);
  const std::uint64_t ask_request = transport_.new_orders[1].request_id;

  const RejectMessage ask_reject =
      MakeReject(CmdType::kNewOrder, Side::kSell, ask_request, 0);

  // Duplicate sequence does not mutate the pending ask slot.
  EXPECT_EQ(manager_.OnReject(ask_reject, 1, 21), SeqStatus::kDuplicate);
  EXPECT_EQ(manager_.slot(Side::kSell).state, SlotState::kPendingNew);
  EXPECT_EQ(manager_.slot(Side::kSell).request_id, ask_request);
  EXPECT_EQ(manager_.last_inbound_sequence(), 1U);

  // Gap triggers ResendRequest(begin=2, end=2).
  EXPECT_EQ(manager_.OnReject(ask_reject, 3, 22), SeqStatus::kGapDetected);
  EXPECT_EQ(manager_.slot(Side::kSell).state, SlotState::kPendingNew);
  EXPECT_EQ(manager_.last_inbound_sequence(), 1U);
  EXPECT_EQ(manager_.recovery_state(), Recovery::kResending);
  ASSERT_EQ(transport_.resend_requests.size(), 1U);
  EXPECT_EQ(transport_.resend_requests[0].begin_sequence, 2U);
  EXPECT_EQ(transport_.resend_requests[0].end_sequence, 2U);

  // Replay of seq 2 applies and completes the resend.
  EXPECT_EQ(manager_.OnReject(ask_reject, 2, 23), SeqStatus::kApplied);
  EXPECT_EQ(manager_.slot(Side::kSell).state, SlotState::kIdle);
  EXPECT_EQ(manager_.last_inbound_sequence(), 2U);
  EXPECT_EQ(manager_.recovery_state(), Recovery::kNormal);
  EXPECT_FALSE(manager_.resend_in_flight());

  // sequence == 0 falls back to the non-sequenced reject path.
  const RejectMessage unmatched_reject =
      MakeReject(CmdType::kNewOrder, Side::kBuy, 999, 0);
  EXPECT_EQ(manager_.OnReject(unmatched_reject, 0, 24),
            SeqStatus::kIgnoredUnmatched);
  EXPECT_EQ(manager_.last_inbound_sequence(), 2U);
}

TEST_F(QuoteManagerRecoveryTest, ResendRequestFailureStaysDisconnected) {
  const std::uint64_t request_id = QuoteLive(Side::kBuy, 100, 10, 700, 1);
  ASSERT_NE(request_id, 0U);
  manager_.OnDisconnected(50);

  transport_.accept_resend_requests = false;
  EXPECT_FALSE(manager_.OnReconnected(100, 2));
  EXPECT_EQ(manager_.recovery_state(), Recovery::kDisconnected);
  EXPECT_FALSE(manager_.resend_in_flight());
  EXPECT_FALSE(manager_.IsReadyToQuote());
  ASSERT_EQ(transport_.resend_requests.size(), 1U);
  EXPECT_EQ(transport_.resend_requests[0].session_id, kSession);
  EXPECT_EQ(transport_.resend_requests[0].begin_sequence, 2U);
  EXPECT_EQ(transport_.resend_requests[0].end_sequence, 2U);
  EXPECT_EQ(transport_.resend_requests[0].timestamp_ns, 100U);

  const std::size_t new_before = transport_.new_orders.size();
  const mm::QuoteUpdateResult blocked =
      manager_.UpdateQuotes(BothTargets(99, 5, 102, 5), 101);
  EXPECT_FALSE(blocked.sent_bid_new);
  EXPECT_FALSE(blocked.sent_ask_new);
  EXPECT_EQ(transport_.new_orders.size(), new_before);

  transport_.accept_resend_requests = true;
  EXPECT_TRUE(manager_.OnReconnected(110, 2));
  EXPECT_EQ(manager_.recovery_state(), Recovery::kResending);
  EXPECT_TRUE(manager_.resend_in_flight());
  ASSERT_EQ(transport_.resend_requests.size(), 2U);
  EXPECT_EQ(transport_.resend_requests[1].timestamp_ns, 110U);
}

TEST_F(QuoteManagerRecoveryTest, SessionSequenceTracksNonExecMessages) {
  manager_.OnSessionSequence(1, 10);
  EXPECT_EQ(manager_.last_inbound_sequence(), 1U);
  EXPECT_EQ(manager_.recovery_state(), Recovery::kNormal);

  // Duplicate is ignored.
  manager_.OnSessionSequence(1, 11);
  EXPECT_EQ(manager_.last_inbound_sequence(), 1U);
  EXPECT_TRUE(transport_.resend_requests.empty());

  // Gap triggers ResendRequest(begin=2, end=2).
  manager_.OnSessionSequence(3, 12);
  EXPECT_EQ(manager_.last_inbound_sequence(), 1U);
  EXPECT_EQ(manager_.recovery_state(), Recovery::kResending);
  ASSERT_EQ(transport_.resend_requests.size(), 1U);
  EXPECT_EQ(transport_.resend_requests[0].begin_sequence, 2U);
  EXPECT_EQ(transport_.resend_requests[0].end_sequence, 2U);

  // Replay of the missing sequence completes the resend range.
  manager_.OnSessionSequence(2, 13);
  EXPECT_EQ(manager_.last_inbound_sequence(), 2U);
  EXPECT_EQ(manager_.recovery_state(), Recovery::kNormal);
  EXPECT_FALSE(manager_.resend_in_flight());

  // The redelivered live sequence then advances normally.
  manager_.OnSessionSequence(3, 14);
  EXPECT_EQ(manager_.last_inbound_sequence(), 3U);
}

TEST_F(QuoteManagerRecoveryTest,
       SequencedReportsReturnNotReadyWhileDisconnected) {
  const std::uint64_t request_id = QuoteLive(Side::kBuy, 100, 10, 700, 1);
  ASSERT_NE(request_id, 0U);
  manager_.OnDisconnected(50);

  EXPECT_EQ(manager_.OnExecReport(
                MakeAck(Side::kBuy, 700, request_id, 100, 10, 10, 60), 2, 60),
            SeqStatus::kNotReady);
  EXPECT_EQ(manager_.OnReject(
                MakeReject(CmdType::kNewOrder, Side::kBuy, request_id, 0), 2,
                60),
            SeqStatus::kNotReady);
  EXPECT_EQ(manager_.last_inbound_sequence(), 1U);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kLive);
}

TEST_F(QuoteManagerRecoveryTest, ZeroSequenceDelegatesToUnsequencedPath) {
  const mm::QuoteUpdateResult quote =
      manager_.UpdateQuotes(BidTarget(100, 10), 10);
  ASSERT_TRUE(quote.sent_bid_new);
  ASSERT_EQ(transport_.new_orders.size(), 1U);
  const NewOrderMessage& order = transport_.new_orders.back();

  EXPECT_EQ(manager_.OnExecReport(
                MakeAck(Side::kBuy, 700, order.request_id, 100, 10, 10, 10),
                0, 10),
            SeqStatus::kApplied);
  EXPECT_EQ(manager_.last_inbound_sequence(), 0U);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kLive);

  EXPECT_EQ(manager_.OnExecReport(
                MakeAck(Side::kBuy, 999, 999, 100, 10, 10, 11), 0, 11),
            SeqStatus::kIgnoredUnmatched);
  EXPECT_EQ(manager_.last_inbound_sequence(), 0U);
}

TEST_F(QuoteManagerRecoveryTest, TrackSequenceResendFailureKeepsBlocking) {
  const std::uint64_t request_id = QuoteLive(Side::kBuy, 100, 10, 700, 1);
  ASSERT_NE(request_id, 0U);

  // Initial gap from kNormal with a failing transport still enters kResending
  // and blocks quoting, leaving the range retryable.
  transport_.accept_resend_requests = false;
  EXPECT_EQ(manager_.OnExecReport(
                MakeFill(Side::kBuy, 700, request_id, 100, 10, 6, 20), 3, 20),
            SeqStatus::kGapDetected);
  EXPECT_EQ(manager_.recovery_state(), Recovery::kResending);
  EXPECT_FALSE(manager_.resend_in_flight());
  EXPECT_FALSE(manager_.IsReadyToQuote());
  EXPECT_EQ(manager_.last_inbound_sequence(), 1U);
  ASSERT_EQ(transport_.resend_requests.size(), 1U);
  EXPECT_EQ(transport_.resend_requests[0].begin_sequence, 2U);
  EXPECT_EQ(transport_.resend_requests[0].end_sequence, 2U);

  const std::size_t new_before = transport_.new_orders.size();
  const std::size_t cancel_before = transport_.cancel_orders.size();
  const mm::QuoteUpdateResult blocked =
      manager_.UpdateQuotes(BothTargets(99, 5, 102, 5), 21);
  EXPECT_FALSE(blocked.sent_bid_new);
  EXPECT_FALSE(blocked.sent_ask_new);
  EXPECT_FALSE(blocked.sent_bid_cancel);
  EXPECT_FALSE(blocked.sent_ask_cancel);
  EXPECT_EQ(transport_.new_orders.size(), new_before);
  EXPECT_EQ(transport_.cancel_orders.size(), cancel_before);

  // Retry succeeds and starts an in-flight range of 2..2.
  transport_.accept_resend_requests = true;
  EXPECT_EQ(manager_.OnExecReport(
                MakeFill(Side::kBuy, 700, request_id, 100, 10, 6, 22), 3, 22),
            SeqStatus::kGapDetected);
  EXPECT_EQ(manager_.recovery_state(), Recovery::kResending);
  EXPECT_TRUE(manager_.resend_in_flight());
  ASSERT_EQ(transport_.resend_requests.size(), 2U);
  EXPECT_EQ(transport_.resend_requests[1].begin_sequence, 2U);
  EXPECT_EQ(transport_.resend_requests[1].end_sequence, 2U);

  // Widening the in-flight range fails: range widens to 2..4 and remains
  // kResending after replaying only seq 2.
  transport_.accept_resend_requests = false;
  EXPECT_EQ(manager_.OnExecReport(
                MakeFill(Side::kBuy, 700, request_id, 100, 10, 6, 23), 5, 23),
            SeqStatus::kGapDetected);
  EXPECT_EQ(manager_.recovery_state(), Recovery::kResending);
  EXPECT_FALSE(manager_.resend_in_flight());
  ASSERT_EQ(transport_.resend_requests.size(), 3U);
  EXPECT_EQ(transport_.resend_requests[2].begin_sequence, 2U);
  EXPECT_EQ(transport_.resend_requests[2].end_sequence, 4U);

  EXPECT_EQ(manager_.OnExecReport(
                MakeFill(Side::kBuy, 700, request_id, 100, 10, 6, 24), 2, 24),
            SeqStatus::kApplied);
  EXPECT_EQ(manager_.last_inbound_sequence(), 2U);
  EXPECT_EQ(manager_.recovery_state(), Recovery::kResending);
  EXPECT_FALSE(manager_.resend_in_flight());
  EXPECT_FALSE(manager_.IsReadyToQuote());
}

TEST_F(QuoteManagerRecoveryTest, ReconnectWithNoMissedSequencesGoesNormal) {
  const std::uint64_t bid_request = QuoteLive(Side::kBuy, 100, 10, 700, 1);
  ASSERT_NE(bid_request, 0U);
  const std::uint64_t ask_request = QuoteLive(Side::kSell, 101, 10, 800, 2);
  ASSERT_NE(ask_request, 0U);
  ASSERT_EQ(manager_.last_inbound_sequence(), 2U);

  // expected_end_sequence == last_inbound_sequence_.
  manager_.OnDisconnected(50);
  EXPECT_TRUE(manager_.OnReconnected(100, 2));
  EXPECT_EQ(manager_.recovery_state(), Recovery::kNormal);
  EXPECT_FALSE(manager_.resend_in_flight());
  EXPECT_TRUE(manager_.IsReadyToQuote());
  EXPECT_TRUE(transport_.resend_requests.empty());

  // expected_end_sequence < last_inbound_sequence_.
  manager_.OnDisconnected(110);
  EXPECT_TRUE(manager_.OnReconnected(120, 1));
  EXPECT_EQ(manager_.recovery_state(), Recovery::kNormal);
  EXPECT_FALSE(manager_.resend_in_flight());
  EXPECT_TRUE(manager_.IsReadyToQuote());
  EXPECT_TRUE(transport_.resend_requests.empty());
  EXPECT_EQ(manager_.last_inbound_sequence(), 2U);
}

TEST_F(QuoteManagerRecoveryTest, ZeroSequenceReturnsNotReadyWhileDisconnected) {
  const mm::QuoteUpdateResult quote =
      manager_.UpdateQuotes(BidTarget(100, 10), 10);
  ASSERT_TRUE(quote.sent_bid_new);
  ASSERT_EQ(transport_.new_orders.size(), 1U);
  const std::uint64_t request_id = transport_.new_orders[0].request_id;

  // Request withdrawal while kPendingNew, then disconnect.
  const mm::QuoteUpdateResult withdraw =
      manager_.UpdateQuotes(mm::QuoteTarget{}, 20);
  EXPECT_FALSE(withdraw.sent_bid_cancel);
  EXPECT_TRUE(manager_.slot(Side::kBuy).cancel_requested);
  manager_.OnDisconnected(50);

  EXPECT_EQ(manager_.OnExecReport(
                MakeAck(Side::kBuy, 700, request_id, 100, 10, 10, 60), 0, 60),
            SeqStatus::kNotReady);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingNew);
  EXPECT_EQ(manager_.slot(Side::kBuy).order_id, 0U);
  EXPECT_TRUE(transport_.cancel_orders.empty());

  EXPECT_EQ(manager_.OnReject(
                MakeReject(CmdType::kNewOrder, Side::kBuy, request_id, 0), 0,
                61),
            SeqStatus::kNotReady);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingNew);
  EXPECT_EQ(manager_.slot(Side::kBuy).request_id, request_id);
  EXPECT_TRUE(transport_.cancel_orders.empty());
}

TEST_F(QuoteManagerRecoveryTest,
       CancelAllWhileDisconnectedPreservesCancelRequested) {
  const mm::QuoteUpdateResult quote =
      manager_.UpdateQuotes(BothTargets(100, 10, 101, 10), 10);
  ASSERT_TRUE(quote.sent_bid_new);
  ASSERT_TRUE(quote.sent_ask_new);
  manager_.OnDisconnected(50);

  const mm::QuoteUpdateResult cancel = manager_.CancelAll(60);
  EXPECT_FALSE(cancel.sent_bid_cancel);
  EXPECT_FALSE(cancel.sent_ask_cancel);
  EXPECT_FALSE(cancel.sent_bid_new);
  EXPECT_FALSE(cancel.sent_ask_new);
  EXPECT_TRUE(transport_.cancel_orders.empty());
  EXPECT_TRUE(manager_.slot(Side::kBuy).cancel_requested);
  EXPECT_TRUE(manager_.slot(Side::kSell).cancel_requested);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingNew);
  EXPECT_EQ(manager_.slot(Side::kSell).state, SlotState::kPendingNew);
}

TEST_F(QuoteManagerRecoveryTest,
       CompleteResendCancelSendFailurePreservesRetry) {
  StubTransport transport;
  mm::QuoteManager manager(
      mm::QuoteManagerConfig{
          .symbol_id = kSymbol,
          .account_id = kAccount,
          .session_id = kSession,
          .cancel_open_on_complete = true,
      },
      transport);

  const mm::QuoteUpdateResult quote =
      manager.UpdateQuotes(BothTargets(100, 10, 101, 10), 10);
  ASSERT_TRUE(quote.sent_bid_new);
  ASSERT_TRUE(quote.sent_ask_new);
  ASSERT_EQ(transport.new_orders.size(), 2U);
  const std::uint64_t bid_request = transport.new_orders[0].request_id;
  const std::uint64_t ask_request = transport.new_orders[1].request_id;
  ASSERT_EQ(manager.OnExecReport(
                MakeAck(Side::kBuy, 700, bid_request, 100, 10, 10, 10), 1, 10),
            SeqStatus::kApplied);
  ASSERT_EQ(manager.OnExecReport(
                MakeAck(Side::kSell, 800, ask_request, 101, 10, 10, 10), 2, 10),
            SeqStatus::kApplied);

  manager.OnDisconnected(50);
  ASSERT_TRUE(manager.OnReconnected(100, 0));
  ASSERT_EQ(transport.resend_requests.size(), 1U);

  transport.accept_cancel_orders = false;
  manager.CompleteResend(110);
  EXPECT_EQ(manager.recovery_state(), Recovery::kNormal);
  EXPECT_FALSE(manager.resend_in_flight());
  ASSERT_EQ(transport.cancel_orders.size(), 2U);
  EXPECT_EQ(manager.slot(Side::kBuy).state, SlotState::kLive);
  EXPECT_EQ(manager.slot(Side::kSell).state, SlotState::kLive);
  EXPECT_TRUE(manager.slot(Side::kBuy).cancel_requested);
  EXPECT_TRUE(manager.slot(Side::kSell).cancel_requested);

  // Retry with matching target still cancels because cancel_requested is set.
  transport.accept_cancel_orders = true;
  const mm::QuoteUpdateResult retry =
      manager.UpdateQuotes(BothTargets(100, 10, 101, 10), 120);
  EXPECT_TRUE(retry.sent_bid_cancel);
  EXPECT_TRUE(retry.sent_ask_cancel);
  ASSERT_EQ(transport.cancel_orders.size(), 4U);
  EXPECT_EQ(manager.slot(Side::kBuy).state, SlotState::kPendingCancel);
  EXPECT_EQ(manager.slot(Side::kSell).state, SlotState::kPendingCancel);
  EXPECT_FALSE(manager.slot(Side::kBuy).cancel_requested);
  EXPECT_FALSE(manager.slot(Side::kSell).cancel_requested);
}

TEST_F(QuoteManagerRecoveryTest,
       ContiguousUnmatchedReportAdvancesAndCompletesResend) {
  ASSERT_EQ(manager_.last_inbound_sequence(), 0U);
  const ExecReportMessage unmatched =
      MakeAck(Side::kBuy, 999, 999, 100, 10, 10, 20);

  // Gap at seq 3 requests replay of 1..2.
  EXPECT_EQ(manager_.OnExecReport(unmatched, 3, 20), SeqStatus::kGapDetected);
  EXPECT_EQ(manager_.recovery_state(), Recovery::kResending);
  EXPECT_TRUE(manager_.resend_in_flight());
  ASSERT_EQ(transport_.resend_requests.size(), 1U);
  EXPECT_EQ(transport_.resend_requests[0].begin_sequence, 1U);
  EXPECT_EQ(transport_.resend_requests[0].end_sequence, 2U);

  // Unmatched contiguous replay still advances the sequence counter.
  EXPECT_EQ(manager_.OnExecReport(unmatched, 1, 21),
            SeqStatus::kIgnoredUnmatched);
  EXPECT_EQ(manager_.last_inbound_sequence(), 1U);
  EXPECT_EQ(manager_.recovery_state(), Recovery::kResending);

  // Completing the bounded range with an unmatched report returns to kNormal.
  EXPECT_EQ(manager_.OnExecReport(unmatched, 2, 22),
            SeqStatus::kIgnoredUnmatched);
  EXPECT_EQ(manager_.last_inbound_sequence(), 2U);
  EXPECT_EQ(manager_.recovery_state(), Recovery::kNormal);
  EXPECT_FALSE(manager_.resend_in_flight());
  EXPECT_TRUE(manager_.IsReadyToQuote());
}

ExecReportMessage MakePartialFill(Side side, std::uint64_t order_id,
                                  std::uint64_t request_id, Price price,
                                  Qty order_qty, Qty exec_qty, Qty leaves_qty,
                                  std::uint64_t timestamp_ns = 0) {
  return ExecReportMessage{
      .order_id = order_id,
      .request_id = request_id,
      .trade_id = 0,
      .timestamp_ns = timestamp_ns,
      .account_id = kAccount,
      .price = price,
      .qty = order_qty,
      .exec_price = price,
      .exec_qty = exec_qty,
      .leaves_qty = leaves_qty,
      .symbol_id = kSymbol,
      .side = side,
      .order_type = trading::OrderType::kLimit,
      .exec_type = ExecType::kFill,
  };
}

ExecReportMessage WithTradeId(ExecReportMessage report,
                              std::uint64_t trade_id) {
  report.trade_id = trade_id;
  return report;
}

class QuoteManagerInventoryTest : public ::testing::Test {
 protected:
  QuoteManagerInventoryTest()
      : cfg_(MakeConfig()), manager_(cfg_, transport_) {}

  static mm::QuoteManagerConfig MakeConfig() {
    mm::QuoteManagerConfig cfg;
    cfg.symbol_id = kSymbol;
    cfg.account_id = kAccount;
    cfg.max_abs_inventory = 100;
    return cfg;
  }

  StubTransport transport_;
  mm::QuoteManagerConfig cfg_;
  mm::QuoteManager manager_;
};

TEST_F(QuoteManagerInventoryTest, ContinuousBuyFillsNeverBreachHardLimit) {
  constexpr Qty kMax = 100;
  manager_.SetPosition(0);
  EXPECT_EQ(manager_.position(), 0);
  EXPECT_EQ(manager_.RemainingBuyCapacity(), 100);
  EXPECT_EQ(manager_.RemainingSellCapacity(), 100);

  // First quote 60, acknowledged and still resting (non-terminal).
  auto result = manager_.UpdateQuotes(BidTarget(9990, 60), 10);
  EXPECT_TRUE(result.sent_bid_new);
  EXPECT_FALSE(result.blocked_inventory_limit_bid);
  ASSERT_EQ(transport_.new_orders.size(), 1U);
  const std::uint64_t req1 = transport_.new_orders.back().request_id;
  EXPECT_EQ(transport_.new_orders.back().qty, 60);
  ASSERT_TRUE(manager_.OnExecReport(
      MakeAck(Side::kBuy, 1, req1, 9990, 60, 60, 10), 10));
  EXPECT_EQ(manager_.RemainingBuyCapacity(), 40);

  // Full fill: position 60, slot idle.
  ASSERT_TRUE(manager_.OnExecReport(
      MakePartialFill(Side::kBuy, 1, req1, 9990, 60, 60, 0, 11), 11));
  EXPECT_EQ(manager_.position(), 60);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kIdle);
  EXPECT_EQ(manager_.RemainingBuyCapacity(), 40);

  // Next target asks for 60 but only 40 headroom remains -> clamped.
  result = manager_.UpdateQuotes(BidTarget(9990, 60), 20);
  EXPECT_TRUE(result.sent_bid_new);
  EXPECT_FALSE(result.blocked_inventory_limit_bid);
  ASSERT_EQ(transport_.new_orders.size(), 2U);
  const std::uint64_t req2 = transport_.new_orders.back().request_id;
  EXPECT_EQ(transport_.new_orders.back().qty, 40);
  ASSERT_TRUE(manager_.OnExecReport(
      MakeAck(Side::kBuy, 2, req2, 9990, 40, 40, 20), 20));
  EXPECT_EQ(manager_.RemainingBuyCapacity(), 0);
  EXPECT_LE(manager_.position() + manager_.non_terminal_qty(Side::kBuy), kMax);

  // Partial fill 20 of 40: position 80, non-terminal 20, still exactly 100.
  ASSERT_TRUE(manager_.OnExecReport(
      MakePartialFill(Side::kBuy, 2, req2, 9990, 40, 20, 20, 21), 21));
  EXPECT_EQ(manager_.position(), 80);
  EXPECT_EQ(manager_.non_terminal_qty(Side::kBuy), 20);
  EXPECT_EQ(manager_.RemainingBuyCapacity(), 0);
  EXPECT_LE(manager_.position() + manager_.non_terminal_qty(Side::kBuy), kMax);

  // Remaining 20 fills: position 100, capacity 0.
  ASSERT_TRUE(manager_.OnExecReport(
      MakePartialFill(Side::kBuy, 2, req2, 9990, 40, 20, 0, 22), 22));
  EXPECT_EQ(manager_.position(), 100);
  EXPECT_EQ(manager_.non_terminal_qty(Side::kBuy), 0);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kIdle);
  EXPECT_EQ(manager_.RemainingBuyCapacity(), 0);

  // New buy order is blocked: no NewOrder emitted, flag set.
  const std::size_t orders_before = transport_.new_orders.size();
  const auto blocked = manager_.UpdateQuotes(BidTarget(9990, 10), 30);
  EXPECT_FALSE(blocked.sent_bid_new);
  EXPECT_TRUE(blocked.blocked_inventory_limit_bid);
  EXPECT_EQ(transport_.new_orders.size(), orders_before);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kIdle);
}

TEST_F(QuoteManagerInventoryTest, TargetQtyClampedToHeadroomAndBlocked) {
  manager_.SetPosition(95);
  EXPECT_EQ(manager_.RemainingBuyCapacity(), 5);

  const auto clamped = manager_.UpdateQuotes(BidTarget(9990, 25), 10);
  EXPECT_TRUE(clamped.sent_bid_new);
  EXPECT_FALSE(clamped.blocked_inventory_limit_bid);
  ASSERT_EQ(transport_.new_orders.size(), 1U);
  const NewOrderMessage& order = transport_.new_orders[0];
  EXPECT_EQ(order.qty, 5);
  ASSERT_TRUE(manager_.OnExecReport(
      MakeAck(Side::kBuy, 1, order.request_id, 9990, 5, 5, 10), 10));

  ASSERT_TRUE(manager_.OnExecReport(
      MakePartialFill(Side::kBuy, 1, order.request_id, 9990, 5, 5, 0, 11), 11));
  EXPECT_EQ(manager_.position(), 100);
  EXPECT_EQ(manager_.RemainingBuyCapacity(), 0);

  const auto blocked = manager_.UpdateQuotes(BidTarget(9990, 10), 20);
  EXPECT_FALSE(blocked.sent_bid_new);
  EXPECT_TRUE(blocked.blocked_inventory_limit_bid);
  EXPECT_FALSE(blocked.sent_ask_new);
  EXPECT_EQ(transport_.new_orders.size(), 1U);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kIdle);
}

TEST_F(QuoteManagerInventoryTest, SymmetricSellStressNeverBreachHardLimit) {
  constexpr Qty kMax = 100;
  manager_.SetPosition(0);
  EXPECT_EQ(manager_.RemainingSellCapacity(), 100);

  // Sell target 70 sends as-is.
  auto result = manager_.UpdateQuotes(AskTarget(10010, 70), 10);
  EXPECT_TRUE(result.sent_ask_new);
  ASSERT_EQ(transport_.new_orders.size(), 1U);
  const std::uint64_t req1 = transport_.new_orders.back().request_id;
  ASSERT_TRUE(manager_.OnExecReport(
      MakeAck(Side::kSell, 1, req1, 10010, 70, 70, 10), 10));
  EXPECT_EQ(manager_.RemainingSellCapacity(), 30);

  // Full fill -> position -70.
  ASSERT_TRUE(manager_.OnExecReport(
      MakePartialFill(Side::kSell, 1, req1, 10010, 70, 70, 0, 11), 11));
  EXPECT_EQ(manager_.position(), -70);
  EXPECT_EQ(manager_.RemainingSellCapacity(), 30);

  // Sell target 70 clamps to remaining 30.
  result = manager_.UpdateQuotes(AskTarget(10010, 70), 20);
  EXPECT_TRUE(result.sent_ask_new);
  EXPECT_FALSE(result.blocked_inventory_limit_ask);
  ASSERT_EQ(transport_.new_orders.size(), 2U);
  EXPECT_EQ(transport_.new_orders.back().qty, 30);
  const std::uint64_t req2 = transport_.new_orders.back().request_id;
  ASSERT_TRUE(manager_.OnExecReport(
      MakeAck(Side::kSell, 2, req2, 10010, 30, 30, 20), 20));
  EXPECT_EQ(manager_.RemainingSellCapacity(), 0);
  EXPECT_LE(-manager_.position() + manager_.non_terminal_qty(Side::kSell), kMax);

  // Partial fill 10 of 30.
  ASSERT_TRUE(manager_.OnExecReport(
      MakePartialFill(Side::kSell, 2, req2, 10010, 30, 10, 20, 21), 21));
  EXPECT_EQ(manager_.position(), -80);
  EXPECT_EQ(manager_.non_terminal_qty(Side::kSell), 20);
  EXPECT_LE(-manager_.position() + manager_.non_terminal_qty(Side::kSell), kMax);

  // Remaining 20 fills -> position -100.
  ASSERT_TRUE(manager_.OnExecReport(
      MakePartialFill(Side::kSell, 2, req2, 10010, 30, 20, 0, 22), 22));
  EXPECT_EQ(manager_.position(), -100);
  EXPECT_EQ(manager_.RemainingSellCapacity(), 0);

  const std::size_t before = transport_.new_orders.size();
  const auto blocked = manager_.UpdateQuotes(AskTarget(10010, 10), 30);
  EXPECT_FALSE(blocked.sent_ask_new);
  EXPECT_TRUE(blocked.blocked_inventory_limit_ask);
  EXPECT_EQ(transport_.new_orders.size(), before);
}

TEST_F(QuoteManagerInventoryTest, PositionTracksPartialAndFullFills) {
  manager_.SetPosition(25);
  EXPECT_EQ(manager_.position(), 25);
  manager_.SetPosition(-10);
  EXPECT_EQ(manager_.position(), -10);
  manager_.SetPosition(0);

  // Buy order qty 100.
  const auto bid_result = manager_.UpdateQuotes(BidTarget(9990, 100), 10);
  ASSERT_TRUE(bid_result.sent_bid_new);
  const std::uint64_t bid_req = transport_.new_orders.back().request_id;
  ASSERT_TRUE(manager_.OnExecReport(
      MakeAck(Side::kBuy, 1, bid_req, 9990, 100, 100, 10), 10));

  // Incremental partial fills accumulate.
  ASSERT_TRUE(manager_.OnExecReport(
      MakePartialFill(Side::kBuy, 1, bid_req, 9990, 100, 30, 70, 11), 11));
  EXPECT_EQ(manager_.position(), 30);
  ASSERT_TRUE(manager_.OnExecReport(
      MakePartialFill(Side::kBuy, 1, bid_req, 9990, 100, 20, 50, 12), 12));
  EXPECT_EQ(manager_.position(), 50);
  // Full remaining fill updates position before terminal slot reset.
  ASSERT_TRUE(manager_.OnExecReport(
      MakePartialFill(Side::kBuy, 1, bid_req, 9990, 100, 50, 0, 13), 13));
  EXPECT_EQ(manager_.position(), 100);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kIdle);

  // Sell fills decrement position.
  const auto ask_result = manager_.UpdateQuotes(AskTarget(10010, 100), 20);
  ASSERT_TRUE(ask_result.sent_ask_new);
  const std::uint64_t ask_req = transport_.new_orders.back().request_id;
  ASSERT_TRUE(manager_.OnExecReport(
      MakeAck(Side::kSell, 2, ask_req, 10010, 100, 100, 20), 20));
  ASSERT_TRUE(manager_.OnExecReport(
      MakePartialFill(Side::kSell, 2, ask_req, 10010, 100, 40, 60, 21), 21));
  EXPECT_EQ(manager_.position(), 60);
  ASSERT_TRUE(manager_.OnExecReport(
      MakePartialFill(Side::kSell, 2, ask_req, 10010, 100, 60, 0, 22), 22));
  EXPECT_EQ(manager_.position(), 0);
  EXPECT_EQ(manager_.slot(Side::kSell).state, SlotState::kIdle);
}

TEST_F(QuoteManagerInventoryTest, DuplicateSequencedFillNotDoubleCounted) {
  const auto result = manager_.UpdateQuotes(BidTarget(9990, 100), 10);
  ASSERT_TRUE(result.sent_bid_new);
  const std::uint64_t req = transport_.new_orders.back().request_id;
  const ExecReportMessage ack =
      MakeAck(Side::kBuy, 500, req, 9990, 100, 100, 10);
  EXPECT_EQ(manager_.OnExecReport(ack, 1, 10),
            mm::SequencedReportStatus::kApplied);

  const ExecReportMessage fill =
      MakePartialFill(Side::kBuy, 500, req, 9990, 100, 30, 70, 20);
  EXPECT_EQ(manager_.OnExecReport(fill, 2, 20),
            mm::SequencedReportStatus::kApplied);
  EXPECT_EQ(manager_.position(), 30);

  // Duplicate sequence is filtered before position tracking.
  EXPECT_EQ(manager_.OnExecReport(fill, 2, 21),
            mm::SequencedReportStatus::kDuplicate);
  EXPECT_EQ(manager_.position(), 30);

  const ExecReportMessage fill2 =
      MakePartialFill(Side::kBuy, 500, req, 9990, 100, 70, 0, 22);
  EXPECT_EQ(manager_.OnExecReport(fill2, 3, 22),
            mm::SequencedReportStatus::kApplied);
  EXPECT_EQ(manager_.position(), 100);
}

TEST_F(QuoteManagerInventoryTest, DuplicateTradeIdFillNotDoubleCounted) {
  const auto quote = manager_.UpdateQuotes(BidTarget(9990, 100), 10);
  ASSERT_TRUE(quote.sent_bid_new);
  const std::uint64_t req = transport_.new_orders.back().request_id;
  ASSERT_TRUE(manager_.OnExecReport(
      MakeAck(Side::kBuy, 500, req, 9990, 100, 100, 10), 10));

  const ExecReportMessage fill = WithTradeId(
      MakePartialFill(Side::kBuy, 500, req, 9990, 100, 30, 70, 20), 9001);
  ASSERT_TRUE(manager_.OnExecReport(fill, 20));
  EXPECT_EQ(manager_.position(), 30);
  EXPECT_EQ(manager_.slot(Side::kBuy).leaves_qty, 70);

  // A replayed non-sequenced report with the same trade_id is ignored.
  EXPECT_TRUE(manager_.OnExecReport(fill, 21));
  EXPECT_EQ(manager_.position(), 30);
  EXPECT_EQ(manager_.slot(Side::kBuy).leaves_qty, 70);

  // A distinct trade_id still updates the position.
  const ExecReportMessage fill2 = WithTradeId(
      MakePartialFill(Side::kBuy, 500, req, 9990, 100, 20, 50, 22), 9002);
  ASSERT_TRUE(manager_.OnExecReport(fill2, 22));
  EXPECT_EQ(manager_.position(), 50);
  EXPECT_EQ(manager_.slot(Side::kBuy).leaves_qty, 50);
}

TEST_F(QuoteManagerInventoryTest,
       DuplicateZeroTradeIdPartialFillNotDoubleCounted) {
  const auto quote = manager_.UpdateQuotes(BidTarget(9990, 100), 10);
  ASSERT_TRUE(quote.sent_bid_new);
  const std::uint64_t req = transport_.new_orders.back().request_id;
  ASSERT_TRUE(manager_.OnExecReport(
      MakeAck(Side::kBuy, 500, req, 9990, 100, 100, 10), 10));

  const ExecReportMessage fill =
      MakePartialFill(Side::kBuy, 500, req, 9990, 100, 30, 70, 20);
  ASSERT_TRUE(manager_.OnExecReport(fill, 20));
  EXPECT_EQ(manager_.position(), 30);
  EXPECT_EQ(manager_.slot(Side::kBuy).leaves_qty, 70);

  // Replayed partial fill with trade_id 0 and the same leaves is ignored.
  EXPECT_TRUE(manager_.OnExecReport(fill, 21));
  EXPECT_EQ(manager_.position(), 30);
  EXPECT_EQ(manager_.slot(Side::kBuy).leaves_qty, 70);

  // Replayed partial fill with trade_id 0 and larger leaves is ignored too.
  const ExecReportMessage stale =
      MakePartialFill(Side::kBuy, 500, req, 9990, 100, 10, 80, 22);
  EXPECT_TRUE(manager_.OnExecReport(stale, 22));
  EXPECT_EQ(manager_.position(), 30);
  EXPECT_EQ(manager_.slot(Side::kBuy).leaves_qty, 70);

  // A genuinely progressing partial fill still applies.
  const ExecReportMessage next =
      MakePartialFill(Side::kBuy, 500, req, 9990, 100, 20, 50, 23);
  EXPECT_TRUE(manager_.OnExecReport(next, 23));
  EXPECT_EQ(manager_.position(), 50);
  EXPECT_EQ(manager_.slot(Side::kBuy).leaves_qty, 50);
}

TEST_F(QuoteManagerInventoryTest, NegativeMaxAbsInventorySanitizedToZero) {
  StubTransport transport;
  mm::QuoteManagerConfig cfg = MakeConfig();
  cfg.max_abs_inventory = -50;
  mm::QuoteManager manager(cfg, transport);
  EXPECT_EQ(manager.RemainingBuyCapacity(), 0);
  EXPECT_EQ(manager.RemainingSellCapacity(), 0);

  // Flat position: both sides blocked.
  auto result = manager.UpdateQuotes(BidTarget(9990, 10), 10);
  EXPECT_FALSE(result.sent_bid_new);
  EXPECT_TRUE(result.blocked_inventory_limit_bid);
  result = manager.UpdateQuotes(AskTarget(10010, 10), 11);
  EXPECT_FALSE(result.sent_ask_new);
  EXPECT_TRUE(result.blocked_inventory_limit_ask);
  EXPECT_TRUE(transport.new_orders.empty());

  // Long position 10: reducing (sell) side still works up to 10.
  manager.SetPosition(10);
  EXPECT_EQ(manager.RemainingBuyCapacity(), 0);
  EXPECT_EQ(manager.RemainingSellCapacity(), 10);
  result = manager.UpdateQuotes(AskTarget(10010, 25), 20);
  EXPECT_TRUE(result.sent_ask_new);
  EXPECT_FALSE(result.blocked_inventory_limit_ask);
  ASSERT_EQ(transport.new_orders.size(), 1U);
  EXPECT_EQ(transport.new_orders.back().qty, 10);
  EXPECT_EQ(manager.slot(Side::kSell).qty, 10);
  EXPECT_EQ(manager.slot(Side::kSell).leaves_qty, 10);

  result = manager.UpdateQuotes(BidTarget(9990, 10), 30);
  EXPECT_FALSE(result.sent_bid_new);
  EXPECT_TRUE(result.blocked_inventory_limit_bid);
}

TEST_F(QuoteManagerInventoryTest, ClampedLiveQuoteDoesNotChurnOnTargetUpdates) {
  manager_.SetPosition(60);
  const auto quote = manager_.UpdateQuotes(BidTarget(9990, 100), 10);
  ASSERT_TRUE(quote.sent_bid_new);
  ASSERT_EQ(transport_.new_orders.size(), 1U);
  const NewOrderMessage& order = transport_.new_orders.back();
  EXPECT_EQ(order.qty, 40);  // clamped to remaining headroom
  ASSERT_TRUE(manager_.OnExecReport(
      MakeAck(Side::kBuy, 1, order.request_id, 9990, 40, 40, 10), 10));

  const mm::QuoteSlotSnapshot& live = manager_.slot(Side::kBuy);
  ASSERT_EQ(live.state, SlotState::kLive);
  EXPECT_EQ(live.qty, 40);
  EXPECT_EQ(live.leaves_qty, 40);

  for (const std::uint64_t now : {20ULL, 30ULL, 40ULL}) {
    const auto repeat = manager_.UpdateQuotes(BidTarget(9990, 100), now);
    EXPECT_FALSE(repeat.sent_bid_cancel);
    EXPECT_FALSE(repeat.sent_bid_new);
    EXPECT_FALSE(repeat.blocked_inventory_limit_bid);
    EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kLive);
    EXPECT_EQ(manager_.slot(Side::kBuy).qty, 40);
    EXPECT_EQ(manager_.slot(Side::kBuy).leaves_qty, 40);
  }
  EXPECT_TRUE(transport_.cancel_orders.empty());
  EXPECT_EQ(transport_.new_orders.size(), 1U);

  // A price change still cancels the resting clamped order.
  const auto reprice = manager_.UpdateQuotes(BidTarget(9995, 100), 50);
  EXPECT_TRUE(reprice.sent_bid_cancel);
  ASSERT_EQ(transport_.cancel_orders.size(), 1U);
  EXPECT_EQ(manager_.slot(Side::kBuy).state, SlotState::kPendingCancel);
}

TEST_F(QuoteManagerInventoryTest, InventoryLimitDisabledWhenUnset) {
  StubTransport transport;
  mm::QuoteManager manager(mm::QuoteManagerConfig{kSymbol, kAccount}, transport);
  EXPECT_EQ(manager.position(), 0);
  EXPECT_EQ(manager.RemainingBuyCapacity(),
            std::numeric_limits<Qty>::max());
  EXPECT_EQ(manager.RemainingSellCapacity(),
            std::numeric_limits<Qty>::max());
  manager.SetPosition(5000);
  const auto result = manager.UpdateQuotes(BidTarget(9990, 1000), 10);
  EXPECT_TRUE(result.sent_bid_new);
  EXPECT_FALSE(result.blocked_inventory_limit_bid);
  EXPECT_FALSE(result.blocked_inventory_limit_ask);
  EXPECT_EQ(manager.RemainingBuyCapacity(),
            std::numeric_limits<Qty>::max());
  ASSERT_EQ(transport.new_orders.size(), 1U);
  EXPECT_EQ(transport.new_orders[0].qty, 1000);
}

}  // namespace
