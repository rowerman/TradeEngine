#include "omsledger/coro/report_dispatcher.h"

#include <variant>
#include <vector>

#include <gtest/gtest.h>

namespace {

constexpr trading::OrderId kMakerOrderId = 101;
constexpr trading::OrderId kTakerOrderId = 202;
constexpr trading::AccountId kMakerAccountId = 11;
constexpr trading::AccountId kTakerAccountId = 22;
constexpr trading::SymbolId kSymbolId = 7;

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

}  // namespace
