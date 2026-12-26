#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "algo/algo_engine.h"

namespace {

using algo::AlgoEngine;
using algo::AlgoType;
using algo::CancelChildRequest;
using algo::ChildOrderId;
using algo::ChildOrderRequest;
using algo::ChildState;
using algo::ExecutionReport;
using algo::IClock;
using algo::IMarketDataView;
using algo::IOrderSender;
using algo::MarketSnapshot;
using algo::OrderId;
using algo::OrderType;
using algo::ParentOrderId;
using algo::ParentState;
using algo::ParentSubmitRequest;
using algo::Price;
using algo::Qty;
using algo::ReportKind;
using algo::ReportOutcome;
using algo::ReportResult;
using algo::Side;
using algo::SubmitResult;
using algo::SubmitStatus;
using algo::SymbolId;
using algo::TimestampMs;

class MockSender : public IOrderSender {
 public:
  bool connected{true};
  bool send_new_result{true};
  bool send_cancel_result{true};
  std::function<void(const CancelChildRequest&)> on_send_cancel;
  std::vector<ChildOrderRequest> new_orders;
  std::vector<CancelChildRequest> cancel_orders;

  bool SendNewOrder(const ChildOrderRequest& req) override {
    if (!send_new_result) {
      return false;
    }
    new_orders.push_back(req);
    return true;
  }

  bool SendCancelOrder(const CancelChildRequest& req) override {
    if (!send_cancel_result) {
      return false;
    }
    cancel_orders.push_back(req);
    if (on_send_cancel) {
      on_send_cancel(req);
    }
    return true;
  }

  bool IsConnected() const noexcept override { return connected; }
};

class MockMarketData : public IMarketDataView {
 public:
  std::vector<std::pair<SymbolId, Qty>> own_fills;

  bool GetSnapshot(SymbolId, MarketSnapshot&) const noexcept override {
    return false;
  }

  void RecordOwnFill(SymbolId symbol_id, Qty fill_qty) noexcept override {
    own_fills.emplace_back(symbol_id, fill_qty);
  }
};

class MockClock : public IClock {
 public:
  TimestampMs now_ms{1000};

  TimestampMs NowMs() const noexcept override { return now_ms; }
};

ParentSubmitRequest MakeValidRequest(ParentOrderId id) {
  ParentSubmitRequest req;
  req.parent_id = id;
  req.symbol_id = 600'000;
  req.account_id = 42;
  req.algo_type = AlgoType::kTwap;
  req.side = Side::kBuy;
  req.total_qty = 1000;
  req.lot_size = 100;
  req.limit_price = 0;
  req.tick_size = algo::kPriceTick;
  req.participation_rate = 0.0;
  req.start_ts_ms = 0;
  req.end_ts_ms = 60'000;
  return req;
}

ExecutionReport MakeReport(ChildOrderId child_id, ReportKind kind) {
  ExecutionReport report;
  report.child_id = child_id;
  report.kind = kind;
  report.report_ts_ms = 1000;
  return report;
}

class AlgoEngineTest : public ::testing::Test {
 protected:
  void SetUp() override {
    engine_ = std::make_unique<AlgoEngine>(sender_, market_data_, clock_);
  }

  SubmitResult Submit(ParentOrderId id) {
    const SubmitResult result = engine_->SubmitParent(MakeValidRequest(id));
    EXPECT_EQ(result.status, SubmitStatus::kAccepted);
    EXPECT_TRUE(engine_->VerifyAllInvariants());
    return result;
  }

  // Submits a child and returns its id.
  ChildOrderId SendChild(ParentOrderId parent_id, Qty qty, Price price) {
    ChildOrderId child_id = 0;
    const bool ok = engine_->SubmitChildOrder(
        parent_id, qty, price, OrderType::kLimit, &child_id);
    EXPECT_TRUE(ok);
    EXPECT_NE(child_id, 0U);
    EXPECT_TRUE(engine_->VerifyAllInvariants());
    return child_id;
  }

  void Ack(ChildOrderId child_id, OrderId exchange_id, TimestampMs ts = 1000) {
    ExecutionReport report = MakeReport(child_id, ReportKind::kAck);
    report.exchange_order_id = exchange_id;
    report.report_ts_ms = ts;
    const ReportResult result = engine_->OnOrderReport(report);
    EXPECT_EQ(result.outcome, ReportOutcome::kApplied);
    EXPECT_TRUE(engine_->VerifyAllInvariants());
  }

