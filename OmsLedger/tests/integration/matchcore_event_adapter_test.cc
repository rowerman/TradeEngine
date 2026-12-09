#include "omsledger/integration/matchcore_event_adapter.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

namespace {

class AcceptingTransactionSink : public oms::ReportTransactionSink {
 public:
  bool CommitOrderEvent(const oms::OrderEventCommit&) override {
    return true;
  }

  bool SettleTrade(const oms::TradeSettlementRequest&) override {
    return true;
  }
};

trading::OrderAckEvent MakeAck(std::uint64_t seq) {
  return {
      .req_id = seq,
      .order_id = 1000 + seq,
      .account_id = 11,
      .symbol_id = 7,
      .side = trading::Side::kBuy,
      .order_type = trading::OrderType::kLimit,
      .price = 10'000,
      .qty = 100,
      .timestamp_ns = 10'000 + seq,
  };
}

trading::TradeEvent MakeTrade(std::uint64_t seq) {
  return {
      .trade_id = 1'000'000 + seq,
      .symbol_id = 7,
      .aggressor_side = trading::Side::kBuy,
      .exec_price = 10'050,
      .exec_qty = 30,
      .maker_order_id = 2001,
      .maker_account_id = 22,
      .maker_leaves_qty = 70,
      .taker_order_id = 1001,
      .taker_account_id = 11,
      .taker_leaves_qty = 70,
      .timestamp_ns = 20'000 + seq,
  };
}

trading::OrderCanceledEvent MakeCanceled(std::uint64_t seq) {
  return {
      .req_id = seq,
      .order_id = 3001,
      .account_id = 11,
      .symbol_id = 7,
      .side = trading::Side::kBuy,
      .canceled_qty = 70,
      .timestamp_ns = 30'000 + seq,
  };
}

trading::OrderRejectedEvent MakeRejected(std::uint64_t seq) {
  return {
      .req_id = seq,
      .order_id = 4001,
      .account_id = 22,
      .symbol_id = 7,
      .side = trading::Side::kSell,
      .reason = trading::RejectReason::kPriceOutsideLimit,
      .cmd_type = trading::CmdType::kNewOrder,
      .price = 9'000,
      .qty = 50,
      .timestamp_ns = 40'000 + seq,
  };
}

void ExpectSame(const trading::OrderAckEvent& expected,
                const trading::OrderAckEvent& actual) {
  EXPECT_EQ(actual.req_id, expected.req_id);
  EXPECT_EQ(actual.order_id, expected.order_id);
  EXPECT_EQ(actual.account_id, expected.account_id);
  EXPECT_EQ(actual.symbol_id, expected.symbol_id);
  EXPECT_EQ(actual.side, expected.side);
  EXPECT_EQ(actual.order_type, expected.order_type);
  EXPECT_EQ(actual.reserved, expected.reserved);
  EXPECT_EQ(actual.price, expected.price);
  EXPECT_EQ(actual.qty, expected.qty);
  EXPECT_EQ(actual.timestamp_ns, expected.timestamp_ns);
}

void ExpectSame(const trading::TradeEvent& expected,
                const trading::TradeEvent& actual) {
  EXPECT_EQ(actual.trade_id, expected.trade_id);
  EXPECT_EQ(actual.symbol_id, expected.symbol_id);
  EXPECT_EQ(actual.aggressor_side, expected.aggressor_side);
  EXPECT_EQ(actual.exec_price, expected.exec_price);
  EXPECT_EQ(actual.exec_qty, expected.exec_qty);
  EXPECT_EQ(actual.maker_order_id, expected.maker_order_id);
  EXPECT_EQ(actual.maker_account_id, expected.maker_account_id);
  EXPECT_EQ(actual.maker_leaves_qty, expected.maker_leaves_qty);
  EXPECT_EQ(actual.taker_order_id, expected.taker_order_id);
  EXPECT_EQ(actual.taker_account_id, expected.taker_account_id);
  EXPECT_EQ(actual.taker_leaves_qty, expected.taker_leaves_qty);
  EXPECT_EQ(actual.timestamp_ns, expected.timestamp_ns);
}

void ExpectSame(const trading::OrderCanceledEvent& expected,
                const trading::OrderCanceledEvent& actual) {
  EXPECT_EQ(actual.req_id, expected.req_id);
  EXPECT_EQ(actual.order_id, expected.order_id);
  EXPECT_EQ(actual.account_id, expected.account_id);
  EXPECT_EQ(actual.symbol_id, expected.symbol_id);
  EXPECT_EQ(actual.side, expected.side);
  EXPECT_EQ(actual.reserved, expected.reserved);
  EXPECT_EQ(actual.canceled_qty, expected.canceled_qty);
  EXPECT_EQ(actual.timestamp_ns, expected.timestamp_ns);
}

void ExpectSame(const trading::OrderRejectedEvent& expected,
                const trading::OrderRejectedEvent& actual) {
  EXPECT_EQ(actual.req_id, expected.req_id);
  EXPECT_EQ(actual.order_id, expected.order_id);
  EXPECT_EQ(actual.account_id, expected.account_id);
  EXPECT_EQ(actual.symbol_id, expected.symbol_id);
  EXPECT_EQ(actual.side, expected.side);
  EXPECT_EQ(actual.reason, expected.reason);
  EXPECT_EQ(actual.cmd_type, expected.cmd_type);
  EXPECT_EQ(actual.reserved, expected.reserved);
  EXPECT_EQ(actual.price, expected.price);
  EXPECT_EQ(actual.qty, expected.qty);
  EXPECT_EQ(actual.timestamp_ns, expected.timestamp_ns);
}

void ExpectSame(const trading::MatchEvent& expected,
                const trading::MatchEvent& actual) {
  ASSERT_EQ(actual.index(), expected.index());
  if (const auto* value =
          std::get_if<trading::OrderAckEvent>(&expected)) {
    ExpectSame(*value, std::get<trading::OrderAckEvent>(actual));
    return;
  }
  if (const auto* value =
          std::get_if<trading::TradeEvent>(&expected)) {
    ExpectSame(*value, std::get<trading::TradeEvent>(actual));
    return;
  }
  if (const auto* value =
          std::get_if<trading::OrderCanceledEvent>(&expected)) {
    ExpectSame(
        *value, std::get<trading::OrderCanceledEvent>(actual));
    return;
  }
  ExpectSame(std::get<trading::OrderRejectedEvent>(expected),
             std::get<trading::OrderRejectedEvent>(actual));
}

TEST(MatchCoreEventAdapterTest, ForwardsAllTypesInFifoOrder) {
  AcceptingTransactionSink transaction;
  oms::ReportDispatcher dispatcher(transaction, 8);
  oms::MatchCoreEventAdapter adapter(dispatcher);
  matchcore::MatchEventSink& sink = adapter;

  const std::vector<trading::MatchEvent> expected{
      MakeAck(1),
      MakeTrade(2),
      MakeCanceled(3),
      MakeRejected(4),
  };
  for (const trading::MatchEvent& event : expected) {
    sink.PublishMatchEvent(event);
  }

  EXPECT_EQ(dispatcher.size(), expected.size());
  for (const trading::MatchEvent& event : expected) {
    const std::optional<trading::MatchEvent> actual = dispatcher.WaitPop(
        std::stop_token{});
    ASSERT_TRUE(actual.has_value());
    ExpectSame(event, *actual);
  }
  EXPECT_TRUE(dispatcher.empty());
}

TEST(MatchCoreEventAdapterTest, CopiesEventBeforePublishReturns) {
  AcceptingTransactionSink transaction;
  oms::ReportDispatcher dispatcher(transaction, 2);
  oms::MatchCoreEventAdapter adapter(dispatcher);
  trading::OrderAckEvent event = MakeAck(10);
  const trading::OrderAckEvent expected = event;

  adapter.PublishMatchEvent(event);
  event.order_id = 9999;
  event.account_id = 9999;
  event.price = 1;

  const std::optional<trading::MatchEvent> actual =
      dispatcher.WaitPop(std::stop_token{});
  ASSERT_TRUE(actual.has_value());
  ExpectSame(expected, std::get<trading::OrderAckEvent>(*actual));
}

TEST(MatchCoreEventAdapterTest, DuplicateDeliveryKeepsIndependentBoundary) {
  AcceptingTransactionSink transaction;
  oms::ReportDispatcher dispatcher(transaction, 2);
  oms::MatchCoreEventAdapter adapter(dispatcher);
  const trading::TradeEvent trade = MakeTrade(7);

  adapter.PublishMatchEvent(trade);
  adapter.PublishMatchEvent(trade);

  EXPECT_EQ(dispatcher.size(), 2U);
  const auto first = dispatcher.WaitPop(std::stop_token{});
  const auto second = dispatcher.WaitPop(std::stop_token{});
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(second.has_value());
  const auto& first_trade = std::get<trading::TradeEvent>(*first);
  const auto& second_trade = std::get<trading::TradeEvent>(*second);
  EXPECT_EQ(first_trade.trade_id, trade.trade_id);
  EXPECT_EQ(second_trade.trade_id, trade.trade_id);
  ExpectSame(trade, first_trade);
  ExpectSame(trade, second_trade);
}

TEST(MatchCoreEventAdapterTest, BlocksProducerWhenQueueIsFull) {
  AcceptingTransactionSink transaction;
  oms::ReportDispatcher dispatcher(transaction, 1);
  oms::MatchCoreEventAdapter adapter(dispatcher);
  adapter.PublishMatchEvent(MakeAck(1));

  std::atomic<bool> started{false};
  std::atomic<bool> finished{false};
  std::jthread producer([&] {
    started.store(true, std::memory_order_release);
    adapter.PublishMatchEvent(MakeTrade(2));
    finished.store(true, std::memory_order_release);
  });

  while (!started.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_FALSE(finished.load(std::memory_order_acquire));

  const auto first = dispatcher.WaitPop(std::stop_token{});
  ASSERT_TRUE(first.has_value());
  producer.join();
  EXPECT_TRUE(finished.load(std::memory_order_acquire));
  const auto second = dispatcher.WaitPop(std::stop_token{});
  ASSERT_TRUE(second.has_value());
  EXPECT_TRUE(std::holds_alternative<trading::TradeEvent>(*second));
}

TEST(MatchCoreEventAdapterTest, ConcurrentProducerConsumerPreservesEvents) {
  constexpr std::uint64_t kRounds = 1'000;
  AcceptingTransactionSink transaction;
  oms::ReportDispatcher dispatcher(transaction, 64);
  oms::MatchCoreEventAdapter adapter(dispatcher);

  std::vector<trading::MatchEvent> received;
  std::jthread consumer([&](std::stop_token stop_token) {
    while (const auto event = dispatcher.WaitPop(stop_token)) {
      received.push_back(*event);
    }
  });

  for (std::uint64_t seq = 0; seq < kRounds; ++seq) {
    adapter.PublishMatchEvent(MakeAck(seq));
    adapter.PublishMatchEvent(MakeTrade(seq));
    adapter.PublishMatchEvent(MakeCanceled(seq));
    adapter.PublishMatchEvent(MakeRejected(seq));
  }
  consumer.request_stop();
  consumer.join();

  ASSERT_EQ(received.size(), kRounds * 4);
  for (std::uint64_t seq = 0; seq < kRounds; ++seq) {
    const std::size_t offset = static_cast<std::size_t>(seq) * 4;
    ExpectSame(trading::MatchEvent{MakeAck(seq)},
               received[offset]);
    ExpectSame(trading::MatchEvent{MakeTrade(seq)},
               received[offset + 1]);
    ExpectSame(trading::MatchEvent{MakeCanceled(seq)},
               received[offset + 2]);
    ExpectSame(trading::MatchEvent{MakeRejected(seq)},
               received[offset + 3]);
  }
}

}  // namespace
