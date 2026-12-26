#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <vector>

#include "algo/child_order_tracker.h"
#include "algo/parent_order_manager.h"

namespace {

using algo::CancelChildRequest;
using algo::CancelRequestStatus;
using algo::ChildOrderId;
using algo::ChildOrderRequest;
using algo::ChildOrderSnapshot;
using algo::ChildOrderTracker;
using algo::ChildState;
using algo::ExecutionReport;
using algo::OrderId;
using algo::ParentOrder;
using algo::ParentOrderId;
using algo::ParentOrderManager;
using algo::ParentOrderParams;
using algo::ParentState;
using algo::Qty;
using algo::ReportKind;
using algo::ReportOutcome;
using algo::ReportResult;
using algo::Side;
using algo::TimestampMs;
using algo::TradeId;

ParentOrderParams MakeParentParams(ParentOrderId id, Qty total,
                                   Side side = Side::kBuy, Qty lot = 100) {
  ParentOrderParams params;
  params.parent_id = id;
  params.symbol_id = 600'000;
  params.account_id = 42;
  params.algo_type = algo::AlgoType::kTwap;
  params.side = side;
  params.total_qty = total;
  params.lot_size = lot;
  params.limit_price = 0;
  params.start_ts_ms = 1'000;
  params.end_ts_ms = 2'000;
  return params;
}

ChildOrderRequest MakeChildRequest(ParentOrderId parent_id,
                                   ChildOrderId child_id, Qty qty,
                                   TimestampMs submit_ts_ms = 10) {
  ChildOrderRequest req;
  req.parent_id = parent_id;
  req.child_id = child_id;
  req.symbol_id = 600'000;
  req.account_id = 42;
  req.side = Side::kBuy;
  req.order_type = algo::OrderType::kLimit;
  req.price = 10'000;
  req.qty = qty;
  req.submit_ts_ms = submit_ts_ms;
  return req;
}

ExecutionReport MakeReport(ChildOrderId child_id, ReportKind kind,
                           TimestampMs ts) {
  ExecutionReport report;
  report.child_id = child_id;
  report.kind = kind;
  report.report_ts_ms = ts;
  return report;
}

ExecutionReport MakeAck(ChildOrderId child_id, OrderId exchange_id,
                        TimestampMs ts) {
  ExecutionReport report = MakeReport(child_id, ReportKind::kAck, ts);
  report.exchange_order_id = exchange_id;
  return report;
}

ExecutionReport MakeFill(ChildOrderId child_id, OrderId exchange_id,
                         Qty exec_qty, Qty leaves_qty, TradeId trade_id,
                         TimestampMs ts) {
  ExecutionReport report = MakeReport(child_id, ReportKind::kFill, ts);
  report.exchange_order_id = exchange_id;
  report.exec_qty = exec_qty;
  report.leaves_qty = leaves_qty;
  report.trade_id = trade_id;
  return report;
}

const ParentOrder& GetParent(const ParentOrderManager& mgr, ParentOrderId id) {
  const ParentOrder* order = mgr.Find(id);
  if (order == nullptr) {
    ADD_FAILURE() << "missing parent order " << id;
    static const ParentOrder kDummy{};
    return kDummy;
  }
  return *order;
}

// Creates an active parent order and returns it.
void CreateActiveParent(ParentOrderManager& mgr, ParentOrderId id, Qty total) {
  ASSERT_TRUE(mgr.CreateParent(MakeParentParams(id, total)));
  ASSERT_TRUE(mgr.Activate(id));
  ASSERT_TRUE(mgr.VerifyAllInvariants());
}

// Registers a child and completes the kAck handshake.
void RegisterLiveChild(ParentOrderManager& mgr, ChildOrderTracker& tracker,
                       ParentOrderId parent_id, ChildOrderId child_id, Qty qty,
                       OrderId exchange_id) {
  ASSERT_TRUE(
      tracker.RegisterNewChild(mgr, MakeChildRequest(parent_id, child_id, qty)));
  const ReportResult ack =
      tracker.OnReport(mgr, MakeAck(child_id, exchange_id, 20));
  ASSERT_EQ(ack.outcome, ReportOutcome::kApplied);
  ASSERT_TRUE(mgr.VerifyAllInvariants());
}

// ---------------------------------------------------------------------------
// RegisterNewChild + RollbackNewChild
// ---------------------------------------------------------------------------
TEST(ChildOrderTrackerTest, RegisterNewChildAndRollback) {
  ParentOrderManager mgr;
  CreateActiveParent(mgr, 1, 1'000);
  ChildOrderTracker tracker;

  ASSERT_TRUE(
      tracker.RegisterNewChild(mgr, MakeChildRequest(1, 10, 300, 111)));
  EXPECT_EQ(tracker.Size(), 1U);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  const algo::ParentOrder& parent = GetParent(mgr, 1);
  EXPECT_EQ(parent.remaining_qty, 700);
  EXPECT_EQ(parent.pending_new_leaves, 300);
  EXPECT_EQ(parent.live_leaves, 0);
  EXPECT_EQ(parent.filled_qty, 0);

  const algo::ChildOrderRecord* record = tracker.Find(10);
  ASSERT_NE(record, nullptr);
  EXPECT_EQ(record->parent_id, 1U);
  EXPECT_EQ(record->child_id, 10U);
  EXPECT_EQ(record->exchange_order_id, 0U);
  EXPECT_EQ(record->symbol_id, 600'000U);
  EXPECT_EQ(record->side, Side::kBuy);
  EXPECT_EQ(record->order_type, algo::OrderType::kLimit);
  EXPECT_EQ(record->price, 10'000);
  EXPECT_EQ(record->orig_qty, 300);
  EXPECT_EQ(record->filled_qty, 0);
  EXPECT_EQ(record->leaves_qty, 300);
  EXPECT_EQ(record->state, ChildState::kPendingNew);
  EXPECT_FALSE(record->cancel_pending_ack);
  EXPECT_EQ(record->last_update_ts_ms, 111);

  // Duplicate child_id rejected without touching parent buckets.
  EXPECT_FALSE(
      tracker.RegisterNewChild(mgr, MakeChildRequest(1, 10, 100, 200)));
  EXPECT_EQ(tracker.Size(), 1U);
  EXPECT_EQ(GetParent(mgr, 1).remaining_qty, 700);
  EXPECT_EQ(GetParent(mgr, 1).pending_new_leaves, 300);

  // Non-positive qty rejected.
  EXPECT_FALSE(tracker.RegisterNewChild(mgr, MakeChildRequest(1, 11, 0)));
  EXPECT_FALSE(tracker.RegisterNewChild(mgr, MakeChildRequest(1, 12, -100)));
  EXPECT_EQ(tracker.Size(), 1U);

  // Unknown parent rejected; reservation failure leaves no record.
  EXPECT_FALSE(tracker.RegisterNewChild(mgr, MakeChildRequest(99, 13, 100)));
  EXPECT_EQ(tracker.Size(), 1U);

  // Buy non-lot-multiple rejected by parent reservation => no record.
  EXPECT_FALSE(tracker.RegisterNewChild(mgr, MakeChildRequest(1, 14, 150)));
  EXPECT_EQ(tracker.Size(), 1U);
  EXPECT_EQ(tracker.Find(14), nullptr);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  // SendNewOrder == false rollback removes the unsent record and restores
  // remaining_qty.
  EXPECT_TRUE(tracker.RollbackNewChild(mgr, 10));
  EXPECT_EQ(tracker.Size(), 0U);
  EXPECT_EQ(tracker.Find(10), nullptr);
  EXPECT_FALSE(tracker.GetSnapshot(10).has_value());
  EXPECT_EQ(GetParent(mgr, 1).remaining_qty, 1'000);
  EXPECT_EQ(GetParent(mgr, 1).pending_new_leaves, 0);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  // Second rollback is a no-op failure.
  EXPECT_FALSE(tracker.RollbackNewChild(mgr, 10));

  // Deferred-cancel flag does not block rollback of an unsent order.
  ASSERT_TRUE(tracker.RegisterNewChild(mgr, MakeChildRequest(1, 20, 100)));
  CancelChildRequest out_req;
  EXPECT_EQ(tracker.RequestCancel(mgr, 20, 300, &out_req),
            CancelRequestStatus::kDeferredPendingAck);
  EXPECT_TRUE(tracker.Find(20)->cancel_pending_ack);
  EXPECT_TRUE(tracker.RollbackNewChild(mgr, 20));
  EXPECT_EQ(tracker.Size(), 0U);
  EXPECT_EQ(GetParent(mgr, 1).remaining_qty, 1'000);
  EXPECT_EQ(GetParent(mgr, 1).pending_new_leaves, 0);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

// ---------------------------------------------------------------------------
// Duplicate (child_id, trade_id) fill idempotency
// ---------------------------------------------------------------------------
TEST(ChildOrderTrackerTest, DuplicateFillIgnored) {
  ParentOrderManager mgr;
  ChildOrderTracker tracker;
  CreateActiveParent(mgr, 1, 1'000);
  RegisterLiveChild(mgr, tracker, 1, 10, 200, 555);

  EXPECT_EQ(GetParent(mgr, 1).pending_new_leaves, 0);
  EXPECT_EQ(GetParent(mgr, 1).live_leaves, 200);
  ASSERT_NE(tracker.Find(10), nullptr);
  EXPECT_EQ(tracker.Find(10)->exchange_order_id, 555U);
  EXPECT_EQ(tracker.Find(10)->state, ChildState::kLive);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  const ExecutionReport fill =
      MakeFill(10, 555, 50, 150, 9001, 30);
  const ReportResult first = tracker.OnReport(mgr, fill);
  EXPECT_EQ(first.outcome, ReportOutcome::kApplied);
  EXPECT_EQ(first.parent_id, 1U);
  EXPECT_EQ(first.child_id, 10U);
  EXPECT_FALSE(first.should_pause_parent);
  EXPECT_EQ(tracker.Find(10)->filled_qty, 50);
  EXPECT_EQ(tracker.Find(10)->leaves_qty, 150);
  EXPECT_EQ(GetParent(mgr, 1).filled_qty, 50);
  EXPECT_EQ(GetParent(mgr, 1).live_leaves, 150);
  EXPECT_EQ(GetParent(mgr, 1).remaining_qty, 800);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  // Exact duplicate is ignored: no double fill, no bucket drift.
  const ReportResult duplicate = tracker.OnReport(mgr, fill);
  EXPECT_EQ(duplicate.outcome, ReportOutcome::kDuplicateIgnored);
  EXPECT_FALSE(duplicate.should_pause_parent);
  EXPECT_EQ(tracker.Find(10)->filled_qty, 50);
  EXPECT_EQ(tracker.Find(10)->leaves_qty, 150);
  EXPECT_EQ(GetParent(mgr, 1).filled_qty, 50);
  EXPECT_EQ(GetParent(mgr, 1).live_leaves, 150);
  EXPECT_EQ(GetParent(mgr, 1).remaining_qty, 800);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  // Same trade_id with different numbers is still ignored by idempotency.
  const ExecutionReport tampered =
      MakeFill(10, 555, 150, 0, 9001, 40);
  const ReportResult tampered_result = tracker.OnReport(mgr, tampered);
  EXPECT_EQ(tampered_result.outcome, ReportOutcome::kDuplicateIgnored);
  EXPECT_FALSE(tampered_result.should_pause_parent);
  EXPECT_EQ(tracker.Find(10)->filled_qty, 50);
  EXPECT_EQ(tracker.Find(10)->leaves_qty, 150);
  EXPECT_EQ(GetParent(mgr, 1).filled_qty, 50);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

// ---------------------------------------------------------------------------
// Partial fills then full fill, leaves cross-checked at each step
// ---------------------------------------------------------------------------
TEST(ChildOrderTrackerTest, PartialThenFullFill) {
  ParentOrderManager mgr;
  ChildOrderTracker tracker;
  CreateActiveParent(mgr, 1, 300);
  RegisterLiveChild(mgr, tracker, 1, 10, 300, 101);

  const ReportResult r1 = tracker.OnReport(mgr, MakeFill(10, 101, 100, 200, 1, 30));
  EXPECT_EQ(r1.outcome, ReportOutcome::kApplied);
  EXPECT_EQ(tracker.Find(10)->state, ChildState::kLive);
  EXPECT_EQ(tracker.Find(10)->filled_qty, 100);
  EXPECT_EQ(tracker.Find(10)->leaves_qty, 200);
  EXPECT_EQ(GetParent(mgr, 1).filled_qty, 100);
  EXPECT_EQ(GetParent(mgr, 1).live_leaves, 200);
  EXPECT_EQ(GetParent(mgr, 1).remaining_qty, 0);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  const ReportResult r2 = tracker.OnReport(mgr, MakeFill(10, 101, 150, 50, 2, 40));
  EXPECT_EQ(r2.outcome, ReportOutcome::kApplied);
  EXPECT_EQ(tracker.Find(10)->state, ChildState::kLive);
  EXPECT_EQ(tracker.Find(10)->filled_qty, 250);
  EXPECT_EQ(tracker.Find(10)->leaves_qty, 50);
  EXPECT_EQ(GetParent(mgr, 1).filled_qty, 250);
  EXPECT_EQ(GetParent(mgr, 1).live_leaves, 50);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  const ReportResult r3 = tracker.OnReport(mgr, MakeFill(10, 101, 50, 0, 3, 50));
  EXPECT_EQ(r3.outcome, ReportOutcome::kApplied);
  EXPECT_EQ(tracker.Find(10)->state, ChildState::kFilled);
  EXPECT_EQ(tracker.Find(10)->filled_qty, 300);
  EXPECT_EQ(tracker.Find(10)->leaves_qty, 0);
  EXPECT_FALSE(tracker.Find(10)->cancel_pending_ack);

  const algo::ParentOrder& parent = GetParent(mgr, 1);
  EXPECT_EQ(parent.state, ParentState::kCompleted);
  EXPECT_EQ(parent.filled_qty, 300);
  EXPECT_EQ(parent.pending_new_leaves, 0);
  EXPECT_EQ(parent.live_leaves, 0);
  EXPECT_EQ(parent.pending_cancel_leaves, 0);
  EXPECT_EQ(parent.remaining_qty, 0);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

// ---------------------------------------------------------------------------
// leaves_qty mismatch triggers reconcile pause
// ---------------------------------------------------------------------------
TEST(ChildOrderTrackerTest, LeavesQtyMismatchPausesParent) {
  ParentOrderManager mgr;
  ChildOrderTracker tracker;
  CreateActiveParent(mgr, 1, 1'000);
  RegisterLiveChild(mgr, tracker, 1, 10, 300, 55);

  // Tracked leaves is 300; exec 100 must report leaves 200, not 300.
  const ReportResult mismatch =
      tracker.OnReport(mgr, MakeFill(10, 55, 100, 300, 1, 30));
  EXPECT_EQ(mismatch.outcome, ReportOutcome::kReconcileMismatch);
  EXPECT_TRUE(mismatch.should_pause_parent);
  EXPECT_EQ(mismatch.parent_id, 1U);
  EXPECT_EQ(mismatch.child_id, 10U);

  const ParentOrder& parent = GetParent(mgr, 1);
  EXPECT_EQ(parent.state, ParentState::kPaused);
  EXPECT_EQ(parent.filled_qty, 0);
  EXPECT_EQ(parent.pending_new_leaves, 0);
  EXPECT_EQ(parent.live_leaves, 300);
  EXPECT_EQ(parent.pending_cancel_leaves, 0);
  EXPECT_EQ(parent.remaining_qty, 700);

  const algo::ChildOrderRecord* record = tracker.Find(10);
  ASSERT_NE(record, nullptr);
  EXPECT_EQ(record->state, ChildState::kLive);
  EXPECT_EQ(record->filled_qty, 0);
  EXPECT_EQ(record->leaves_qty, 300);
  EXPECT_TRUE(record->seen_trade_ids.empty());
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  // State was not corrupted: resuming and applying the correct report works.
  ASSERT_TRUE(mgr.Resume(1));
  const ReportResult ok = tracker.OnReport(mgr, MakeFill(10, 55, 100, 200, 1, 35));
  EXPECT_EQ(ok.outcome, ReportOutcome::kApplied);
  EXPECT_EQ(tracker.Find(10)->filled_qty, 100);
  EXPECT_EQ(tracker.Find(10)->leaves_qty, 200);
  EXPECT_EQ(GetParent(mgr, 1).filled_qty, 100);
  EXPECT_EQ(GetParent(mgr, 1).live_leaves, 200);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  // Report whose leaves are too small (100 instead of 150) also mismatches.
  const ReportResult too_small =
      tracker.OnReport(mgr, MakeFill(10, 55, 50, 100, 2, 40));
  EXPECT_EQ(too_small.outcome, ReportOutcome::kReconcileMismatch);
  EXPECT_TRUE(too_small.should_pause_parent);
  EXPECT_EQ(GetParent(mgr, 1).state, ParentState::kPaused);
  EXPECT_EQ(tracker.Find(10)->filled_qty, 100);
  EXPECT_EQ(tracker.Find(10)->leaves_qty, 200);
  EXPECT_EQ(GetParent(mgr, 1).filled_qty, 100);
  EXPECT_EQ(GetParent(mgr, 1).live_leaves, 200);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

// ---------------------------------------------------------------------------
// Invalid exec_qty (<= 0 or > leaves) triggers reconcile pause
// ---------------------------------------------------------------------------
TEST(ChildOrderTrackerTest, InvalidExecQtyPausesParent) {
  const auto run_case = [](Qty exec_qty, Qty report_leaves,
                           TradeId trade_id) {
    ParentOrderManager mgr;
    ChildOrderTracker tracker;
    CreateActiveParent(mgr, 1, 1'000);
    RegisterLiveChild(mgr, tracker, 1, 10, 300, 55);

    const ReportResult result = tracker.OnReport(
        mgr, MakeFill(10, 55, exec_qty, report_leaves, trade_id, 30));
    EXPECT_EQ(result.outcome, ReportOutcome::kReconcileMismatch);
    EXPECT_TRUE(result.should_pause_parent);

    const ParentOrder& parent = GetParent(mgr, 1);
    EXPECT_EQ(parent.state, ParentState::kPaused);
    EXPECT_EQ(parent.filled_qty, 0);
    EXPECT_EQ(parent.live_leaves, 300);
    EXPECT_EQ(parent.remaining_qty, 700);

    const algo::ChildOrderRecord* record = tracker.Find(10);
    ASSERT_NE(record, nullptr);
    EXPECT_EQ(record->filled_qty, 0);
    EXPECT_EQ(record->leaves_qty, 300);
    EXPECT_EQ(record->state, ChildState::kLive);
    EXPECT_TRUE(record->seen_trade_ids.empty());
    EXPECT_TRUE(mgr.VerifyAllInvariants());
  };

  run_case(0, 300, 1);
  run_case(-50, 350, 2);
  run_case(301, 0, 3);
  run_case(500, 0, 4);
}

// ---------------------------------------------------------------------------
// kCancelReject on kPendingCancel reverts child to kLive
// ---------------------------------------------------------------------------
TEST(ChildOrderTrackerTest, CancelRejectRevertsToLive) {
  ParentOrderManager mgr;
  ChildOrderTracker tracker;
  CreateActiveParent(mgr, 1, 1'000);
  RegisterLiveChild(mgr, tracker, 1, 10, 300, 777);

  CancelChildRequest out_req;
  const CancelRequestStatus status = tracker.RequestCancel(mgr, 10, 500, &out_req);
  EXPECT_EQ(status, CancelRequestStatus::kSendCancelNow);
  EXPECT_EQ(out_req.parent_id, 1U);
  EXPECT_EQ(out_req.child_id, 10U);
  EXPECT_EQ(out_req.exchange_order_id, 777U);
  EXPECT_EQ(out_req.symbol_id, 600'000U);
  EXPECT_EQ(out_req.request_ts_ms, 500);

  EXPECT_EQ(tracker.Find(10)->state, ChildState::kPendingCancel);
  EXPECT_EQ(tracker.Find(10)->last_update_ts_ms, 500);
  EXPECT_EQ(GetParent(mgr, 1).live_leaves, 0);
  EXPECT_EQ(GetParent(mgr, 1).pending_cancel_leaves, 300);
  EXPECT_EQ(GetParent(mgr, 1).remaining_qty, 700);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  // Idempotent cancel while pending-cancel.
  EXPECT_EQ(tracker.RequestCancel(mgr, 10, 510),
            CancelRequestStatus::kAlreadyPendingCancel);
  EXPECT_EQ(GetParent(mgr, 1).pending_cancel_leaves, 300);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  const ReportResult reject =
      tracker.OnReport(mgr, MakeReport(10, ReportKind::kCancelReject, 600));
  EXPECT_EQ(reject.outcome, ReportOutcome::kApplied);
  EXPECT_FALSE(reject.should_pause_parent);
  EXPECT_EQ(tracker.Find(10)->state, ChildState::kLive);
  EXPECT_EQ(tracker.Find(10)->leaves_qty, 300);
  EXPECT_EQ(tracker.Find(10)->last_update_ts_ms, 600);

  const ParentOrder& parent = GetParent(mgr, 1);
  EXPECT_EQ(parent.state, ParentState::kActive);
  EXPECT_EQ(parent.pending_cancel_leaves, 0);
  EXPECT_EQ(parent.live_leaves, 300);
  EXPECT_EQ(parent.remaining_qty, 700);
  EXPECT_EQ(parent.filled_qty, 0);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  // Duplicate cancel-reject when already live is harmless.
  const ReportResult duplicate =
      tracker.OnReport(mgr, MakeReport(10, ReportKind::kCancelReject, 610));
  EXPECT_EQ(duplicate.outcome, ReportOutcome::kDuplicateIgnored);
  EXPECT_EQ(GetParent(mgr, 1).pending_cancel_leaves, 0);
  EXPECT_EQ(GetParent(mgr, 1).live_leaves, 300);
  EXPECT_EQ(GetParent(mgr, 1).remaining_qty, 700);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

// ---------------------------------------------------------------------------
// Fill-before-cancel race
// ---------------------------------------------------------------------------
TEST(ChildOrderTrackerTest, FillBeforeCancelRace) {
  ParentOrderManager mgr;
  ChildOrderTracker tracker;
  CreateActiveParent(mgr, 1, 200);
  RegisterLiveChild(mgr, tracker, 1, 10, 200, 88);

  CancelChildRequest out_req;
  ASSERT_EQ(tracker.RequestCancel(mgr, 10, 500, &out_req),
            CancelRequestStatus::kSendCancelNow);
  EXPECT_EQ(tracker.Find(10)->state, ChildState::kPendingCancel);
  EXPECT_EQ(GetParent(mgr, 1).pending_cancel_leaves, 200);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  // Full fill arrives while cancel is pending.
  const ReportResult fill = tracker.OnReport(mgr, MakeFill(10, 88, 200, 0, 1, 550));
  EXPECT_EQ(fill.outcome, ReportOutcome::kApplied);
  EXPECT_EQ(tracker.Find(10)->state, ChildState::kFilled);
  EXPECT_EQ(tracker.Find(10)->filled_qty, 200);
  EXPECT_EQ(tracker.Find(10)->leaves_qty, 0);
  EXPECT_FALSE(tracker.Find(10)->cancel_pending_ack);

  const ParentOrder& parent = GetParent(mgr, 1);
  EXPECT_EQ(parent.state, ParentState::kCompleted);
  EXPECT_EQ(parent.filled_qty, 200);
  EXPECT_EQ(parent.pending_cancel_leaves, 0);
  EXPECT_EQ(parent.remaining_qty, 0);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  // Late cancel-reject must keep kFilled and not touch remaining_qty.
  const ReportResult cancel_reject =
      tracker.OnReport(mgr, MakeReport(10, ReportKind::kCancelReject, 560));
  EXPECT_EQ(cancel_reject.outcome, ReportOutcome::kDuplicateIgnored);
  EXPECT_EQ(tracker.Find(10)->state, ChildState::kFilled);
  EXPECT_EQ(GetParent(mgr, 1).filled_qty, 200);
  EXPECT_EQ(GetParent(mgr, 1).remaining_qty, 0);
  EXPECT_EQ(GetParent(mgr, 1).state, ParentState::kCompleted);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  // Late cancel confirmation is also ignored.
  const ReportResult canceled =
      tracker.OnReport(mgr, MakeReport(10, ReportKind::kCanceled, 570));
  EXPECT_EQ(canceled.outcome, ReportOutcome::kDuplicateIgnored);
  EXPECT_EQ(tracker.Find(10)->state, ChildState::kFilled);
  EXPECT_EQ(GetParent(mgr, 1).filled_qty, 200);
  EXPECT_EQ(GetParent(mgr, 1).remaining_qty, 0);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  EXPECT_EQ(tracker.RequestCancel(mgr, 10, 580),
            CancelRequestStatus::kAlreadyTerminal);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

// ---------------------------------------------------------------------------
// Deferred cancel while kPendingNew, replayed after kAck
// ---------------------------------------------------------------------------
TEST(ChildOrderTrackerTest, DeferredCancelPendingNew) {
  ParentOrderManager mgr;
  ChildOrderTracker tracker;
  CreateActiveParent(mgr, 1, 1'000);

  ASSERT_TRUE(
      tracker.RegisterNewChild(mgr, MakeChildRequest(1, 10, 300, 100)));
  CancelChildRequest untouched;
  untouched.parent_id = 42;
  untouched.child_id = 43;
  const CancelRequestStatus status =
      tracker.RequestCancel(mgr, 10, 500, &untouched);
  EXPECT_EQ(status, CancelRequestStatus::kDeferredPendingAck);
  EXPECT_EQ(untouched.parent_id, 42U);
  EXPECT_EQ(untouched.child_id, 43U);

  EXPECT_EQ(tracker.Find(10)->state, ChildState::kPendingNew);
  EXPECT_TRUE(tracker.Find(10)->cancel_pending_ack);
  EXPECT_EQ(tracker.Find(10)->last_update_ts_ms, 500);
  EXPECT_EQ(GetParent(mgr, 1).pending_new_leaves, 300);
  EXPECT_EQ(GetParent(mgr, 1).live_leaves, 0);
  EXPECT_EQ(GetParent(mgr, 1).pending_cancel_leaves, 0);
  EXPECT_EQ(GetParent(mgr, 1).remaining_qty, 700);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  // Repeated deferred cancel remains deferred and idempotent.
  EXPECT_EQ(tracker.RequestCancel(mgr, 10, 510),
            CancelRequestStatus::kDeferredPendingAck);
  EXPECT_TRUE(tracker.Find(10)->cancel_pending_ack);
  EXPECT_EQ(GetParent(mgr, 1).pending_new_leaves, 300);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  const ReportResult ack =
      tracker.OnReport(mgr, MakeAck(10, 777, 600));
  EXPECT_EQ(ack.outcome, ReportOutcome::kApplied);
  EXPECT_FALSE(ack.should_pause_parent);
  EXPECT_TRUE(ack.should_send_deferred_cancel);
  EXPECT_EQ(ack.parent_id, 1U);
  EXPECT_EQ(ack.child_id, 10U);
  EXPECT_EQ(ack.deferred_cancel_req.parent_id, 1U);
  EXPECT_EQ(ack.deferred_cancel_req.child_id, 10U);
  EXPECT_EQ(ack.deferred_cancel_req.exchange_order_id, 777U);
  EXPECT_EQ(ack.deferred_cancel_req.symbol_id, 600'000U);
  EXPECT_EQ(ack.deferred_cancel_req.request_ts_ms, 600);

  const algo::ChildOrderRecord* record = tracker.Find(10);
  ASSERT_NE(record, nullptr);
  EXPECT_EQ(record->exchange_order_id, 777U);
  EXPECT_EQ(record->state, ChildState::kPendingCancel);
  EXPECT_FALSE(record->cancel_pending_ack);
  EXPECT_EQ(record->last_update_ts_ms, 600);

  const ParentOrder& parent = GetParent(mgr, 1);
  EXPECT_EQ(parent.pending_new_leaves, 0);
  EXPECT_EQ(parent.live_leaves, 0);
  EXPECT_EQ(parent.pending_cancel_leaves, 300);
  EXPECT_EQ(parent.remaining_qty, 700);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

TEST(ChildOrderTrackerTest, DeferredCancelAfterPartialFillBeforeAck) {
  ParentOrderManager mgr;
  ChildOrderTracker tracker;
  CreateActiveParent(mgr, 2, 1'000);

  ASSERT_TRUE(
      tracker.RegisterNewChild(mgr, MakeChildRequest(2, 20, 300, 100)));

  // Partial fill before ack: child stays kPendingNew, buckets follow leaves.
  const ReportResult fill =
      tracker.OnReport(mgr, MakeFill(20, 999, 100, 200, 5, 150));
  EXPECT_EQ(fill.outcome, ReportOutcome::kApplied);
  EXPECT_EQ(tracker.Find(20)->state, ChildState::kPendingNew);
  EXPECT_EQ(tracker.Find(20)->filled_qty, 100);
  EXPECT_EQ(tracker.Find(20)->leaves_qty, 200);
  EXPECT_EQ(tracker.Find(20)->exchange_order_id, 999U);
  EXPECT_EQ(GetParent(mgr, 2).filled_qty, 100);
  EXPECT_EQ(GetParent(mgr, 2).pending_new_leaves, 200);
  EXPECT_EQ(GetParent(mgr, 2).remaining_qty, 700);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  EXPECT_EQ(tracker.RequestCancel(mgr, 20, 500),
            CancelRequestStatus::kDeferredPendingAck);
  EXPECT_TRUE(tracker.Find(20)->cancel_pending_ack);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  // Ack moves only the remaining leaves pending_new -> live -> pending_cancel.
  const ReportResult ack = tracker.OnReport(mgr, MakeAck(20, 999, 600));
  EXPECT_EQ(ack.outcome, ReportOutcome::kApplied);
  EXPECT_TRUE(ack.should_send_deferred_cancel);
  EXPECT_EQ(ack.deferred_cancel_req.exchange_order_id, 999U);
  EXPECT_EQ(tracker.Find(20)->state, ChildState::kPendingCancel);
  EXPECT_EQ(tracker.Find(20)->leaves_qty, 200);

  const ParentOrder& parent = GetParent(mgr, 2);
  EXPECT_EQ(parent.filled_qty, 100);
  EXPECT_EQ(parent.pending_new_leaves, 0);
  EXPECT_EQ(parent.live_leaves, 0);
  EXPECT_EQ(parent.pending_cancel_leaves, 200);
  EXPECT_EQ(parent.remaining_qty, 700);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  // Remaining leaves fill while cancel is pending.
  const ReportResult tail =
      tracker.OnReport(mgr, MakeFill(20, 999, 200, 0, 6, 650));
  EXPECT_EQ(tail.outcome, ReportOutcome::kApplied);
  EXPECT_EQ(tracker.Find(20)->state, ChildState::kFilled);
  EXPECT_EQ(tracker.Find(20)->filled_qty, 300);
  EXPECT_EQ(tracker.Find(20)->leaves_qty, 0);
  EXPECT_EQ(GetParent(mgr, 2).filled_qty, 300);
  EXPECT_EQ(GetParent(mgr, 2).pending_cancel_leaves, 0);
  EXPECT_EQ(GetParent(mgr, 2).remaining_qty, 700);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

TEST(ChildOrderTrackerTest, FullFillBeforeAckThenLateAckIgnored) {
  ParentOrderManager mgr;
  ChildOrderTracker tracker;
  CreateActiveParent(mgr, 3, 200);

  ASSERT_TRUE(
      tracker.RegisterNewChild(mgr, MakeChildRequest(3, 30, 200, 100)));
  const ReportResult fill =
      tracker.OnReport(mgr, MakeFill(30, 123, 200, 0, 1, 150));
  EXPECT_EQ(fill.outcome, ReportOutcome::kApplied);
  EXPECT_EQ(tracker.Find(30)->state, ChildState::kFilled);
  EXPECT_EQ(tracker.Find(30)->leaves_qty, 0);
  EXPECT_EQ(GetParent(mgr, 3).state, ParentState::kCompleted);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  const ReportResult late_ack = tracker.OnReport(mgr, MakeAck(30, 123, 160));
  EXPECT_EQ(late_ack.outcome, ReportOutcome::kDuplicateIgnored);
  EXPECT_FALSE(late_ack.should_pause_parent);
  EXPECT_EQ(tracker.Find(30)->state, ChildState::kFilled);
  EXPECT_EQ(tracker.Find(30)->exchange_order_id, 123U);
  EXPECT_EQ(GetParent(mgr, 3).filled_qty, 200);
  EXPECT_EQ(GetParent(mgr, 3).remaining_qty, 0);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

// ---------------------------------------------------------------------------
// ExportSnapshots / ActiveChildren / queries
// ---------------------------------------------------------------------------
TEST(ChildOrderTrackerTest, ExportSnapshotsAndActiveChildren) {
  ParentOrderManager mgr;
  ChildOrderTracker tracker;
  CreateActiveParent(mgr, 1, 600);
  CreateActiveParent(mgr, 2, 200);

  // child 10: pending-new only.
  ASSERT_TRUE(tracker.RegisterNewChild(mgr, MakeChildRequest(1, 10, 100, 101)));
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  // child 11: live.
  RegisterLiveChild(mgr, tracker, 1, 11, 100, 201);
  // child 12: pending-cancel.
  RegisterLiveChild(mgr, tracker, 1, 12, 100, 202);
  ASSERT_EQ(tracker.RequestCancel(mgr, 12, 500),
            CancelRequestStatus::kSendCancelNow);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
  // child 13: filled.
  RegisterLiveChild(mgr, tracker, 1, 13, 100, 203);
  ASSERT_EQ(tracker.OnReport(mgr, MakeFill(13, 203, 100, 0, 1, 300)).outcome,
            ReportOutcome::kApplied);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
  // child 14: cancelled.
  RegisterLiveChild(mgr, tracker, 1, 14, 100, 204);
  ASSERT_EQ(
      tracker.OnReport(mgr, MakeReport(14, ReportKind::kCanceled, 310)).outcome,
      ReportOutcome::kApplied);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
  // child 15: rejected.
  ASSERT_TRUE(tracker.RegisterNewChild(mgr, MakeChildRequest(1, 15, 100, 105)));
  ASSERT_EQ(tracker.OnReport(mgr, MakeReport(15, ReportKind::kNewReject, 320))
                .outcome,
            ReportOutcome::kApplied);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  // child 20 on parent 2: pending-new.
  ASSERT_TRUE(tracker.RegisterNewChild(mgr, MakeChildRequest(2, 20, 100, 106)));
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  EXPECT_EQ(tracker.Size(), 7U);

  const std::vector<ChildOrderId> active1 = tracker.ActiveChildren(1);
  EXPECT_EQ(active1, (std::vector<ChildOrderId>{10, 11, 12}));
  const std::vector<ChildOrderId> active2 = tracker.ActiveChildren(2);
  EXPECT_EQ(active2, (std::vector<ChildOrderId>{20}));
  EXPECT_TRUE(tracker.ActiveChildren(999).empty());

  const std::vector<ChildOrderSnapshot> snapshots1 =
      tracker.ExportSnapshots(1);
  ASSERT_EQ(snapshots1.size(), 6U);
  EXPECT_EQ(snapshots1[0].child_id, 10U);
  EXPECT_EQ(snapshots1[1].child_id, 11U);
  EXPECT_EQ(snapshots1[2].child_id, 12U);
  EXPECT_EQ(snapshots1[3].child_id, 13U);
  EXPECT_EQ(snapshots1[4].child_id, 14U);
  EXPECT_EQ(snapshots1[5].child_id, 15U);

  const ChildOrderSnapshot& s10 = snapshots1[0];
  EXPECT_EQ(s10.parent_id, 1U);
  EXPECT_EQ(s10.exchange_order_id, 0U);
  EXPECT_EQ(s10.symbol_id, 600'000U);
  EXPECT_EQ(s10.side, Side::kBuy);
  EXPECT_EQ(s10.order_type, algo::OrderType::kLimit);
  EXPECT_EQ(s10.price, 10'000);
  EXPECT_EQ(s10.orig_qty, 100);
  EXPECT_EQ(s10.filled_qty, 0);
  EXPECT_EQ(s10.leaves_qty, 100);
  EXPECT_EQ(s10.state, ChildState::kPendingNew);
  EXPECT_FALSE(s10.cancel_pending_ack);
  EXPECT_EQ(s10.last_update_ts_ms, 101);

  EXPECT_EQ(snapshots1[1].state, ChildState::kLive);
  EXPECT_EQ(snapshots1[1].exchange_order_id, 201U);
  EXPECT_EQ(snapshots1[1].leaves_qty, 100);
  EXPECT_EQ(snapshots1[1].filled_qty, 0);

  EXPECT_EQ(snapshots1[2].state, ChildState::kPendingCancel);
  EXPECT_EQ(snapshots1[2].exchange_order_id, 202U);
  EXPECT_EQ(snapshots1[2].leaves_qty, 100);
  EXPECT_EQ(snapshots1[2].last_update_ts_ms, 500);

  EXPECT_EQ(snapshots1[3].state, ChildState::kFilled);
  EXPECT_EQ(snapshots1[3].exchange_order_id, 203U);
  EXPECT_EQ(snapshots1[3].filled_qty, 100);
  EXPECT_EQ(snapshots1[3].leaves_qty, 0);
  EXPECT_EQ(snapshots1[3].last_update_ts_ms, 300);

  EXPECT_EQ(snapshots1[4].state, ChildState::kCancelled);
  EXPECT_EQ(snapshots1[4].exchange_order_id, 204U);
  EXPECT_EQ(snapshots1[4].filled_qty, 0);
  EXPECT_EQ(snapshots1[4].leaves_qty, 0);
  EXPECT_EQ(snapshots1[4].last_update_ts_ms, 310);

  EXPECT_EQ(snapshots1[5].state, ChildState::kRejected);
  EXPECT_EQ(snapshots1[5].exchange_order_id, 0U);
  EXPECT_EQ(snapshots1[5].filled_qty, 0);
  EXPECT_EQ(snapshots1[5].leaves_qty, 0);
  EXPECT_EQ(snapshots1[5].last_update_ts_ms, 320);

  const std::vector<ChildOrderSnapshot> snapshots2 =
      tracker.ExportSnapshots(2);
  ASSERT_EQ(snapshots2.size(), 1U);
  EXPECT_EQ(snapshots2[0].parent_id, 2U);
  EXPECT_EQ(snapshots2[0].child_id, 20U);
  EXPECT_EQ(snapshots2[0].state, ChildState::kPendingNew);
  EXPECT_TRUE(tracker.ExportSnapshots(999).empty());

  // GetSnapshot mirrors ExportSnapshots and projects correctly.
  const std::optional<ChildOrderSnapshot> snapshot =
      tracker.GetSnapshot(13);
  ASSERT_TRUE(snapshot.has_value());
  EXPECT_EQ(snapshot->child_id, 13U);
  EXPECT_EQ(snapshot->state, ChildState::kFilled);
  EXPECT_EQ(snapshot->filled_qty, 100);
  EXPECT_EQ(snapshot->leaves_qty, 0);
  EXPECT_FALSE(tracker.GetSnapshot(999).has_value());
  EXPECT_EQ(tracker.Find(999), nullptr);
}

// ---------------------------------------------------------------------------
// Misc outcomes and invalid transitions
// ---------------------------------------------------------------------------
TEST(ChildOrderTrackerTest, MiscOutcomesAndInvalidTransitions) {
  ParentOrderManager mgr;
  ChildOrderTracker tracker;
  CreateActiveParent(mgr, 1, 1'000);

  // Unknown child report is ignored without pausing.
  const ReportResult unknown =
      tracker.OnReport(mgr, MakeAck(999, 1, 10));
  EXPECT_EQ(unknown.outcome, ReportOutcome::kIgnoredUnknownChild);
  EXPECT_FALSE(unknown.should_pause_parent);
  EXPECT_EQ(unknown.parent_id, 0U);
  EXPECT_EQ(unknown.child_id, 999U);
  EXPECT_EQ(tracker.RequestCancel(mgr, 999, 10), CancelRequestStatus::kNotFound);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  // Cancel-reject on a pending-new child is an invalid transition.
  ASSERT_TRUE(tracker.RegisterNewChild(mgr, MakeChildRequest(1, 10, 100, 20)));
  const ReportResult early_reject =
      tracker.OnReport(mgr, MakeReport(10, ReportKind::kCancelReject, 30));
  EXPECT_EQ(early_reject.outcome, ReportOutcome::kInvalidTransition);
  EXPECT_EQ(tracker.Find(10)->state, ChildState::kPendingNew);
  EXPECT_EQ(GetParent(mgr, 1).pending_new_leaves, 100);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  // kCanceled on pending-new returns leaves to remaining_qty.
  const ReportResult canceled =
      tracker.OnReport(mgr, MakeReport(10, ReportKind::kCanceled, 40));
  EXPECT_EQ(canceled.outcome, ReportOutcome::kApplied);
  EXPECT_EQ(tracker.Find(10)->state, ChildState::kCancelled);
  EXPECT_EQ(tracker.Find(10)->leaves_qty, 0);
  EXPECT_EQ(GetParent(mgr, 1).pending_new_leaves, 0);
  EXPECT_EQ(GetParent(mgr, 1).remaining_qty, 1'000);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  // Duplicate cancel is ignored; other reports on cancelled are invalid.
  EXPECT_EQ(tracker.OnReport(mgr, MakeReport(10, ReportKind::kCanceled, 50))
                .outcome,
            ReportOutcome::kDuplicateIgnored);
  EXPECT_EQ(tracker.OnReport(mgr, MakeReport(10, ReportKind::kNewReject, 50))
                .outcome,
            ReportOutcome::kInvalidTransition);
  EXPECT_EQ(tracker.RequestCancel(mgr, 10, 60),
            CancelRequestStatus::kAlreadyTerminal);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  // kNewReject lifecycle.
  ASSERT_TRUE(tracker.RegisterNewChild(mgr, MakeChildRequest(1, 11, 100, 20)));
  const ReportResult reject =
      tracker.OnReport(mgr, MakeReport(11, ReportKind::kNewReject, 30));
  EXPECT_EQ(reject.outcome, ReportOutcome::kApplied);
  EXPECT_EQ(tracker.Find(11)->state, ChildState::kRejected);
  EXPECT_EQ(GetParent(mgr, 1).pending_new_leaves, 0);
  EXPECT_EQ(GetParent(mgr, 1).remaining_qty, 1'000);
  EXPECT_EQ(tracker.OnReport(mgr, MakeReport(11, ReportKind::kNewReject, 40))
                .outcome,
            ReportOutcome::kDuplicateIgnored);
  EXPECT_EQ(tracker.OnReport(mgr, MakeReport(11, ReportKind::kCanceled, 40))
                .outcome,
            ReportOutcome::kInvalidTransition);
  EXPECT_EQ(tracker.RequestCancel(mgr, 11, 40),
            CancelRequestStatus::kAlreadyTerminal);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  // Rollback rejected once the child is no longer pending-new.
  ASSERT_TRUE(tracker.RegisterNewChild(mgr, MakeChildRequest(1, 12, 100, 20)));
  const ReportResult ack = tracker.OnReport(mgr, MakeAck(12, 500, 30));
  EXPECT_EQ(ack.outcome, ReportOutcome::kApplied);
  EXPECT_FALSE(ack.should_send_deferred_cancel);
  EXPECT_FALSE(tracker.RollbackNewChild(mgr, 12));
  EXPECT_EQ(tracker.Size(), 3U);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  // Duplicate ack with same exchange_order_id is ignored.
  const ReportResult dup_ack = tracker.OnReport(mgr, MakeAck(12, 500, 35));
  EXPECT_EQ(dup_ack.outcome, ReportOutcome::kDuplicateIgnored);
  EXPECT_EQ(tracker.Find(12)->state, ChildState::kLive);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  // kNewReject after ack is an invalid transition.
  const ReportResult late_new_reject =
      tracker.OnReport(mgr, MakeReport(12, ReportKind::kNewReject, 40));
  EXPECT_EQ(late_new_reject.outcome, ReportOutcome::kInvalidTransition);
  EXPECT_EQ(GetParent(mgr, 1).live_leaves, 100);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  // Ack with conflicting exchange_order_id triggers reconcile pause.
  const ReportResult conflicting_ack =
      tracker.OnReport(mgr, MakeAck(12, 501, 50));
  EXPECT_EQ(conflicting_ack.outcome, ReportOutcome::kReconcileMismatch);
  EXPECT_TRUE(conflicting_ack.should_pause_parent);
  EXPECT_EQ(GetParent(mgr, 1).state, ParentState::kPaused);
  EXPECT_EQ(tracker.Find(12)->exchange_order_id, 500U);
  EXPECT_EQ(tracker.Find(12)->state, ChildState::kLive);
  EXPECT_EQ(GetParent(mgr, 1).live_leaves, 100);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

// ---------------------------------------------------------------------------
// Strict non-zero trade_id requirement for kFill
// ---------------------------------------------------------------------------
TEST(ChildOrderTrackerTest, ZeroTradeIdFillPausesParent) {
  ParentOrderManager mgr;
  ChildOrderTracker tracker;
  CreateActiveParent(mgr, 1, 1'000);
  RegisterLiveChild(mgr, tracker, 1, 10, 300, 55);

  const ReportResult result =
      tracker.OnReport(mgr, MakeFill(10, 55, 100, 200, 0, 30));
  EXPECT_EQ(result.outcome, ReportOutcome::kReconcileMismatch);
  EXPECT_TRUE(result.should_pause_parent);

  const ParentOrder& parent = GetParent(mgr, 1);
  EXPECT_EQ(parent.state, ParentState::kPaused);
  EXPECT_EQ(parent.filled_qty, 0);
  EXPECT_EQ(parent.live_leaves, 300);
  EXPECT_EQ(parent.remaining_qty, 700);
  const algo::ChildOrderRecord* record = tracker.Find(10);
  ASSERT_NE(record, nullptr);
  EXPECT_EQ(record->state, ChildState::kLive);
  EXPECT_EQ(record->filled_qty, 0);
  EXPECT_EQ(record->leaves_qty, 300);
  EXPECT_TRUE(record->seen_trade_ids.empty());
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

TEST(ChildOrderTrackerTest, DuplicateFillOnFilledChildIgnored) {
  ParentOrderManager mgr;
  ChildOrderTracker tracker;
  CreateActiveParent(mgr, 1, 1'000);
  RegisterLiveChild(mgr, tracker, 1, 10, 300, 101);

  const ExecutionReport fill = MakeFill(10, 101, 300, 0, 7, 30);
  ASSERT_EQ(tracker.OnReport(mgr, fill).outcome, ReportOutcome::kApplied);
  EXPECT_EQ(tracker.Find(10)->state, ChildState::kFilled);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  const ReportResult duplicate = tracker.OnReport(mgr, fill);
  EXPECT_EQ(duplicate.outcome, ReportOutcome::kDuplicateIgnored);
  EXPECT_FALSE(duplicate.should_pause_parent);
  const ParentOrder& parent = GetParent(mgr, 1);
  EXPECT_EQ(parent.state, ParentState::kActive);
  EXPECT_EQ(parent.filled_qty, 300);
  EXPECT_EQ(parent.live_leaves, 0);
  EXPECT_EQ(parent.remaining_qty, 700);
  EXPECT_EQ(tracker.Find(10)->state, ChildState::kFilled);
  EXPECT_EQ(tracker.Find(10)->filled_qty, 300);
  EXPECT_EQ(tracker.Find(10)->leaves_qty, 0);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

TEST(ChildOrderTrackerTest, UnseenFillOnFilledChildPausesParent) {
  ParentOrderManager mgr;
  ChildOrderTracker tracker;
  CreateActiveParent(mgr, 1, 1'000);
  RegisterLiveChild(mgr, tracker, 1, 10, 300, 101);

  ASSERT_EQ(tracker.OnReport(mgr, MakeFill(10, 101, 300, 0, 7, 30)).outcome,
            ReportOutcome::kApplied);
  EXPECT_EQ(tracker.Find(10)->state, ChildState::kFilled);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  const ReportResult unseen =
      tracker.OnReport(mgr, MakeFill(10, 101, 100, 0, 8, 40));
  EXPECT_EQ(unseen.outcome, ReportOutcome::kReconcileMismatch);
  EXPECT_TRUE(unseen.should_pause_parent);
  const ParentOrder& parent = GetParent(mgr, 1);
  EXPECT_EQ(parent.state, ParentState::kPaused);
  EXPECT_EQ(parent.filled_qty, 300);
  EXPECT_EQ(parent.live_leaves, 0);
  EXPECT_EQ(parent.remaining_qty, 700);
  EXPECT_EQ(tracker.Find(10)->state, ChildState::kFilled);
  EXPECT_EQ(tracker.Find(10)->filled_qty, 300);
  EXPECT_EQ(tracker.Find(10)->leaves_qty, 0);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

// ---------------------------------------------------------------------------
// Deferred cancel ordering edge cases
// ---------------------------------------------------------------------------
TEST(ChildOrderTrackerTest, DeferredCancelBeforePartialFillThenAck) {
  ParentOrderManager mgr;
  ChildOrderTracker tracker;
  CreateActiveParent(mgr, 1, 1'000);
  ASSERT_TRUE(tracker.RegisterNewChild(mgr, MakeChildRequest(1, 10, 300, 100)));
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  EXPECT_EQ(tracker.RequestCancel(mgr, 10, 500),
            CancelRequestStatus::kDeferredPendingAck);
  EXPECT_TRUE(tracker.Find(10)->cancel_pending_ack);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  const ReportResult fill =
      tracker.OnReport(mgr, MakeFill(10, 777, 100, 200, 11, 550));
  EXPECT_EQ(fill.outcome, ReportOutcome::kApplied);
  EXPECT_FALSE(fill.should_pause_parent);
  EXPECT_EQ(tracker.Find(10)->state, ChildState::kPendingNew);
  EXPECT_TRUE(tracker.Find(10)->cancel_pending_ack);
  EXPECT_EQ(tracker.Find(10)->filled_qty, 100);
  EXPECT_EQ(tracker.Find(10)->leaves_qty, 200);
  EXPECT_EQ(GetParent(mgr, 1).filled_qty, 100);
  EXPECT_EQ(GetParent(mgr, 1).pending_new_leaves, 200);
  EXPECT_EQ(GetParent(mgr, 1).remaining_qty, 700);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  const ReportResult ack = tracker.OnReport(mgr, MakeAck(10, 777, 600));
  EXPECT_EQ(ack.outcome, ReportOutcome::kApplied);
  EXPECT_FALSE(ack.should_pause_parent);
  EXPECT_TRUE(ack.should_send_deferred_cancel);
  EXPECT_EQ(ack.deferred_cancel_req.parent_id, 1U);
  EXPECT_EQ(ack.deferred_cancel_req.child_id, 10U);
  EXPECT_EQ(ack.deferred_cancel_req.exchange_order_id, 777U);
  EXPECT_EQ(ack.deferred_cancel_req.symbol_id, 600'000U);
  EXPECT_EQ(ack.deferred_cancel_req.request_ts_ms, 600);

  const algo::ChildOrderRecord* record = tracker.Find(10);
  ASSERT_NE(record, nullptr);
  EXPECT_EQ(record->exchange_order_id, 777U);
  EXPECT_EQ(record->state, ChildState::kPendingCancel);
  EXPECT_FALSE(record->cancel_pending_ack);
  EXPECT_EQ(record->filled_qty, 100);
  EXPECT_EQ(record->leaves_qty, 200);

  const ParentOrder& parent = GetParent(mgr, 1);
  EXPECT_EQ(parent.filled_qty, 100);
  EXPECT_EQ(parent.pending_new_leaves, 0);
  EXPECT_EQ(parent.live_leaves, 0);
  EXPECT_EQ(parent.pending_cancel_leaves, 200);
  EXPECT_EQ(parent.remaining_qty, 700);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

TEST(ChildOrderTrackerTest, DeferredCancelBeforeFullFillLateAckIgnored) {
  ParentOrderManager mgr;
  ChildOrderTracker tracker;
  CreateActiveParent(mgr, 1, 200);
  ASSERT_TRUE(tracker.RegisterNewChild(mgr, MakeChildRequest(1, 30, 200, 100)));
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  EXPECT_EQ(tracker.RequestCancel(mgr, 30, 120),
            CancelRequestStatus::kDeferredPendingAck);
  EXPECT_TRUE(tracker.Find(30)->cancel_pending_ack);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  const ReportResult fill =
      tracker.OnReport(mgr, MakeFill(30, 123, 200, 0, 5, 150));
  EXPECT_EQ(fill.outcome, ReportOutcome::kApplied);
  EXPECT_EQ(tracker.Find(30)->state, ChildState::kFilled);
  EXPECT_FALSE(tracker.Find(30)->cancel_pending_ack);
  EXPECT_EQ(GetParent(mgr, 1).state, ParentState::kCompleted);
  EXPECT_EQ(GetParent(mgr, 1).filled_qty, 200);
  EXPECT_EQ(GetParent(mgr, 1).remaining_qty, 0);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  const ReportResult late_ack = tracker.OnReport(mgr, MakeAck(30, 123, 160));
  EXPECT_EQ(late_ack.outcome, ReportOutcome::kDuplicateIgnored);
  EXPECT_FALSE(late_ack.should_pause_parent);
  EXPECT_FALSE(late_ack.should_send_deferred_cancel);
  EXPECT_EQ(tracker.Find(30)->state, ChildState::kFilled);
  EXPECT_EQ(tracker.Find(30)->exchange_order_id, 123U);
  EXPECT_EQ(GetParent(mgr, 1).state, ParentState::kCompleted);
  EXPECT_EQ(GetParent(mgr, 1).filled_qty, 200);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

TEST(ChildOrderTrackerTest, CancelRejectAfterPartialFillInPendingCancel) {
  ParentOrderManager mgr;
  ChildOrderTracker tracker;
  CreateActiveParent(mgr, 1, 1'000);
  RegisterLiveChild(mgr, tracker, 1, 10, 300, 777);

  EXPECT_EQ(tracker.RequestCancel(mgr, 10, 500),
            CancelRequestStatus::kSendCancelNow);
  EXPECT_EQ(tracker.Find(10)->state, ChildState::kPendingCancel);
  EXPECT_EQ(GetParent(mgr, 1).pending_cancel_leaves, 300);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  const ReportResult fill =
      tracker.OnReport(mgr, MakeFill(10, 777, 100, 200, 3, 550));
  EXPECT_EQ(fill.outcome, ReportOutcome::kApplied);
  EXPECT_EQ(tracker.Find(10)->state, ChildState::kPendingCancel);
  EXPECT_EQ(tracker.Find(10)->filled_qty, 100);
  EXPECT_EQ(tracker.Find(10)->leaves_qty, 200);
  EXPECT_EQ(GetParent(mgr, 1).filled_qty, 100);
  EXPECT_EQ(GetParent(mgr, 1).pending_cancel_leaves, 200);
  EXPECT_EQ(GetParent(mgr, 1).live_leaves, 0);
  EXPECT_EQ(GetParent(mgr, 1).remaining_qty, 700);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  const ReportResult reject =
      tracker.OnReport(mgr, MakeReport(10, ReportKind::kCancelReject, 600));
  EXPECT_EQ(reject.outcome, ReportOutcome::kApplied);
  EXPECT_FALSE(reject.should_pause_parent);
  EXPECT_EQ(tracker.Find(10)->state, ChildState::kLive);
  EXPECT_EQ(tracker.Find(10)->leaves_qty, 200);
  EXPECT_FALSE(tracker.Find(10)->cancel_pending_ack);

  const ParentOrder& parent = GetParent(mgr, 1);
  EXPECT_EQ(parent.filled_qty, 100);
  EXPECT_EQ(parent.pending_cancel_leaves, 0);
  EXPECT_EQ(parent.live_leaves, 200);
  EXPECT_EQ(parent.remaining_qty, 700);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

TEST(ChildOrderTrackerTest, NewRejectAfterPartialFillInPendingNewPausesParent) {
  ParentOrderManager mgr;
  ChildOrderTracker tracker;
  CreateActiveParent(mgr, 1, 1'000);
  ASSERT_TRUE(tracker.RegisterNewChild(mgr, MakeChildRequest(1, 10, 300, 100)));
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  const ReportResult fill =
      tracker.OnReport(mgr, MakeFill(10, 999, 100, 200, 4, 150));
  EXPECT_EQ(fill.outcome, ReportOutcome::kApplied);
  EXPECT_EQ(tracker.Find(10)->state, ChildState::kPendingNew);
  EXPECT_EQ(tracker.Find(10)->filled_qty, 100);
  EXPECT_EQ(tracker.Find(10)->leaves_qty, 200);
  EXPECT_EQ(GetParent(mgr, 1).filled_qty, 100);
  EXPECT_EQ(GetParent(mgr, 1).pending_new_leaves, 200);
  EXPECT_EQ(GetParent(mgr, 1).remaining_qty, 700);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  const ReportResult reject =
      tracker.OnReport(mgr, MakeReport(10, ReportKind::kNewReject, 160));
  EXPECT_EQ(reject.outcome, ReportOutcome::kReconcileMismatch);
  EXPECT_TRUE(reject.should_pause_parent);
  const ParentOrder& parent = GetParent(mgr, 1);
  EXPECT_EQ(parent.state, ParentState::kPaused);
  EXPECT_EQ(parent.filled_qty, 100);
  EXPECT_EQ(parent.pending_new_leaves, 200);
  EXPECT_EQ(parent.remaining_qty, 700);
  EXPECT_EQ(tracker.Find(10)->state, ChildState::kPendingNew);
  EXPECT_EQ(tracker.Find(10)->filled_qty, 100);
  EXPECT_EQ(tracker.Find(10)->leaves_qty, 200);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

TEST(ChildOrderTrackerTest, ConflictingExchangeIdAckAfterFillInPendingNewPauses) {
  ParentOrderManager mgr;
  ChildOrderTracker tracker;
  CreateActiveParent(mgr, 1, 1'000);
  ASSERT_TRUE(tracker.RegisterNewChild(mgr, MakeChildRequest(1, 10, 300, 100)));
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  const ReportResult fill =
      tracker.OnReport(mgr, MakeFill(10, 999, 100, 200, 5, 150));
  EXPECT_EQ(fill.outcome, ReportOutcome::kApplied);
  EXPECT_EQ(tracker.Find(10)->exchange_order_id, 999U);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  const ReportResult ack = tracker.OnReport(mgr, MakeAck(10, 1000, 160));
  EXPECT_EQ(ack.outcome, ReportOutcome::kReconcileMismatch);
  EXPECT_TRUE(ack.should_pause_parent);
  const ParentOrder& parent = GetParent(mgr, 1);
  EXPECT_EQ(parent.state, ParentState::kPaused);
  EXPECT_EQ(parent.filled_qty, 100);
  EXPECT_EQ(parent.pending_new_leaves, 200);
  EXPECT_EQ(parent.live_leaves, 0);
  EXPECT_EQ(parent.remaining_qty, 700);
  const algo::ChildOrderRecord* record = tracker.Find(10);
  ASSERT_NE(record, nullptr);
  EXPECT_EQ(record->exchange_order_id, 999U);
  EXPECT_EQ(record->state, ChildState::kPendingNew);
  EXPECT_EQ(record->filled_qty, 100);
  EXPECT_EQ(record->leaves_qty, 200);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

}  // namespace
