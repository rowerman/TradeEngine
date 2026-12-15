#include "omsledger/coro/report_dispatcher.h"
#include "trading_common/channel_concepts.h"

#include <atomic>
#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <thread>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

namespace {

constexpr trading::OrderId kMakerOrderId = 101;
constexpr trading::OrderId kTakerOrderId = 202;
constexpr trading::AccountId kMakerAccountId = 11;
constexpr trading::AccountId kTakerAccountId = 22;
constexpr trading::SymbolId kSymbolId = 7;

static_assert(
    trading::OrderInputChannel<oms::ReportDispatcher,
                               trading::MatchEvent>);

class RecordingTransactionSink : public oms::ReportTransactionSink {
 public:
  bool CommitOrderEvent(const oms::OrderEventCommit& commit) override {
    order_commits.push_back(commit);
    return !fail_order_commit;
  }

  bool SettleTrade(
      const oms::TradeSettlementRequest& request) override {
    settlements.push_back(request);
    return !fail_settlement;
  }

  bool fail_order_commit{false};
  bool fail_settlement{false};
  std::vector<oms::OrderEventCommit> order_commits;
  std::vector<oms::TradeSettlementRequest> settlements;
};

oms::OrderMachineContext MakeContext(
    trading::OrderId order_id, trading::AccountId account_id,
    trading::Side side, trading::OrderFeeTerms fee_terms) {
  return {
      .order_id = order_id,
      .account_id = account_id,
      .symbol_id = kSymbolId,
      .side = side,
      .orig_freeze_price = 10'000,
      .frozen_cash = side == trading::Side::kBuy ? 1'005'000 : 0,
      .fee_terms = fee_terms,
  };
}

trading::OrderAckEvent MakeAck(trading::OrderId order_id,
                               trading::AccountId account_id,
                               trading::Side side,
                               trading::Qty qty = 100) {
  return {
      .req_id = order_id,
      .order_id = order_id,
      .account_id = account_id,
      .symbol_id = kSymbolId,
      .side = side,
      .order_type = trading::OrderType::kLimit,
      .price = 10'000,
      .qty = qty,
      .timestamp_ns = 1,
  };
}

trading::TradeEvent MakeTrade(trading::TradeId trade_id,
                              trading::Qty exec_qty,
                              trading::Qty maker_leaves_qty,
                              trading::Qty taker_leaves_qty) {
  return {
      .trade_id = trade_id,
      .symbol_id = kSymbolId,
      .aggressor_side = trading::Side::kBuy,
      .exec_price = 10'000,
      .exec_qty = exec_qty,
      .maker_order_id = kMakerOrderId,
      .maker_account_id = kMakerAccountId,
      .maker_leaves_qty = maker_leaves_qty,
      .taker_order_id = kTakerOrderId,
      .taker_account_id = kTakerAccountId,
      .taker_leaves_qty = taker_leaves_qty,
      .timestamp_ns = trade_id,
  };
}

trading::OrderCanceledEvent MakeCancel(
    trading::Qty canceled_qty,
    trading::OrderId order_id = kTakerOrderId) {
  return {
      .req_id = 300,
      .order_id = order_id,
      .account_id = kTakerAccountId,
      .symbol_id = kSymbolId,
      .side = trading::Side::kBuy,
      .canceled_qty = canceled_qty,
      .timestamp_ns = 300,
  };
}

void RegisterOrders(oms::ReportDispatcher& dispatcher) {
  ASSERT_TRUE(dispatcher.RegisterOrder(
      MakeContext(kMakerOrderId, kMakerAccountId,
                  trading::Side::kSell,
                  trading::OrderFeeTerms{
                      .maker_fee_rate_ppm = 10,
                      .taker_fee_rate_ppm = 20,
                  }),
      oms::StateCreated{}));
  ASSERT_TRUE(dispatcher.RegisterOrder(
      MakeContext(kTakerOrderId, kTakerAccountId,
                  trading::Side::kBuy,
                  trading::OrderFeeTerms{
                      .maker_fee_rate_ppm = 30,
                      .taker_fee_rate_ppm = 40,
                  }),
      oms::StateCreated{}));
}

void AcknowledgeOrders(oms::ReportDispatcher& dispatcher) {
  ASSERT_EQ(dispatcher.Dispatch(MakeAck(
                kMakerOrderId, kMakerAccountId,
                trading::Side::kSell)),
            oms::ReportDispatchStatus::kApplied);
  ASSERT_EQ(dispatcher.Dispatch(MakeAck(
                kTakerOrderId, kTakerAccountId,
                trading::Side::kBuy)),
            oms::ReportDispatchStatus::kApplied);
}

TEST(ReportDispatcherTest, AdvancesMakerAndTakerThroughFillAndCancel) {
  RecordingTransactionSink transaction;
  oms::ReportDispatcher dispatcher(transaction);
  RegisterOrders(dispatcher);
  AcknowledgeOrders(dispatcher);

  ASSERT_EQ(dispatcher.Dispatch(MakeTrade(1, 30, 70, 70)),
            oms::ReportDispatchStatus::kApplied);

  const oms::OrderStateMachine* maker =
      dispatcher.FindOrder(kMakerOrderId);
  const oms::OrderStateMachine* taker =
      dispatcher.FindOrder(kTakerOrderId);
  ASSERT_NE(maker, nullptr);
  ASSERT_NE(taker, nullptr);
  const auto* maker_working =
      std::get_if<oms::StateWorking>(&maker->state());
  const auto* taker_working =
      std::get_if<oms::StateWorking>(&taker->state());
  ASSERT_NE(maker_working, nullptr);
  ASSERT_NE(taker_working, nullptr);
  EXPECT_EQ(maker_working->cum_qty, 30);
  EXPECT_EQ(maker_working->leaves_qty, 70);
  EXPECT_EQ(taker_working->cum_qty, 30);
  EXPECT_EQ(taker_working->leaves_qty, 70);

  ASSERT_EQ(transaction.settlements.size(), 1U);
  const oms::TradeSettlementRequest& settlement =
      transaction.settlements.front();
  EXPECT_EQ(settlement.trade.trade_id, 1U);
  EXPECT_EQ(settlement.maker_fee_terms.maker_fee_rate_ppm, 10U);
  EXPECT_EQ(settlement.maker_fee_terms.taker_fee_rate_ppm, 20U);
  EXPECT_EQ(settlement.taker_fee_terms.maker_fee_rate_ppm, 30U);
  EXPECT_EQ(settlement.taker_fee_terms.taker_fee_rate_ppm, 40U);
  EXPECT_EQ(settlement.buyer_orig_freeze_price, 10'000);

  ASSERT_EQ(dispatcher.Dispatch(MakeCancel(70)),
            oms::ReportDispatchStatus::kApplied);
  const auto* canceled =
      std::get_if<oms::StateCanceled>(&taker->state());
  ASSERT_NE(canceled, nullptr);
  EXPECT_EQ(canceled->filled_qty, 30);
  EXPECT_EQ(canceled->canceled_qty, 70);
  EXPECT_TRUE(std::holds_alternative<oms::StateWorking>(maker->state()));
  EXPECT_EQ(transaction.settlements.size(), 1U);
  EXPECT_EQ(transaction.order_commits.size(), 3U);
}

TEST(ReportDispatcherTest, DuplicateTradeDoesNotSettleTwice) {
  RecordingTransactionSink transaction;
  oms::ReportDispatcher dispatcher(transaction);
  RegisterOrders(dispatcher);
  AcknowledgeOrders(dispatcher);
  const trading::TradeEvent trade = MakeTrade(1, 30, 70, 70);

  ASSERT_EQ(dispatcher.Dispatch(trade),
            oms::ReportDispatchStatus::kApplied);
  EXPECT_EQ(dispatcher.Dispatch(trade),
            oms::ReportDispatchStatus::kDuplicate);
  EXPECT_EQ(transaction.settlements.size(), 1U);
}

TEST(ReportDispatcherTest, SettlementFailureRollsBackBothOrders) {
  RecordingTransactionSink transaction;
  oms::ReportDispatcher dispatcher(transaction);
  RegisterOrders(dispatcher);
  AcknowledgeOrders(dispatcher);
  transaction.fail_settlement = true;

  EXPECT_EQ(dispatcher.Dispatch(MakeTrade(1, 30, 70, 70)),
            oms::ReportDispatchStatus::kTransactionError);

  for (const trading::OrderId order_id :
       {kMakerOrderId, kTakerOrderId}) {
    const oms::OrderStateMachine* order =
        dispatcher.FindOrder(order_id);
    ASSERT_NE(order, nullptr);
    const auto* working =
        std::get_if<oms::StateWorking>(&order->state());
    ASSERT_NE(working, nullptr);
    EXPECT_EQ(working->cum_qty, 0);
    EXPECT_EQ(working->leaves_qty, 100);
  }
}

TEST(ReportDispatcherTest, InvalidSideRollsBackValidSide) {
  RecordingTransactionSink transaction;
  oms::ReportDispatcher dispatcher(transaction);
  RegisterOrders(dispatcher);
  AcknowledgeOrders(dispatcher);

  EXPECT_EQ(dispatcher.Dispatch(MakeTrade(1, 30, 70, 69)),
            oms::ReportDispatchStatus::kInvalidEvent);
  EXPECT_TRUE(transaction.settlements.empty());

  const oms::OrderStateMachine* maker =
      dispatcher.FindOrder(kMakerOrderId);
  const oms::OrderStateMachine* taker =
      dispatcher.FindOrder(kTakerOrderId);
  ASSERT_NE(maker, nullptr);
  ASSERT_NE(taker, nullptr);
  EXPECT_EQ(std::get<oms::StateWorking>(maker->state()).cum_qty, 0);
  EXPECT_EQ(std::get<oms::StateWorking>(taker->state()).cum_qty, 0);
}

TEST(ReportDispatcherTest, UnknownTradeOrderDoesNotPartiallyAdvance) {
  RecordingTransactionSink transaction;
  oms::ReportDispatcher dispatcher(transaction);
  ASSERT_TRUE(dispatcher.RegisterOrder(
      MakeContext(kMakerOrderId, kMakerAccountId,
                  trading::Side::kSell, {}),
      oms::StateCreated{}));

  EXPECT_EQ(dispatcher.Dispatch(MakeTrade(1, 30, 70, 70)),
            oms::ReportDispatchStatus::kUnknownOrder);
  EXPECT_EQ(std::get<oms::StateCreated>(
                dispatcher.FindOrder(kMakerOrderId)->state())
                .req_qty,
            0);
}

TEST(ReportDispatcherTest, OrderCommitFailureRollsBackState) {
  RecordingTransactionSink transaction;
  oms::ReportDispatcher dispatcher(transaction);
  RegisterOrders(dispatcher);
  transaction.fail_order_commit = true;

  EXPECT_EQ(dispatcher.Dispatch(MakeAck(
                kMakerOrderId, kMakerAccountId,
                trading::Side::kSell)),
            oms::ReportDispatchStatus::kTransactionError);
  EXPECT_TRUE(std::holds_alternative<oms::StateCreated>(
      dispatcher.FindOrder(kMakerOrderId)->state()));
}

TEST(ReportDispatcherTest, RejectsDuplicateRegistrationAndUnknownOrder) {
  RecordingTransactionSink transaction;
  oms::ReportDispatcher dispatcher(transaction);
  RegisterOrders(dispatcher);

  EXPECT_FALSE(dispatcher.RegisterOrder(
      MakeContext(kMakerOrderId, kMakerAccountId,
                  trading::Side::kSell, {}),
      oms::StateCreated{}));
  EXPECT_EQ(dispatcher.Dispatch(MakeCancel(10, 999)),
            oms::ReportDispatchStatus::kUnknownOrder);
}

TEST(ReportDispatcherTest, IgnoresCancelAfterOrderIsFilled) {
  RecordingTransactionSink transaction;
  oms::ReportDispatcher dispatcher(transaction);
  RegisterOrders(dispatcher);
  AcknowledgeOrders(dispatcher);

  ASSERT_EQ(dispatcher.Dispatch(MakeTrade(1, 100, 0, 0)),
            oms::ReportDispatchStatus::kApplied);
  EXPECT_EQ(dispatcher.Dispatch(MakeCancel(100)),
            oms::ReportDispatchStatus::kIgnored);
  EXPECT_TRUE(std::holds_alternative<oms::StateFilled>(
      dispatcher.FindOrder(kTakerOrderId)->state()));
}

TEST(ReportDispatcherTest, QueueCopiesEventsAndPreservesFifo) {
  RecordingTransactionSink transaction;
  oms::ReportDispatcher dispatcher(transaction, 4);
  trading::TradeEvent trade = MakeTrade(1, 30, 70, 70);

  dispatcher.Enqueue(trade);
  trade.trade_id = 99;
  dispatcher.Enqueue(MakeAck(
      kMakerOrderId, kMakerAccountId, trading::Side::kSell));

  EXPECT_EQ(dispatcher.capacity(), 4U);
  EXPECT_EQ(dispatcher.size(), 2U);
  EXPECT_FALSE(dispatcher.empty());

  trading::MatchEvent first;
  ASSERT_TRUE(dispatcher.TryPop(first));
  const auto* first_trade =
      std::get_if<trading::TradeEvent>(&first);
  ASSERT_NE(first_trade, nullptr);
  EXPECT_EQ(first_trade->trade_id, 1U);

  std::stop_source stop_source;
  std::optional<trading::MatchEvent> second =
      dispatcher.WaitPop(stop_source.get_token());
  ASSERT_TRUE(second.has_value());
  EXPECT_TRUE(std::holds_alternative<trading::OrderAckEvent>(*second));

  EXPECT_FALSE(dispatcher.TryPop(first));
  EXPECT_TRUE(dispatcher.empty());

  stop_source.request_stop();
  EXPECT_FALSE(dispatcher.WaitPop(stop_source.get_token()).has_value());
}

TEST(ReportDispatcherTest, QueueBlocksProducerWhenCapacityIsReached) {
  RecordingTransactionSink transaction;
  oms::ReportDispatcher dispatcher(transaction, 1);
  dispatcher.Enqueue(MakeAck(
      kMakerOrderId, kMakerAccountId, trading::Side::kSell));

  std::atomic<bool> started{false};
  std::atomic<bool> finished{false};
  std::jthread producer([&] {
    started.store(true, std::memory_order_release);
    dispatcher.Enqueue(MakeTrade(1, 30, 70, 70));
    finished.store(true, std::memory_order_release);
  });

  while (!started.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_FALSE(finished.load(std::memory_order_acquire));

  trading::MatchEvent event;
  ASSERT_TRUE(dispatcher.TryPop(event));
  producer.join();
  EXPECT_TRUE(finished.load(std::memory_order_acquire));
  ASSERT_TRUE(dispatcher.TryPop(event));
  EXPECT_TRUE(std::holds_alternative<trading::TradeEvent>(event));
}

TEST(ReportDispatcherTest, MultiProducerFifoIsPreservedForOneConsumer) {
  constexpr std::size_t kProducerCount = 4;
  constexpr std::uint64_t kEventsPerProducer = 10'000;
  RecordingTransactionSink transaction;
  oms::ReportDispatcher dispatcher(transaction, 64);
  std::array<std::jthread, kProducerCount> producers;

  for (std::size_t producer = 0; producer < kProducerCount;
       ++producer) {
    producers[producer] = std::jthread([&, producer](std::stop_token) {
      for (std::uint64_t sequence = 0;
           sequence < kEventsPerProducer; ++sequence) {
        dispatcher.Enqueue(MakeAck(
            (static_cast<std::uint64_t>(producer) << 32) |
                sequence,
            kMakerAccountId, trading::Side::kBuy));
      }
    });
  }

  std::array<std::uint64_t, kProducerCount> expected{};
  std::uint64_t consumed = 0;
  while (consumed <
         kProducerCount * kEventsPerProducer) {
    const std::optional<trading::MatchEvent> event =
        dispatcher.WaitPop(std::stop_token{});
    ASSERT_TRUE(event.has_value());
    const auto& ack =
        std::get<trading::OrderAckEvent>(*event);
    const std::size_t producer =
        static_cast<std::size_t>(ack.order_id >> 32);
    const std::uint64_t sequence = ack.order_id & 0xffffffffULL;
    ASSERT_LT(producer, kProducerCount);
    ASSERT_EQ(sequence, expected[producer]);
    ++expected[producer];
    ++consumed;
  }

  for (auto& producer : producers) {
    producer.join();
  }
  EXPECT_TRUE(dispatcher.empty());
  for (const std::uint64_t count : expected) {
    EXPECT_EQ(count, kEventsPerProducer);
  }
}

TEST(ReportDispatcherTest, QueueRejectsZeroCapacity) {
  RecordingTransactionSink transaction;
  EXPECT_THROW(
      oms::ReportDispatcher dispatcher(transaction, 0),
      std::invalid_argument);
}

}  // namespace