  MockSender sender_;
  MockMarketData market_data_;
  MockClock clock_;
  std::unique_ptr<AlgoEngine> engine_;
};

TEST_F(AlgoEngineTest, AcceptsValidParentAndRejectsDuplicateWithoutOverwrite) {
  Submit(1);
  ASSERT_EQ(engine_->GetParentState(1), ParentState::kActive);
  const algo::ParentOrder* parent = engine_->FindParent(1);
  ASSERT_NE(parent, nullptr);
  EXPECT_EQ(parent->total_qty, 1000);
  EXPECT_EQ(parent->remaining_qty, 1000);

  ParentSubmitRequest duplicate = MakeValidRequest(1);
  duplicate.total_qty = 500;
  duplicate.symbol_id = 999'999;
  const SubmitResult result = engine_->SubmitParent(duplicate);
  EXPECT_EQ(result.status, SubmitStatus::kRejected);
  EXPECT_FALSE(result.reject_reason.empty());
  EXPECT_EQ(result.parent_id, 1U);
  EXPECT_TRUE(engine_->VerifyAllInvariants());

  // Existing parent must not be overwritten.
  parent = engine_->FindParent(1);
  ASSERT_NE(parent, nullptr);
  EXPECT_EQ(parent->total_qty, 1000);
  EXPECT_EQ(parent->symbol_id, 600'000U);
  EXPECT_EQ(engine_->GetParentState(1), ParentState::kActive);
}

TEST_F(AlgoEngineTest, RejectsInvalidParameters) {
  // Invalid POV participation rates.
  const double bad_pov_rates[] = {
      0.0, 1.0, 1.5, -0.5,
      std::numeric_limits<double>::quiet_NaN(),
      std::numeric_limits<double>::infinity(),
      -std::numeric_limits<double>::infinity(),
  };
  ParentOrderId next_id = 10;
  for (const double rate : bad_pov_rates) {
    ParentSubmitRequest req = MakeValidRequest(next_id);
    req.algo_type = AlgoType::kPov;
    req.participation_rate = rate;
    const SubmitResult result = engine_->SubmitParent(req);
    EXPECT_EQ(result.status, SubmitStatus::kRejected);
    EXPECT_EQ(result.parent_id, next_id);
    EXPECT_FALSE(result.reject_reason.empty());
    EXPECT_EQ(engine_->GetParentState(next_id), ParentState::kRejected);
    EXPECT_EQ(engine_->GetRejectReason(next_id), result.reject_reason);
    EXPECT_EQ(engine_->FindParent(next_id), nullptr);
    EXPECT_TRUE(engine_->VerifyAllInvariants());
    ++next_id;
  }

  // Non-POV with non-zero invalid rate is also rejected.
  for (const double rate : bad_pov_rates) {
    if (rate == 0.0) {
      continue;
    }
    ParentSubmitRequest req = MakeValidRequest(next_id);
    req.algo_type = AlgoType::kTwap;
    req.participation_rate = rate;
    EXPECT_EQ(engine_->SubmitParent(req).status, SubmitStatus::kRejected);
    EXPECT_EQ(engine_->GetParentState(next_id), ParentState::kRejected);
    EXPECT_TRUE(engine_->VerifyAllInvariants());
    ++next_id;
  }

  // Non-POV with zero rate is allowed (unset).
  {
    ParentSubmitRequest req = MakeValidRequest(next_id);
    req.algo_type = AlgoType::kTwap;
    req.participation_rate = 0.0;
    EXPECT_EQ(engine_->SubmitParent(req).status, SubmitStatus::kAccepted);
    EXPECT_EQ(engine_->GetParentState(next_id), ParentState::kActive);
    EXPECT_TRUE(engine_->VerifyAllInvariants());
    ++next_id;
  }

  {
    ParentSubmitRequest req = MakeValidRequest(next_id);
    req.lot_size = 0;
    EXPECT_EQ(engine_->SubmitParent(req).status, SubmitStatus::kRejected);
    EXPECT_EQ(engine_->GetParentState(next_id), ParentState::kRejected);
    ++next_id;
  }
  {
    ParentSubmitRequest req = MakeValidRequest(next_id);
    req.lot_size = -100;
    EXPECT_EQ(engine_->SubmitParent(req).status, SubmitStatus::kRejected);
    EXPECT_EQ(engine_->GetParentState(next_id), ParentState::kRejected);
    ++next_id;
  }
  {
    ParentSubmitRequest req = MakeValidRequest(next_id);
    req.tick_size = 0;
    EXPECT_EQ(engine_->SubmitParent(req).status, SubmitStatus::kRejected);
    EXPECT_EQ(engine_->GetParentState(next_id), ParentState::kRejected);
    ++next_id;
  }
  {
    ParentSubmitRequest req = MakeValidRequest(next_id);
    req.tick_size = -100;
    EXPECT_EQ(engine_->SubmitParent(req).status, SubmitStatus::kRejected);
    EXPECT_EQ(engine_->GetParentState(next_id), ParentState::kRejected);
    ++next_id;
  }
  {
    ParentSubmitRequest req = MakeValidRequest(next_id);
    req.total_qty = 0;
    EXPECT_EQ(engine_->SubmitParent(req).status, SubmitStatus::kRejected);
    EXPECT_EQ(engine_->GetParentState(next_id), ParentState::kRejected);
    ++next_id;
  }
  {
    ParentSubmitRequest req = MakeValidRequest(next_id);
    req.total_qty = -1000;
    EXPECT_EQ(engine_->SubmitParent(req).status, SubmitStatus::kRejected);
    EXPECT_EQ(engine_->GetParentState(next_id), ParentState::kRejected);
    ++next_id;
  }
  {
    ParentSubmitRequest req = MakeValidRequest(next_id);
    req.side = Side::kBuy;
    req.total_qty = 250;
    EXPECT_EQ(engine_->SubmitParent(req).status, SubmitStatus::kRejected);
    EXPECT_EQ(engine_->GetParentState(next_id), ParentState::kRejected);
    ++next_id;
  }
  {
    ParentSubmitRequest req = MakeValidRequest(next_id);
    req.limit_price = 10'050;  // Not a multiple of kPriceTick (100).
    EXPECT_EQ(engine_->SubmitParent(req).status, SubmitStatus::kRejected);
    EXPECT_EQ(engine_->GetParentState(next_id), ParentState::kRejected);
    ++next_id;
  }
  {
    ParentSubmitRequest req = MakeValidRequest(next_id);
    req.limit_price = -100;
    EXPECT_EQ(engine_->SubmitParent(req).status, SubmitStatus::kRejected);
    EXPECT_EQ(engine_->GetParentState(next_id), ParentState::kRejected);
    ++next_id;
  }
  {
    ParentSubmitRequest req = MakeValidRequest(next_id);
    req.start_ts_ms = 5000;
    req.end_ts_ms = 4000;
    EXPECT_EQ(engine_->SubmitParent(req).status, SubmitStatus::kRejected);
    EXPECT_EQ(engine_->GetParentState(next_id), ParentState::kRejected);
    ++next_id;
  }
  EXPECT_TRUE(engine_->VerifyAllInvariants());

  // Selling an odd lot is allowed.
  {
    ParentSubmitRequest req = MakeValidRequest(next_id);
    req.side = Side::kSell;
    req.total_qty = 250;
    EXPECT_EQ(engine_->SubmitParent(req).status, SubmitStatus::kAccepted);
    EXPECT_EQ(engine_->GetParentState(next_id), ParentState::kActive);
    EXPECT_TRUE(engine_->VerifyAllInvariants());
    ++next_id;
  }

  // limit_price == 0 sentinel is exempt from tick alignment.
  {
    ParentSubmitRequest req = MakeValidRequest(next_id);
    req.limit_price = 0;
    req.tick_size = 10;
    EXPECT_EQ(engine_->SubmitParent(req).status, SubmitStatus::kAccepted);
    EXPECT_TRUE(engine_->VerifyAllInvariants());
    ++next_id;
  }

  // Aligned non-zero limit price with a custom tick is accepted.
  {
    ParentSubmitRequest req = MakeValidRequest(next_id);
    req.limit_price = 10'050;
    req.tick_size = 10;
    EXPECT_EQ(engine_->SubmitParent(req).status, SubmitStatus::kAccepted);
    EXPECT_TRUE(engine_->VerifyAllInvariants());
    ++next_id;
  }

  // Duplicate of a previously rejected id must not overwrite its reject reason.
  {
    const std::string original_reason = engine_->GetRejectReason(10);
    EXPECT_FALSE(original_reason.empty());
    ParentSubmitRequest bad = MakeValidRequest(10);
    const SubmitResult first_duplicate = engine_->SubmitParent(bad);
    EXPECT_EQ(first_duplicate.status, SubmitStatus::kRejected);
    EXPECT_EQ(first_duplicate.parent_id, 10U);
    EXPECT_EQ(engine_->GetParentState(10), ParentState::kRejected);
    EXPECT_EQ(engine_->GetRejectReason(10), original_reason);
  }
}

TEST_F(AlgoEngineTest, PauseResumeLifecycleAndChildRejectionWhenPaused) {
  Submit(1);
  EXPECT_TRUE(engine_->PauseParent(1));
  EXPECT_EQ(engine_->GetParentState(1), ParentState::kPaused);
  EXPECT_FALSE(engine_->PauseParent(1));
  EXPECT_TRUE(engine_->VerifyAllInvariants());

  // Paused parent must reject child submission without mutating buckets.
  ChildOrderId child_id = 0;
  EXPECT_FALSE(
      engine_->SubmitChildOrder(1, 100, 10'000, OrderType::kLimit, &child_id));
  EXPECT_EQ(child_id, 0U);
  EXPECT_EQ(sender_.new_orders.size(), 0U);
  EXPECT_EQ(engine_->ChildTracker().Size(), 0U);
  const algo::ParentOrder* parent = engine_->FindParent(1);
  ASSERT_NE(parent, nullptr);
  EXPECT_EQ(parent->remaining_qty, 1000);
  EXPECT_EQ(parent->pending_new_leaves, 0);
  EXPECT_TRUE(engine_->VerifyAllInvariants());

  EXPECT_TRUE(engine_->ResumeParent(1));
  EXPECT_EQ(engine_->GetParentState(1), ParentState::kActive);
  EXPECT_FALSE(engine_->ResumeParent(1));
  EXPECT_TRUE(engine_->VerifyAllInvariants());

  SendChild(1, 100, 10'000);
  EXPECT_TRUE(engine_->VerifyAllInvariants());

  // Unknown parent ids are rejected.
  EXPECT_FALSE(engine_->PauseParent(999));
  EXPECT_FALSE(engine_->ResumeParent(999));
  EXPECT_FALSE(engine_->CancelParent(999));
  EXPECT_EQ(engine_->GetParentState(999), std::nullopt);
}

TEST_F(AlgoEngineTest, SendNewOrderFailureRollsBackCleanly) {
  Submit(1);
  sender_.send_new_result = false;
  ChildOrderId child_id = 0;
  EXPECT_FALSE(engine_->SubmitChildOrder(1, 100, 10'000, OrderType::kLimit,
                                         &child_id));
  EXPECT_EQ(child_id, 0U);
  EXPECT_EQ(sender_.new_orders.size(), 0U);
  EXPECT_EQ(engine_->ChildTracker().Size(), 0U);
  const algo::ParentOrder* parent = engine_->FindParent(1);
  ASSERT_NE(parent, nullptr);
  EXPECT_EQ(parent->remaining_qty, 1000);
  EXPECT_EQ(parent->pending_new_leaves, 0);
  EXPECT_EQ(parent->live_leaves, 0);
  EXPECT_TRUE(engine_->VerifyAllInvariants());

  // A subsequent successful submission still works cleanly.
  sender_.send_new_result = true;
  SendChild(1, 100, 10'000);
  parent = engine_->FindParent(1);
  ASSERT_NE(parent, nullptr);
  EXPECT_EQ(parent->remaining_qty, 900);
  EXPECT_EQ(parent->pending_new_leaves, 100);
  EXPECT_TRUE(engine_->VerifyAllInvariants());
}

TEST_F(AlgoEngineTest, DisconnectedSenderRejectsChildWithoutMutation) {
  Submit(1);
  sender_.connected = false;
  ChildOrderId child_id = 0;
  EXPECT_FALSE(engine_->SubmitChildOrder(1, 100, 10'000, OrderType::kLimit,
                                         &child_id));
  EXPECT_EQ(child_id, 0U);
  EXPECT_EQ(sender_.new_orders.size(), 0U);
  EXPECT_EQ(engine_->ChildTracker().Size(), 0U);
  const algo::ParentOrder* parent = engine_->FindParent(1);
  ASSERT_NE(parent, nullptr);
  EXPECT_EQ(parent->remaining_qty, 1000);
  EXPECT_EQ(parent->pending_new_leaves, 0);
  EXPECT_TRUE(engine_->VerifyAllInvariants());
}

TEST_F(AlgoEngineTest, CancelParentHandlesPendingNewDeferredCancel) {
  Submit(1);
  const ChildOrderId child_id = SendChild(1, 100, 10'000);

  // Child is still pending-new; cancel must be deferred.
  EXPECT_TRUE(engine_->CancelParent(1));
  EXPECT_EQ(engine_->GetParentState(1), ParentState::kCancelling);
  EXPECT_TRUE(sender_.cancel_orders.empty());
  const auto snapshot = engine_->ChildTracker().GetSnapshot(child_id);
  ASSERT_TRUE(snapshot.has_value());
  EXPECT_TRUE(snapshot->cancel_pending_ack);
  EXPECT_EQ(snapshot->state, ChildState::kPendingNew);
  EXPECT_TRUE(engine_->VerifyAllInvariants());

  // kAck backfills exchange_order_id and triggers the deferred cancel.
  const ReportResult ack_result = engine_->OnOrderReport([&] {
    ExecutionReport report = MakeReport(child_id, ReportKind::kAck);
    report.exchange_order_id = 77;
    report.report_ts_ms = 1500;
    return report;
  }());
  EXPECT_EQ(ack_result.outcome, ReportOutcome::kApplied);
  EXPECT_TRUE(ack_result.should_send_deferred_cancel);
  ASSERT_EQ(sender_.cancel_orders.size(), 1U);
  EXPECT_EQ(sender_.cancel_orders[0].parent_id, 1U);
  EXPECT_EQ(sender_.cancel_orders[0].child_id, child_id);
  EXPECT_EQ(sender_.cancel_orders[0].exchange_order_id, 77U);
  EXPECT_EQ(sender_.cancel_orders[0].symbol_id, 600'000U);
  const auto after_ack = engine_->ChildTracker().GetSnapshot(child_id);
  ASSERT_TRUE(after_ack.has_value());
  EXPECT_EQ(after_ack->state, ChildState::kPendingCancel);
  EXPECT_FALSE(after_ack->cancel_pending_ack);
  EXPECT_TRUE(engine_->VerifyAllInvariants());

  // Terminal cancel report finalizes the parent.
  ExecutionReport canceled = MakeReport(child_id, ReportKind::kCanceled);
  canceled.exchange_order_id = 77;
  canceled.report_ts_ms = 1600;
  EXPECT_EQ(engine_->OnOrderReport(canceled).outcome, ReportOutcome::kApplied);
  EXPECT_EQ(engine_->GetParentState(1), ParentState::kCancelled);
  const algo::ParentOrder* parent = engine_->FindParent(1);
  ASSERT_NE(parent, nullptr);
  EXPECT_EQ(parent->remaining_qty, 1000);
  EXPECT_EQ(parent->pending_cancel_leaves, 0);
  EXPECT_TRUE(engine_->VerifyAllInvariants());
}

TEST_F(AlgoEngineTest, CancelParentHandlesLiveChildImmediately) {
  Submit(2);
  const ChildOrderId child_id = SendChild(2, 100, 10'000);
  Ack(child_id, 88);

  // Child is live; cancel must be sent immediately.
  EXPECT_TRUE(engine_->CancelParent(2));
  EXPECT_EQ(engine_->GetParentState(2), ParentState::kCancelling);
  ASSERT_EQ(sender_.cancel_orders.size(), 1U);
  EXPECT_EQ(sender_.cancel_orders[0].parent_id, 2U);
  EXPECT_EQ(sender_.cancel_orders[0].child_id, child_id);
  EXPECT_EQ(sender_.cancel_orders[0].exchange_order_id, 88U);
  const auto snapshot = engine_->ChildTracker().GetSnapshot(child_id);
  ASSERT_TRUE(snapshot.has_value());
  EXPECT_EQ(snapshot->state, ChildState::kPendingCancel);
  EXPECT_TRUE(engine_->VerifyAllInvariants());

  ExecutionReport canceled = MakeReport(child_id, ReportKind::kCanceled);
  canceled.exchange_order_id = 88;
  canceled.report_ts_ms = 1200;
  EXPECT_EQ(engine_->OnOrderReport(canceled).outcome, ReportOutcome::kApplied);
  EXPECT_EQ(engine_->GetParentState(2), ParentState::kCancelled);
  EXPECT_TRUE(engine_->VerifyAllInvariants());

  // Cancelling a terminal parent returns false.
  EXPECT_FALSE(engine_->CancelParent(2));
}

TEST_F(AlgoEngineTest, CancelParentWithNoChildrenIsImmediate) {
  Submit(3);
  EXPECT_TRUE(engine_->CancelParent(3));
  EXPECT_EQ(engine_->GetParentState(3), ParentState::kCancelled);
  EXPECT_TRUE(engine_->VerifyAllInvariants());
}

TEST_F(AlgoEngineTest, CancelAllMixedPendingNewAndLiveChildren) {
  Submit(10);
  Submit(11);
  Submit(12);
  const ChildOrderId pending_new_child = SendChild(10, 200, 10'000);
  const ChildOrderId live_child = SendChild(11, 200, 10'000);
  Ack(live_child, 500);
  ASSERT_TRUE(sender_.cancel_orders.empty());

  EXPECT_EQ(engine_->CancelAll(), 3U);
  EXPECT_EQ(engine_->GetParentState(10), ParentState::kCancelling);
  EXPECT_EQ(engine_->GetParentState(11), ParentState::kCancelling);
  EXPECT_EQ(engine_->GetParentState(12), ParentState::kCancelled);
  ASSERT_EQ(sender_.cancel_orders.size(), 1U);
  EXPECT_EQ(sender_.cancel_orders[0].child_id, live_child);
  EXPECT_EQ(sender_.cancel_orders[0].exchange_order_id, 500U);

  const auto pending_snapshot =
      engine_->ChildTracker().GetSnapshot(pending_new_child);
  ASSERT_TRUE(pending_snapshot.has_value());
  EXPECT_TRUE(pending_snapshot->cancel_pending_ack);
  EXPECT_TRUE(engine_->VerifyAllInvariants());

  // Ack triggers deferred cancel for the pending-new child.
  ExecutionReport ack = MakeReport(pending_new_child, ReportKind::kAck);
  ack.exchange_order_id = 600;
  ack.report_ts_ms = 1400;
  const ReportResult ack_result = engine_->OnOrderReport(ack);
  EXPECT_TRUE(ack_result.should_send_deferred_cancel);
  ASSERT_EQ(sender_.cancel_orders.size(), 2U);
  EXPECT_EQ(sender_.cancel_orders[1].child_id, pending_new_child);
  EXPECT_EQ(sender_.cancel_orders[1].exchange_order_id, 600U);
  EXPECT_TRUE(engine_->VerifyAllInvariants());

  // CancelAll again counts nothing still cancellable.
  EXPECT_EQ(engine_->CancelAll(), 0U);

  ExecutionReport cancel_live = MakeReport(live_child, ReportKind::kCanceled);
  cancel_live.exchange_order_id = 500;
  cancel_live.report_ts_ms = 1500;
  EXPECT_EQ(engine_->OnOrderReport(cancel_live).outcome,
            ReportOutcome::kApplied);
  EXPECT_EQ(engine_->GetParentState(11), ParentState::kCancelled);

  ExecutionReport cancel_pending =
      MakeReport(pending_new_child, ReportKind::kCanceled);
  cancel_pending.exchange_order_id = 600;
  cancel_pending.report_ts_ms = 1600;
  EXPECT_EQ(engine_->OnOrderReport(cancel_pending).outcome,
            ReportOutcome::kApplied);
  EXPECT_EQ(engine_->GetParentState(10), ParentState::kCancelled);
  EXPECT_TRUE(engine_->VerifyAllInvariants());
}

TEST_F(AlgoEngineTest, FillRecordsOwnFillExactlyOncePerUniqueTrade) {
  ParentSubmitRequest request = MakeValidRequest(20);
  request.total_qty = 500;
  ASSERT_EQ(engine_->SubmitParent(request).status, SubmitStatus::kAccepted);
  const ChildOrderId child_id = SendChild(20, 500, 10'000);
  Ack(child_id, 900);

  ExecutionReport fill = MakeReport(child_id, ReportKind::kFill);
  fill.exchange_order_id = 900;
  fill.trade_id = 1001;
  fill.exec_price = 10'000;
  fill.exec_qty = 100;
  fill.leaves_qty = 400;
  fill.report_ts_ms = 1100;
  const ReportResult first = engine_->OnOrderReport(fill);
  EXPECT_EQ(first.outcome, ReportOutcome::kApplied);
  ASSERT_EQ(market_data_.own_fills.size(), 1U);
  EXPECT_EQ(market_data_.own_fills[0].first, 600'000U);
  EXPECT_EQ(market_data_.own_fills[0].second, 100);
  EXPECT_TRUE(engine_->VerifyAllInvariants());

  // Duplicate trade_id must not double-record own fill or double-apply.
  const ReportResult dup = engine_->OnOrderReport(fill);
  EXPECT_EQ(dup.outcome, ReportOutcome::kDuplicateIgnored);
  EXPECT_EQ(market_data_.own_fills.size(), 1U);
  const algo::ParentOrder* parent = engine_->FindParent(20);
  ASSERT_NE(parent, nullptr);
  EXPECT_EQ(parent->filled_qty, 100);
  EXPECT_TRUE(engine_->VerifyAllInvariants());

  // A distinct trade_id is applied and recorded.
  ExecutionReport second_fill = fill;
  second_fill.trade_id = 1002;
  second_fill.exec_qty = 200;
  second_fill.leaves_qty = 200;
  second_fill.report_ts_ms = 1200;
  EXPECT_EQ(engine_->OnOrderReport(second_fill).outcome,
            ReportOutcome::kApplied);
  ASSERT_EQ(market_data_.own_fills.size(), 2U);
  EXPECT_EQ(market_data_.own_fills[1].second, 200);
  parent = engine_->FindParent(20);
  ASSERT_NE(parent, nullptr);
  EXPECT_EQ(parent->filled_qty, 300);
  EXPECT_EQ(parent->live_leaves, 200);
  EXPECT_TRUE(engine_->VerifyAllInvariants());

  // Fill remaining leaves completes the parent.
  ExecutionReport final_fill = MakeReport(child_id, ReportKind::kFill);
  final_fill.exchange_order_id = 900;
  final_fill.trade_id = 1003;
  final_fill.exec_price = 10'000;
  final_fill.exec_qty = 200;
  final_fill.leaves_qty = 0;
  final_fill.report_ts_ms = 1300;
  const ReportResult done = engine_->OnOrderReport(final_fill);
  EXPECT_EQ(done.outcome, ReportOutcome::kApplied);
  EXPECT_EQ(market_data_.own_fills.size(), 3U);
  EXPECT_EQ(engine_->GetParentState(20), ParentState::kCompleted);
  parent = engine_->FindParent(20);
  ASSERT_NE(parent, nullptr);
  EXPECT_EQ(parent->filled_qty, 500);
  EXPECT_EQ(parent->remaining_qty, 0);
  EXPECT_TRUE(engine_->VerifyAllInvariants());
}

TEST_F(AlgoEngineTest, SellOddLotParentCanSubmitOddLotChild) {
  ParentSubmitRequest req = MakeValidRequest(30);
  req.side = Side::kSell;
  req.total_qty = 250;
  req.lot_size = 100;
  ASSERT_EQ(engine_->SubmitParent(req).status, SubmitStatus::kAccepted);
  const ChildOrderId child_id = SendChild(30, 250, 10'000);
  Ack(child_id, 123);

  ExecutionReport fill = MakeReport(child_id, ReportKind::kFill);
  fill.exchange_order_id = 123;
  fill.trade_id = 777;
  fill.exec_price = 10'000;
  fill.exec_qty = 250;
  fill.leaves_qty = 0;
  fill.report_ts_ms = 1200;
  EXPECT_EQ(engine_->OnOrderReport(fill).outcome, ReportOutcome::kApplied);
  EXPECT_EQ(engine_->GetParentState(30), ParentState::kCompleted);
  EXPECT_TRUE(engine_->VerifyAllInvariants());
}

TEST_F(AlgoEngineTest, CancelSendFailureRevertsChildToLive) {
  Submit(1);
  const ChildOrderId child_id = SendChild(1, 100, 10'000);
  Ack(child_id, 88);

  sender_.send_cancel_result = false;
  EXPECT_TRUE(engine_->CancelParent(1));
  EXPECT_EQ(engine_->GetParentState(1), ParentState::kCancelling);
  EXPECT_TRUE(sender_.cancel_orders.empty());

  const auto snapshot = engine_->ChildTracker().GetSnapshot(child_id);
  ASSERT_TRUE(snapshot.has_value());
  EXPECT_EQ(snapshot->state, ChildState::kLive);
  EXPECT_FALSE(snapshot->cancel_pending_ack);
  const algo::ParentOrder* parent = engine_->FindParent(1);
  ASSERT_NE(parent, nullptr);
  EXPECT_EQ(parent->live_leaves, 100);
  EXPECT_EQ(parent->pending_cancel_leaves, 0);
  EXPECT_EQ(parent->remaining_qty, 900);
  EXPECT_TRUE(engine_->VerifyAllInvariants());

  // Retrying CancelParent on kCancelling dispatches the reverted kLive child.
  sender_.send_cancel_result = true;
  EXPECT_TRUE(engine_->CancelParent(1));
  EXPECT_EQ(engine_->GetParentState(1), ParentState::kCancelling);
  ASSERT_EQ(sender_.cancel_orders.size(), 1U);
  EXPECT_EQ(sender_.cancel_orders[0].child_id, child_id);
  const auto retried = engine_->ChildTracker().GetSnapshot(child_id);
  ASSERT_TRUE(retried.has_value());
  EXPECT_EQ(retried->state, ChildState::kPendingCancel);
  EXPECT_TRUE(engine_->VerifyAllInvariants());

  ExecutionReport canceled = MakeReport(child_id, ReportKind::kCanceled);
  canceled.exchange_order_id = 88;
  canceled.report_ts_ms = 1200;
  EXPECT_EQ(engine_->OnOrderReport(canceled).outcome, ReportOutcome::kApplied);
  EXPECT_EQ(engine_->GetParentState(1), ParentState::kCancelled);
  EXPECT_TRUE(engine_->VerifyAllInvariants());
}

TEST_F(AlgoEngineTest, DeferredCancelSendFailureRevertsChildToLive) {
  Submit(2);
  const ChildOrderId child_id = SendChild(2, 100, 10'000);
  EXPECT_TRUE(engine_->CancelParent(2));
  EXPECT_EQ(engine_->GetParentState(2), ParentState::kCancelling);
  EXPECT_TRUE(sender_.cancel_orders.empty());

  sender_.send_cancel_result = false;
  ExecutionReport ack = MakeReport(child_id, ReportKind::kAck);
  ack.exchange_order_id = 99;
  ack.report_ts_ms = 1500;
  const ReportResult result = engine_->OnOrderReport(ack);
  EXPECT_EQ(result.outcome, ReportOutcome::kApplied);
  EXPECT_FALSE(result.should_send_deferred_cancel);
  EXPECT_TRUE(sender_.cancel_orders.empty());

  const auto snapshot = engine_->ChildTracker().GetSnapshot(child_id);
  ASSERT_TRUE(snapshot.has_value());
  EXPECT_EQ(snapshot->state, ChildState::kLive);
  EXPECT_FALSE(snapshot->cancel_pending_ack);
  EXPECT_EQ(snapshot->exchange_order_id, 99U);
  const algo::ParentOrder* parent = engine_->FindParent(2);
  ASSERT_NE(parent, nullptr);
  EXPECT_EQ(parent->live_leaves, 100);
  EXPECT_EQ(parent->pending_cancel_leaves, 0);
  EXPECT_EQ(engine_->GetParentState(2), ParentState::kCancelling);
  EXPECT_TRUE(engine_->VerifyAllInvariants());
}

TEST_F(AlgoEngineTest, ReentrantCanceledDuringCancelParentFinalizesCancelled) {
  ParentSubmitRequest req = MakeValidRequest(3);
  req.side = Side::kBuy;
  req.total_qty = 100;
  req.lot_size = 100;
  ASSERT_EQ(engine_->SubmitParent(req).status, SubmitStatus::kAccepted);
  const ChildOrderId child_id = SendChild(3, 100, 10'000);
  Ack(child_id, 77);

  ExecutionReport fill = MakeReport(child_id, ReportKind::kFill);
  fill.exchange_order_id = 77;
  fill.trade_id = 501;
  fill.exec_price = 10'000;
  fill.exec_qty = 50;
  fill.leaves_qty = 50;
  fill.report_ts_ms = 1100;
  EXPECT_EQ(engine_->OnOrderReport(fill).outcome, ReportOutcome::kApplied);
  EXPECT_EQ(engine_->GetParentState(3), ParentState::kActive);
  EXPECT_TRUE(engine_->VerifyAllInvariants());

  sender_.on_send_cancel = [this, child_id](const CancelChildRequest& cancel) {
    ExecutionReport canceled = MakeReport(child_id, ReportKind::kCanceled);
    canceled.exchange_order_id = cancel.exchange_order_id;
    canceled.report_ts_ms = 1300;
    EXPECT_EQ(engine_->OnOrderReport(canceled).outcome,
              ReportOutcome::kApplied);
  };
  EXPECT_TRUE(engine_->CancelParent(3));
  sender_.on_send_cancel = nullptr;

  EXPECT_EQ(engine_->GetParentState(3), ParentState::kCancelled);
  const auto snapshot = engine_->ChildTracker().GetSnapshot(child_id);
  ASSERT_TRUE(snapshot.has_value());
  EXPECT_EQ(snapshot->state, ChildState::kCancelled);
  const algo::ParentOrder* parent = engine_->FindParent(3);
  ASSERT_NE(parent, nullptr);
  EXPECT_EQ(parent->filled_qty, 50);
  EXPECT_EQ(parent->remaining_qty, 50);
  EXPECT_EQ(parent->live_leaves, 0);
  EXPECT_EQ(parent->pending_cancel_leaves, 0);
  EXPECT_TRUE(engine_->VerifyAllInvariants());
}

TEST_F(AlgoEngineTest, CancelParentOnPausedParentCancelsActiveChildren) {
  Submit(4);
  const ChildOrderId child_id = SendChild(4, 100, 10'000);
  Ack(child_id, 55);
  EXPECT_TRUE(engine_->PauseParent(4));
  EXPECT_EQ(engine_->GetParentState(4), ParentState::kPaused);

  EXPECT_TRUE(engine_->CancelParent(4));
  EXPECT_EQ(engine_->GetParentState(4), ParentState::kCancelling);
  ASSERT_EQ(sender_.cancel_orders.size(), 1U);
  EXPECT_EQ(sender_.cancel_orders[0].child_id, child_id);
  EXPECT_EQ(sender_.cancel_orders[0].exchange_order_id, 55U);
  const auto snapshot = engine_->ChildTracker().GetSnapshot(child_id);
  ASSERT_TRUE(snapshot.has_value());
  EXPECT_EQ(snapshot->state, ChildState::kPendingCancel);
  EXPECT_TRUE(engine_->VerifyAllInvariants());

  ExecutionReport canceled = MakeReport(child_id, ReportKind::kCanceled);
  canceled.exchange_order_id = 55;
  canceled.report_ts_ms = 1400;
  EXPECT_EQ(engine_->OnOrderReport(canceled).outcome, ReportOutcome::kApplied);
  EXPECT_EQ(engine_->GetParentState(4), ParentState::kCancelled);
  EXPECT_TRUE(engine_->VerifyAllInvariants());
}

TEST_F(AlgoEngineTest, SubmitChildOrderValidatesQtyPriceTickAndLimit) {
  ParentSubmitRequest buy_req = MakeValidRequest(5);
  buy_req.limit_price = 10'000;
  buy_req.tick_size = 100;
  ASSERT_EQ(engine_->SubmitParent(buy_req).status, SubmitStatus::kAccepted);

  auto expect_rejected = [&](Qty qty, Price price, OrderType type) {
    ChildOrderId child_id = 0;
    EXPECT_FALSE(engine_->SubmitChildOrder(5, qty, price, type, &child_id));
    EXPECT_EQ(child_id, 0U);
    EXPECT_TRUE(sender_.new_orders.empty());
    EXPECT_EQ(engine_->ChildTracker().Size(), 0U);
    const algo::ParentOrder* parent = engine_->FindParent(5);
    ASSERT_NE(parent, nullptr);
    EXPECT_EQ(parent->remaining_qty, 1000);
    EXPECT_EQ(parent->pending_new_leaves, 0);
    EXPECT_TRUE(engine_->VerifyAllInvariants());
  };

  expect_rejected(0, 10'000, OrderType::kLimit);
  expect_rejected(-100, 10'000, OrderType::kLimit);
  expect_rejected(1100, 10'000, OrderType::kLimit);
  expect_rejected(150, 10'000, OrderType::kLimit);

  expect_rejected(100, 0, OrderType::kLimit);
  expect_rejected(100, -100, OrderType::kLimit);
  expect_rejected(100, 10'050, OrderType::kLimit);
  expect_rejected(100, 10'100, OrderType::kLimit);
  expect_rejected(100, 10'050, OrderType::kIOC);
  expect_rejected(100, 10'100, OrderType::kFOK);

  // kMarket with price == 0 is allowed.
  ChildOrderId market_child = 0;
  EXPECT_TRUE(engine_->SubmitChildOrder(5, 100, 0, OrderType::kMarket,
                                        &market_child));
  EXPECT_NE(market_child, 0U);
  EXPECT_EQ(sender_.new_orders.size(), 1U);
  EXPECT_TRUE(engine_->VerifyAllInvariants());

  ParentSubmitRequest sell_req = MakeValidRequest(6);
  sell_req.side = Side::kSell;
  sell_req.total_qty = 1000;
  sell_req.limit_price = 10'000;
  sell_req.tick_size = 100;
  ASSERT_EQ(engine_->SubmitParent(sell_req).status, SubmitStatus::kAccepted);
  ChildOrderId child_id = 0;
  EXPECT_FALSE(engine_->SubmitChildOrder(6, 100, 9'900, OrderType::kLimit,
                                         &child_id));
  EXPECT_EQ(child_id, 0U);
  EXPECT_TRUE(engine_->VerifyAllInvariants());
  EXPECT_TRUE(engine_->SubmitChildOrder(6, 100, 10'000, OrderType::kLimit,
                                        &child_id));
  EXPECT_NE(child_id, 0U);
  EXPECT_TRUE(engine_->VerifyAllInvariants());
}

TEST_F(AlgoEngineTest, TimerDelegatesToHierarchicalWheel) {
  int fired = 0;
  const algo::TimerId timer_id =
      engine_->TimerWheel().ScheduleAfter(50, [&fired](algo::TimerId) {
        ++fired;
      });
  EXPECT_NE(timer_id, algo::kInvalidTimerId);
  clock_.now_ms = 1049;
  EXPECT_EQ(engine_->OnTimerTick(), 0U);
  clock_.now_ms = 1050;
  EXPECT_EQ(engine_->OnTimerTick(), 1U);
  EXPECT_EQ(fired, 1);
  EXPECT_EQ(engine_->OnTimerAdvanceTo(1100), 0U);
}

}  // namespace
