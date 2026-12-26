#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#include "algo/algo_engine.h"

namespace {

using algo::AlgoEngine;
using algo::AlgoType;
using algo::CancelChildRequest;
using algo::ChildOrderId;
using algo::ChildOrderRequest;
using algo::ChildOrderSnapshot;
using algo::ChildState;
using algo::ExecutionReport;
using algo::IClock;
using algo::IMarketDataView;
using algo::IOrderSender;
using algo::MarketSnapshot;
using algo::OrderId;
using algo::OrderType;
using algo::ParentOrder;
using algo::ParentOrderId;
using algo::ParentOrderManager;
using algo::ParentOrderParams;
using algo::ParentState;
using algo::ParentSubmitRequest;
using algo::Price;
using algo::Qty;
using algo::ReportKind;
using algo::ReportOutcome;
using algo::ReportResult;
using algo::ResidueReason;
using algo::Side;
using algo::SubmitStatus;
using algo::SymbolId;
using algo::TimestampMs;
using algo::TradeId;

class MockSender : public IOrderSender {
 public:
  bool connected{true};
  std::vector<ChildOrderRequest> new_orders;
  std::vector<CancelChildRequest> cancel_orders;

  bool SendNewOrder(const ChildOrderRequest& req) override {
    if (!connected) {
      return false;
    }
    new_orders.push_back(req);
    return true;
  }

  bool SendCancelOrder(const CancelChildRequest& req) override {
    if (!connected) {
      return false;
    }
    cancel_orders.push_back(req);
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
  TimestampMs now_ms{1'000};

  TimestampMs NowMs() const noexcept override { return now_ms; }
};

ParentSubmitRequest MakeParentRequest(ParentOrderId id, Side side, Qty total,
                                      Qty lot = 100) {
  ParentSubmitRequest req;
  req.parent_id = id;
  req.symbol_id = 600'000;
  req.account_id = 42;
  req.algo_type = AlgoType::kTwap;
  req.side = side;
  req.total_qty = total;
  req.lot_size = lot;
  req.limit_price = 0;
  req.tick_size = algo::kPriceTick;
  req.participation_rate = 0.0;
  req.start_ts_ms = 0;
  req.end_ts_ms = 60'000;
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

ChildOrderSnapshot MakeSnapshot(ParentOrderId parent_id, ChildOrderId child_id,
                                ChildState state, Qty orig_qty, Qty filled_qty,
                                Qty leaves_qty,
                                bool cancel_pending_ack = false,
                                SymbolId symbol_id = 600'000,
                                Side side = Side::kBuy) {
  ChildOrderSnapshot snapshot;
  snapshot.parent_id = parent_id;
  snapshot.child_id = child_id;
  snapshot.exchange_order_id = 10'000 + child_id;
  snapshot.symbol_id = symbol_id;
  snapshot.side = side;
  snapshot.order_type = OrderType::kLimit;
  snapshot.price = 10'000;
  snapshot.orig_qty = orig_qty;
  snapshot.filled_qty = filled_qty;
  snapshot.leaves_qty = leaves_qty;
  snapshot.state = state;
  snapshot.cancel_pending_ack = cancel_pending_ack;
  snapshot.last_update_ts_ms = 2'000 + child_id;
  return snapshot;
}

const ParentOrder& GetParent(const AlgoEngine& engine, ParentOrderId id) {
  const ParentOrder* order = engine.FindParent(id);
  if (order == nullptr) {
    ADD_FAILURE() << "missing parent order " << id;
    static const ParentOrder kDummy{};
    return kDummy;
  }
  return *order;
}

void ExpectSnapshotsEqual(const ChildOrderSnapshot& actual,
                          const ChildOrderSnapshot& expected) {
  EXPECT_EQ(actual.parent_id, expected.parent_id);
  EXPECT_EQ(actual.child_id, expected.child_id);
  EXPECT_EQ(actual.exchange_order_id, expected.exchange_order_id);
  EXPECT_EQ(actual.symbol_id, expected.symbol_id);
  EXPECT_EQ(actual.side, expected.side);
  EXPECT_EQ(actual.order_type, expected.order_type);
  EXPECT_EQ(actual.price, expected.price);
  EXPECT_EQ(actual.orig_qty, expected.orig_qty);
  EXPECT_EQ(actual.filled_qty, expected.filled_qty);
  EXPECT_EQ(actual.leaves_qty, expected.leaves_qty);
  EXPECT_EQ(actual.state, expected.state);
  EXPECT_EQ(actual.cancel_pending_ack, expected.cancel_pending_ack);
  EXPECT_EQ(actual.last_update_ts_ms, expected.last_update_ts_ms);
}

// Verifies child-to-parent snapshot agreement and strict five-bucket sum.
void ExpectChildParentAgreement(const AlgoEngine& engine,
                                ParentOrderId parent_id) {
  const ParentOrder& parent = GetParent(engine, parent_id);
  const std::vector<ChildOrderSnapshot> snapshots =
      engine.ChildTracker().ExportSnapshots(parent_id);
  Qty filled = 0;
  Qty pending_new = 0;
  Qty live = 0;
  Qty pending_cancel = 0;
  for (const ChildOrderSnapshot& snapshot : snapshots) {
    filled += snapshot.filled_qty;
    switch (snapshot.state) {
      case ChildState::kPendingNew:
        pending_new += snapshot.leaves_qty;
        break;
      case ChildState::kLive:
        live += snapshot.leaves_qty;
        break;
      case ChildState::kPendingCancel:
        pending_cancel += snapshot.leaves_qty;
        break;
      case ChildState::kFilled:
      case ChildState::kCancelled:
      case ChildState::kRejected:
        break;
    }
  }
  EXPECT_EQ(filled, parent.filled_qty);
  EXPECT_EQ(pending_new, parent.pending_new_leaves);
  EXPECT_EQ(live, parent.live_leaves);
  EXPECT_EQ(pending_cancel, parent.pending_cancel_leaves);
  EXPECT_EQ(filled + pending_new + live + pending_cancel +
                parent.remaining_qty,
            parent.total_qty);
  EXPECT_TRUE(engine.VerifyAllInvariants());
}

// ---------------------------------------------------------------------------
// Scenario 1-4: Mid-flight snapshot export/import, five-bucket rebuild,
// resumed execution with zero duplicate submission and child-id continuity.
// ---------------------------------------------------------------------------
TEST(RecoveryTest, ExportImportRebuildsFiveBucketsAndResumesToCompletion) {
  MockSender sender_a;
  MockMarketData market_a;
  MockClock clock_a;
  AlgoEngine engine_a(sender_a, market_a, clock_a);

  const ParentSubmitRequest request =
      MakeParentRequest(1, Side::kBuy, 2'000, 100);
  ASSERT_EQ(engine_a.SubmitParent(request).status, SubmitStatus::kAccepted);

  auto submit = [&](Qty qty) -> ChildOrderId {
    ChildOrderId child_id = 0;
    EXPECT_TRUE(engine_a.SubmitChildOrder(1, qty, 10'000, OrderType::kLimit,
                                          &child_id));
    EXPECT_TRUE(engine_a.VerifyAllInvariants());
    return child_id;
  };
  auto ack = [&](ChildOrderId child_id, OrderId exchange_id) {
    const ReportResult result =
        engine_a.OnOrderReport(MakeAck(child_id, exchange_id, 1'100));
    EXPECT_EQ(result.outcome, ReportOutcome::kApplied);
    EXPECT_TRUE(engine_a.VerifyAllInvariants());
  };
  auto fill = [&](ChildOrderId child_id, OrderId exchange_id, Qty exec_qty,
                  Qty leaves_qty, TradeId trade_id) {
    const ReportResult result = engine_a.OnOrderReport(MakeFill(
        child_id, exchange_id, exec_qty, leaves_qty, trade_id, 1'200));
    EXPECT_EQ(result.outcome, ReportOutcome::kApplied);
    EXPECT_TRUE(engine_a.VerifyAllInvariants());
  };

  // child 1: kFilled via partial + full fills (300 = 100 + 200).
  const ChildOrderId c1 = submit(300);
  ASSERT_EQ(c1, 1U);
  ack(c1, 1001);
  fill(c1, 1001, 100, 200, 1);
  fill(c1, 1001, 200, 0, 2);

  // child 2: kFilled in one full fill.
  const ChildOrderId c2 = submit(200);
  ASSERT_EQ(c2, 2U);
  ack(c2, 1002);
  fill(c2, 1002, 200, 0, 3);

  // child 3: kLive partially filled, later cancel-rejected back to kLive.
  const ChildOrderId c3 = submit(400);
  ASSERT_EQ(c3, 3U);
  ack(c3, 1003);
  fill(c3, 1003, 200, 200, 4);

  // child 4: kLive partially filled, becomes kPendingCancel on CancelParent.
  const ChildOrderId c4 = submit(300);
  ASSERT_EQ(c4, 4U);
  ack(c4, 1004);
  fill(c4, 1004, 100, 200, 5);

  // child 5: partially filled then cancelled -> kCancelled (returns 100).
  const ChildOrderId c5 = submit(200);
  ASSERT_EQ(c5, 5U);
  ack(c5, 1005);
  fill(c5, 1005, 100, 100, 6);
  ASSERT_EQ(
      engine_a.OnOrderReport(MakeReport(c5, ReportKind::kCanceled, 1'300))
          .outcome,
      ReportOutcome::kApplied);
  ASSERT_TRUE(engine_a.VerifyAllInvariants());

  // child 6: kPendingNew with no ack yet; CancelParent sets the deferred flag.
  const ChildOrderId c6 = submit(200);
  ASSERT_EQ(c6, 6U);

  // child 7: kRejected (returns 100 to remaining).
  const ChildOrderId c7 = submit(100);
  ASSERT_EQ(c7, 7U);
  ASSERT_EQ(
      engine_a.OnOrderReport(MakeReport(c7, ReportKind::kNewReject, 1'400))
          .outcome,
      ReportOutcome::kApplied);
  ASSERT_TRUE(engine_a.VerifyAllInvariants());

  ASSERT_TRUE(engine_a.CancelParent(1));
  EXPECT_EQ(engine_a.GetParentState(1), ParentState::kCancelling);

  // Cancel rejected for child 3 puts it back to kLive while parent cancels.
  ASSERT_EQ(
      engine_a.OnOrderReport(MakeReport(c3, ReportKind::kCancelReject, 1'500))
          .outcome,
      ReportOutcome::kApplied);
  ASSERT_TRUE(engine_a.VerifyAllInvariants());

  // Confirm all required child states exist at export time.
  const auto snap3_a = engine_a.ChildTracker().GetSnapshot(c3);
  const auto snap4_a = engine_a.ChildTracker().GetSnapshot(c4);
  const auto snap5_a = engine_a.ChildTracker().GetSnapshot(c5);
  const auto snap6_a = engine_a.ChildTracker().GetSnapshot(c6);
  const auto snap7_a = engine_a.ChildTracker().GetSnapshot(c7);
  ASSERT_TRUE(snap3_a && snap4_a && snap5_a && snap6_a && snap7_a);
  EXPECT_EQ(snap3_a->state, ChildState::kLive);
  EXPECT_EQ(snap3_a->filled_qty, 200);
  EXPECT_EQ(snap3_a->leaves_qty, 200);
  EXPECT_EQ(snap4_a->state, ChildState::kPendingCancel);
  EXPECT_EQ(snap4_a->filled_qty, 100);
  EXPECT_EQ(snap4_a->leaves_qty, 200);
  EXPECT_EQ(snap5_a->state, ChildState::kCancelled);
  EXPECT_EQ(snap5_a->filled_qty, 100);
  EXPECT_EQ(snap5_a->leaves_qty, 0);
  EXPECT_EQ(snap6_a->state, ChildState::kPendingNew);
  EXPECT_TRUE(snap6_a->cancel_pending_ack);
  EXPECT_EQ(snap6_a->exchange_order_id, 0U);
  EXPECT_EQ(snap6_a->leaves_qty, 200);
  EXPECT_EQ(snap7_a->state, ChildState::kRejected);
  EXPECT_EQ(snap7_a->leaves_qty, 0);

  const ParentOrder& parent_a = GetParent(engine_a, 1);
  EXPECT_EQ(parent_a.filled_qty, 900);
  EXPECT_EQ(parent_a.pending_new_leaves, 200);
  EXPECT_EQ(parent_a.live_leaves, 200);
  EXPECT_EQ(parent_a.pending_cancel_leaves, 200);
  EXPECT_EQ(parent_a.remaining_qty, 500);

  const std::vector<ChildOrderSnapshot> snapshots =
      engine_a.ChildTracker().ExportSnapshots(1);
  ASSERT_EQ(snapshots.size(), 7U);
  for (const ChildOrderSnapshot& snapshot : snapshots) {
    EXPECT_NE(snapshot.parent_id, 0U);
    EXPECT_EQ(snapshot.parent_id, 1U);
  }

  // Fresh Engine B recovers from snapshots only.
  MockSender sender_b;
  MockMarketData market_b;
  MockClock clock_b;
  AlgoEngine engine_b(sender_b, market_b, clock_b);
  ASSERT_EQ(engine_b.SubmitParent(request).status, SubmitStatus::kAccepted);
  ASSERT_TRUE(engine_b.ImportChildSnapshots(1, snapshots));
  EXPECT_TRUE(engine_b.VerifyAllInvariants());

  const ParentOrder& parent_b = GetParent(engine_b, 1);
  EXPECT_EQ(parent_b.state, ParentState::kActive);
  EXPECT_EQ(parent_b.filled_qty, 900);
  EXPECT_EQ(parent_b.pending_new_leaves, 200);
  EXPECT_EQ(parent_b.live_leaves, 200);
  EXPECT_EQ(parent_b.pending_cancel_leaves, 200);
  EXPECT_EQ(parent_b.remaining_qty, 500);
  EXPECT_EQ(parent_b.ActiveLeaves(), 600);
  EXPECT_TRUE(parent_b.CheckInvariant());

  for (const ChildOrderSnapshot& expected : snapshots) {
    const std::optional<ChildOrderSnapshot> restored =
        engine_b.ChildTracker().GetSnapshot(expected.child_id);
    ASSERT_TRUE(restored.has_value()) << "child " << expected.child_id;
    ExpectSnapshotsEqual(*restored, expected);
  }
  ExpectChildParentAgreement(engine_b, 1);

  // 3a. Late ack on recovered pending-new with deferred cancel dispatches the
  // cancel with the backfilled exchange order id.
  const ReportResult ack6 =
      engine_b.OnOrderReport(MakeAck(c6, 6006, 2'000));
  EXPECT_EQ(ack6.outcome, ReportOutcome::kApplied);
  EXPECT_TRUE(ack6.should_send_deferred_cancel);
  EXPECT_EQ(ack6.deferred_cancel_req.child_id, c6);
  EXPECT_EQ(ack6.deferred_cancel_req.exchange_order_id, 6006U);
  ASSERT_EQ(sender_b.cancel_orders.size(), 1U);
  EXPECT_EQ(sender_b.cancel_orders[0].child_id, c6);
  EXPECT_EQ(sender_b.cancel_orders[0].exchange_order_id, 6006U);
  EXPECT_TRUE(engine_b.VerifyAllInvariants());

  const auto snap6_b = engine_b.ChildTracker().GetSnapshot(c6);
  ASSERT_TRUE(snap6_b.has_value());
  EXPECT_EQ(snap6_b->state, ChildState::kPendingCancel);
  EXPECT_FALSE(snap6_b->cancel_pending_ack);
  EXPECT_EQ(snap6_b->exchange_order_id, 6006U);
  EXPECT_EQ(GetParent(engine_b, 1).pending_new_leaves, 0);
  EXPECT_EQ(GetParent(engine_b, 1).live_leaves, 200);
  EXPECT_EQ(GetParent(engine_b, 1).pending_cancel_leaves, 400);
  EXPECT_TRUE(GetParent(engine_b, 1).CheckInvariant());

  // Deferred cancel completes for child 6; its 200 leaves return to remaining.
  ASSERT_EQ(
      engine_b.OnOrderReport(MakeReport(c6, ReportKind::kCanceled, 2'100))
          .outcome,
      ReportOutcome::kApplied);
  EXPECT_TRUE(engine_b.VerifyAllInvariants());
  EXPECT_EQ(engine_b.ChildTracker().GetSnapshot(c6)->state,
            ChildState::kCancelled);
  EXPECT_EQ(GetParent(engine_b, 1).pending_cancel_leaves, 200);
  EXPECT_EQ(GetParent(engine_b, 1).remaining_qty, 700);

  auto fill_b = [&](ChildOrderId child_id, OrderId exchange_id, Qty exec_qty,
                    Qty leaves_qty, TradeId trade_id) {
    const ReportResult result = engine_b.OnOrderReport(MakeFill(
        child_id, exchange_id, exec_qty, leaves_qty, trade_id, 2'200));
    EXPECT_EQ(result.outcome, ReportOutcome::kApplied);
    EXPECT_TRUE(engine_b.VerifyAllInvariants());
  };

  // 3b. Remaining fills on recovered kLive child 3 (split across two fills).
  fill_b(c3, 1003, 100, 100, 10);
  fill_b(c3, 1003, 100, 0, 11);
  const auto snap3_b = engine_b.ChildTracker().GetSnapshot(c3);
  ASSERT_TRUE(snap3_b.has_value());
  EXPECT_EQ(snap3_b->state, ChildState::kFilled);
  EXPECT_EQ(snap3_b->filled_qty, 400);
  EXPECT_EQ(snap3_b->leaves_qty, 0);

  // Remaining fill on recovered kPendingCancel child 4.
  fill_b(c4, 1004, 200, 0, 12);
  const auto snap4_b = engine_b.ChildTracker().GetSnapshot(c4);
  ASSERT_TRUE(snap4_b.has_value());
  EXPECT_EQ(snap4_b->state, ChildState::kFilled);
  EXPECT_EQ(snap4_b->filled_qty, 300);
  EXPECT_EQ(snap4_b->leaves_qty, 0);

  const ParentOrder& mid_b = GetParent(engine_b, 1);
  EXPECT_EQ(mid_b.state, ParentState::kActive);
  EXPECT_EQ(mid_b.filled_qty, 1'300);
  EXPECT_EQ(mid_b.live_leaves, 0);
  EXPECT_EQ(mid_b.pending_cancel_leaves, 0);
  EXPECT_EQ(mid_b.pending_new_leaves, 0);
  EXPECT_EQ(mid_b.remaining_qty, 700);

  // 3c. No new child was submitted while recovering in-flight quantity.
  EXPECT_TRUE(sender_b.new_orders.empty());

  // 4. New child for exactly the remaining quantity; id must not collide.
  const Qty remaining_before = mid_b.remaining_qty;
  ASSERT_EQ(remaining_before, 700);
  ChildOrderId new_child_id = 0;
  ASSERT_TRUE(engine_b.SubmitChildOrder(1, remaining_before, 10'000,
                                        OrderType::kLimit, &new_child_id));
  EXPECT_GT(new_child_id, 7U);
  EXPECT_EQ(new_child_id, 8U);
  for (const ChildOrderSnapshot& snapshot : snapshots) {
    EXPECT_NE(new_child_id, snapshot.child_id);
  }
  ASSERT_EQ(sender_b.new_orders.size(), 1U);
  EXPECT_EQ(sender_b.new_orders[0].child_id, new_child_id);
  EXPECT_EQ(sender_b.new_orders[0].qty, remaining_before);
  Qty submitted_total = 0;
  for (const ChildOrderRequest& req : sender_b.new_orders) {
    submitted_total += req.qty;
  }
  EXPECT_EQ(submitted_total, remaining_before);
  EXPECT_TRUE(engine_b.VerifyAllInvariants());

  ASSERT_EQ(engine_b.OnOrderReport(MakeAck(new_child_id, 8008, 2'300)).outcome,
            ReportOutcome::kApplied);
  ASSERT_EQ(
      engine_b.OnOrderReport(MakeFill(new_child_id, 8008, remaining_before, 0,
                                      20, 2'400))
          .outcome,
      ReportOutcome::kApplied);

  const ParentOrder& final_b = GetParent(engine_b, 1);
  EXPECT_EQ(final_b.state, ParentState::kCompleted);
  EXPECT_EQ(final_b.filled_qty, 2'000);
  EXPECT_EQ(final_b.total_qty, 2'000);
  EXPECT_EQ(final_b.remaining_qty, 0);
  EXPECT_EQ(final_b.ActiveLeaves(), 0);
  EXPECT_TRUE(final_b.CheckInvariant());
  EXPECT_TRUE(engine_b.VerifyAllInvariants());
  ExpectChildParentAgreement(engine_b, 1);
}

// ---------------------------------------------------------------------------
// Scenario 3 (sell odd-lot tail): a sell parent with a residual odd lot recovers
// and liquidates the tail in one child order.
// ---------------------------------------------------------------------------
TEST(RecoveryTest, SellOddLotTailRecoveryCompletesToTotal) {
  MockSender sender_a;
  MockMarketData market_a;
  MockClock clock_a;
  AlgoEngine engine_a(sender_a, market_a, clock_a);

  const ParentSubmitRequest request =
      MakeParentRequest(20, Side::kSell, 350, 100);
  ASSERT_EQ(engine_a.SubmitParent(request).status, SubmitStatus::kAccepted);

  auto submit_a = [&](Qty qty) -> ChildOrderId {
    ChildOrderId child_id = 0;
    EXPECT_TRUE(engine_a.SubmitChildOrder(20, qty, 10'000, OrderType::kLimit,
                                          &child_id));
    EXPECT_TRUE(engine_a.VerifyAllInvariants());
    return child_id;
  };

  // child 1: live, partially filled 100/200.
  const ChildOrderId c1 = submit_a(200);
  ASSERT_EQ(c1, 1U);
  ASSERT_EQ(engine_a.OnOrderReport(MakeAck(c1, 2001, 1'100)).outcome,
            ReportOutcome::kApplied);
  ASSERT_EQ(engine_a
                .OnOrderReport(MakeFill(c1, 2001, 100, 100, 1, 1'200))
                .outcome,
            ReportOutcome::kApplied);

  // child 2: fully filled 100.
  const ChildOrderId c2 = submit_a(100);
  ASSERT_EQ(c2, 2U);
  ASSERT_EQ(engine_a.OnOrderReport(MakeAck(c2, 2002, 1'100)).outcome,
            ReportOutcome::kApplied);
  ASSERT_EQ(engine_a
                .OnOrderReport(MakeFill(c2, 2002, 100, 0, 2, 1'200))
                .outcome,
            ReportOutcome::kApplied);

  // child 3: rejected odd-lot 50, returning 50 to remaining.
  const ChildOrderId c3 = submit_a(50);
  ASSERT_EQ(c3, 3U);
  ASSERT_EQ(engine_a.OnOrderReport(MakeReport(c3, ReportKind::kNewReject,
                                              1'300))
                .outcome,
            ReportOutcome::kApplied);
  ASSERT_TRUE(engine_a.VerifyAllInvariants());

  const ParentOrder& parent_a = GetParent(engine_a, 20);
  EXPECT_EQ(parent_a.filled_qty, 200);
  EXPECT_EQ(parent_a.live_leaves, 100);
  EXPECT_EQ(parent_a.remaining_qty, 50);
  EXPECT_EQ(parent_a.state, ParentState::kActive);

  const std::vector<ChildOrderSnapshot> snapshots =
      engine_a.ChildTracker().ExportSnapshots(20);
  ASSERT_EQ(snapshots.size(), 3U);

  MockSender sender_b;
  MockMarketData market_b;
  MockClock clock_b;
  AlgoEngine engine_b(sender_b, market_b, clock_b);
  ASSERT_EQ(engine_b.SubmitParent(request).status, SubmitStatus::kAccepted);
  ASSERT_TRUE(engine_b.ImportChildSnapshots(20, snapshots));
  EXPECT_TRUE(engine_b.VerifyAllInvariants());
  ExpectChildParentAgreement(engine_b, 20);

  const ParentOrder& recovered_b = GetParent(engine_b, 20);
  EXPECT_EQ(recovered_b.filled_qty, 200);
  EXPECT_EQ(recovered_b.live_leaves, 100);
  EXPECT_EQ(recovered_b.pending_new_leaves, 0);
  EXPECT_EQ(recovered_b.pending_cancel_leaves, 0);
  EXPECT_EQ(recovered_b.remaining_qty, 50);

  // Complete the recovered live child.
  ASSERT_EQ(engine_b
                .OnOrderReport(MakeFill(c1, 2001, 100, 0, 10, 2'000))
                .outcome,
            ReportOutcome::kApplied);
  EXPECT_TRUE(engine_b.VerifyAllInvariants());
  EXPECT_EQ(GetParent(engine_b, 20).filled_qty, 300);
  EXPECT_EQ(GetParent(engine_b, 20).remaining_qty, 50);
  EXPECT_EQ(GetParent(engine_b, 20).live_leaves, 0);

  // Sell odd-lot tail is orderable in one shot.
  const Qty slice = engine_b.ParentManager().ComputeOrderableSlice(20, 100);
  EXPECT_EQ(slice, 50);

  ChildOrderId tail_child_id = 0;
  ASSERT_TRUE(engine_b.SubmitChildOrder(20, slice, 10'000, OrderType::kLimit,
                                        &tail_child_id));
  EXPECT_EQ(tail_child_id, 4U);
  for (const ChildOrderSnapshot& snapshot : snapshots) {
    EXPECT_NE(tail_child_id, snapshot.child_id);
  }
  ASSERT_EQ(sender_b.new_orders.size(), 1U);
  EXPECT_EQ(sender_b.new_orders[0].qty, 50);

  ASSERT_EQ(engine_b.OnOrderReport(MakeAck(tail_child_id, 4004, 2'100)).outcome,
            ReportOutcome::kApplied);
  ASSERT_EQ(engine_b
                .OnOrderReport(MakeFill(tail_child_id, 4004, 50, 0, 11, 2'200))
                .outcome,
            ReportOutcome::kApplied);

  const ParentOrder& final_b = GetParent(engine_b, 20);
  EXPECT_EQ(final_b.state, ParentState::kCompleted);
  EXPECT_EQ(final_b.filled_qty, 350);
  EXPECT_EQ(final_b.total_qty, 350);
  EXPECT_EQ(final_b.remaining_qty, 0);
  EXPECT_EQ(final_b.ActiveLeaves(), 0);
  EXPECT_TRUE(engine_b.VerifyAllInvariants());
  ExpectChildParentAgreement(engine_b, 20);
}

// ---------------------------------------------------------------------------
// Scenario 4: Sparse recovered child ids advance next_child_id_ past max id;
// repeat imports for the same parent are rejected atomically.
// ---------------------------------------------------------------------------
TEST(RecoveryTest, ImportAdvancesNextChildIdAndRejectsRepeatImport) {
  MockSender sender;
  MockMarketData market;
  MockClock clock;
  AlgoEngine engine(sender, market, clock);
  const ParentSubmitRequest request =
      MakeParentRequest(40, Side::kBuy, 1'000, 100);
  ASSERT_EQ(engine.SubmitParent(request).status, SubmitStatus::kAccepted);

  std::vector<ChildOrderSnapshot> snapshots;
  snapshots.push_back(MakeSnapshot(40, 3, ChildState::kFilled, 100, 100, 0));
  snapshots.push_back(MakeSnapshot(40, 9, ChildState::kLive, 200, 50, 150));
  ChildOrderSnapshot pending = MakeSnapshot(
      40, 12, ChildState::kPendingNew, 100, 0, 100, true);
  pending.exchange_order_id = 0;
  snapshots.push_back(pending);

  ASSERT_TRUE(engine.ImportChildSnapshots(40, snapshots));
  EXPECT_TRUE(engine.VerifyAllInvariants());
  const ParentOrder& parent = GetParent(engine, 40);
  EXPECT_EQ(parent.filled_qty, 150);
  EXPECT_EQ(parent.live_leaves, 150);
  EXPECT_EQ(parent.pending_new_leaves, 100);
  EXPECT_EQ(parent.pending_cancel_leaves, 0);
  EXPECT_EQ(parent.remaining_qty, 600);
  ExpectChildParentAgreement(engine, 40);

  // Importing again for a parent that already has child records is rejected.
  EXPECT_FALSE(engine.ImportChildSnapshots(40, snapshots));
  EXPECT_TRUE(engine.VerifyAllInvariants());
  EXPECT_EQ(GetParent(engine, 40).remaining_qty, 600);
  EXPECT_EQ(engine.ChildTracker().Size(), 3U);

  ChildOrderId new_child_id = 0;
  ASSERT_TRUE(engine.SubmitChildOrder(40, 100, 10'000, OrderType::kLimit,
                                      &new_child_id));
  EXPECT_EQ(new_child_id, 13U);
  for (const ChildOrderSnapshot& snapshot : snapshots) {
    EXPECT_NE(new_child_id, snapshot.child_id);
  }
  ASSERT_EQ(sender.new_orders.size(), 1U);
  EXPECT_EQ(sender.new_orders[0].child_id, 13U);
  EXPECT_TRUE(engine.VerifyAllInvariants());
}

// ---------------------------------------------------------------------------
// Scenario 5: Duplicate / malformed snapshots are rejected without mutating
// parent buckets, tracker contents, or the child-id allocator.
// ---------------------------------------------------------------------------
TEST(RecoveryTest, RejectsMalformedAndDuplicateSnapshotsAtomically) {
  MockSender sender;
  MockMarketData market;
  MockClock clock;
  AlgoEngine engine(sender, market, clock);
  const ParentSubmitRequest request =
      MakeParentRequest(30, Side::kBuy, 1'000, 100);
  ASSERT_EQ(engine.SubmitParent(request).status, SubmitStatus::kAccepted);

  auto expect_rejected = [&](const std::vector<ChildOrderSnapshot>& snapshots,
                             const char* label) {
    SCOPED_TRACE(label);
    EXPECT_FALSE(engine.ImportChildSnapshots(30, snapshots));
    EXPECT_TRUE(engine.VerifyAllInvariants());
    const ParentOrder& parent = GetParent(engine, 30);
    EXPECT_EQ(parent.filled_qty, 0);
    EXPECT_EQ(parent.pending_new_leaves, 0);
    EXPECT_EQ(parent.live_leaves, 0);
    EXPECT_EQ(parent.pending_cancel_leaves, 0);
    EXPECT_EQ(parent.remaining_qty, 1'000);
    EXPECT_EQ(parent.state, ParentState::kActive);
    EXPECT_EQ(engine.ChildTracker().Size(), 0U);
  };

  // Unknown parent id.
  EXPECT_FALSE(engine.ImportChildSnapshots(
      999, {MakeSnapshot(999, 5, ChildState::kLive, 300, 100, 200)}));
  EXPECT_TRUE(engine.VerifyAllInvariants());

  // Duplicate child ids inside the batch.
  expect_rejected(
      {MakeSnapshot(30, 5, ChildState::kLive, 300, 100, 200),
       MakeSnapshot(30, 5, ChildState::kLive, 300, 100, 200)},
      "duplicate child_id in batch");

  // Wrong parent_id inside snapshot.
  expect_rejected({MakeSnapshot(99, 5, ChildState::kLive, 300, 100, 200)},
                  "snapshot parent mismatch");

  // Zero child id.
  expect_rejected({MakeSnapshot(30, 0, ChildState::kLive, 300, 100, 200)},
                  "zero child_id");

  // kFilled with non-zero leaves.
  expect_rejected({MakeSnapshot(30, 5, ChildState::kFilled, 300, 200, 100)},
                  "filled with leaves");

  // kFilled where filled != orig.
  expect_rejected({MakeSnapshot(30, 5, ChildState::kFilled, 300, 200, 0)},
                  "filled qty mismatch");

  // kLive with zero leaves.
  expect_rejected({MakeSnapshot(30, 5, ChildState::kLive, 300, 300, 0)},
                  "live zero leaves");

  // Active state where filled + leaves != orig.
  expect_rejected({MakeSnapshot(30, 5, ChildState::kLive, 300, 100, 100)},
                  "live sum mismatch");
  expect_rejected(
      {MakeSnapshot(30, 5, ChildState::kPendingNew, 300, 100, 100)},
      "pending_new sum mismatch");
  expect_rejected(
      {MakeSnapshot(30, 5, ChildState::kPendingCancel, 300, 100, 100)},
      "pending_cancel sum mismatch");

  // kCancelled with non-zero leaves.
  expect_rejected({MakeSnapshot(30, 5, ChildState::kCancelled, 300, 100, 100)},
                  "cancelled with leaves");

  // kRejected with non-zero filled qty.
  expect_rejected({MakeSnapshot(30, 5, ChildState::kRejected, 300, 100, 0)},
                  "rejected with filled");

  // cancel_pending_ack only valid for kPendingNew.
  expect_rejected(
      {MakeSnapshot(30, 5, ChildState::kLive, 300, 100, 200, true)},
      "deferred cancel flag on live");
  expect_rejected(
      {MakeSnapshot(30, 5, ChildState::kFilled, 300, 300, 0, true)},
      "deferred cancel flag on filled");

  // Negative / non-positive quantities.
  expect_rejected({MakeSnapshot(30, 5, ChildState::kPendingNew, 0, 0, 0)},
                  "zero orig_qty");
  expect_rejected({MakeSnapshot(30, 5, ChildState::kLive, 300, -100, 400)},
                  "negative filled_qty");
  expect_rejected({MakeSnapshot(30, 5, ChildState::kLive, 300, 0, -100)},
                  "negative leaves_qty");

  // Symbol / side mismatch against the parent.
  expect_rejected(
      {MakeSnapshot(30, 5, ChildState::kLive, 300, 100, 200, false, 600'001)},
      "symbol mismatch");
  expect_rejected(
      {MakeSnapshot(30, 5, ChildState::kLive, 300, 100, 200, false, 600'000,
                    Side::kSell)},
      "side mismatch");

  // Active leaves exceeding parent total_qty (sum passes per-snapshot checks,
  // rejected by accounting restoration).
  expect_rejected(
      {MakeSnapshot(30, 5, ChildState::kLive, 600, 0, 600),
       MakeSnapshot(30, 6, ChildState::kLive, 600, 0, 600)},
      "accounting exceeds total_qty");

  // Max child id cannot advance the allocator safely.
  expect_rejected(
      {MakeSnapshot(30, std::numeric_limits<ChildOrderId>::max(),
                    ChildState::kLive, 300, 100, 200)},
      "max child_id");

  // Failed imports must not consume child ids.
  ChildOrderId child_id = 0;
  ASSERT_TRUE(engine.SubmitChildOrder(30, 100, 10'000, OrderType::kLimit,
                                      &child_id));
  EXPECT_EQ(child_id, 1U);
  ASSERT_EQ(sender.new_orders.size(), 1U);
  EXPECT_EQ(sender.new_orders[0].child_id, 1U);
  EXPECT_TRUE(engine.VerifyAllInvariants());
}

// ---------------------------------------------------------------------------
// Scenario 6: overflow-safe accounting restoration rejects wrapping bucket
// sums (including with verify_invariants = false) and preoccupied parents.
// ---------------------------------------------------------------------------
TEST(RecoveryTest, RestoreAccountingRejectsOverflowAndPreoccupiedParents) {
  const Qty kMax = std::numeric_limits<Qty>::max();

  auto make_params = [](ParentOrderId id, Side side, Qty total, Qty lot) {
    ParentOrderParams params;
    params.parent_id = id;
    params.symbol_id = 600'000;
    params.account_id = 42;
    params.side = side;
    params.total_qty = total;
    params.lot_size = lot;
    params.start_ts_ms = 0;
    params.end_ts_ms = 60'000;
    return params;
  };

  for (const bool verify : {false, true}) {
    SCOPED_TRACE(verify ? "verify_invariants=true"
                        : "verify_invariants=false");
    ParentOrderManager manager(verify);
    ASSERT_TRUE(manager.CreateParent(make_params(60, Side::kSell, kMax, 1)));
    ASSERT_TRUE(manager.Activate(60));

    // Each bucket fits in int64, but 3 * (2^63 - 1) wraps uint64 to
    // 2^63 - 3 <= total_qty, which the old uint64 sum accepted.
    EXPECT_FALSE(manager.RestoreAccounting(60, kMax, kMax, kMax, 0));
    const ParentOrder& order = *manager.Find(60);
    EXPECT_EQ(order.state, ParentState::kActive);
    EXPECT_EQ(order.filled_qty, 0);
    EXPECT_EQ(order.pending_new_leaves, 0);
    EXPECT_EQ(order.live_leaves, 0);
    EXPECT_EQ(order.pending_cancel_leaves, 0);
    EXPECT_EQ(order.remaining_qty, kMax);
    EXPECT_TRUE(manager.VerifyAllInvariants());

    // Sum past INT64_MAX while still representable in uint64.
    EXPECT_FALSE(manager.RestoreAccounting(60, kMax, 1, 0, 0));
    EXPECT_TRUE(manager.VerifyAllInvariants());

    // Negative bucket rejected.
    EXPECT_FALSE(manager.RestoreAccounting(60, -1, 0, 0, 0));
    EXPECT_TRUE(manager.VerifyAllInvariants());

    // Valid restore still succeeds.
    EXPECT_TRUE(manager.RestoreAccounting(60, 10, 0, 0, 0));
    EXPECT_EQ(manager.Find(60)->remaining_qty, kMax - 10);
    EXPECT_TRUE(manager.VerifyAllInvariants());
  }

  // Parent already carrying active leaves or fills rejects restoration.
  {
    ParentOrderManager manager;
    ASSERT_TRUE(manager.CreateParent(make_params(61, Side::kBuy, 1'000, 100)));
    ASSERT_TRUE(manager.Activate(61));
    ASSERT_TRUE(manager.ReserveNewChild(61, 100));

    EXPECT_FALSE(manager.RestoreAccounting(61, 0, 0, 0, 0));
    EXPECT_EQ(manager.Find(61)->pending_new_leaves, 100);
    EXPECT_EQ(manager.Find(61)->remaining_qty, 900);

    ASSERT_TRUE(manager.OnChildAck(61, 100));
    ASSERT_TRUE(manager.OnChildFill(61, 100, ChildState::kLive));
    EXPECT_FALSE(manager.RestoreAccounting(61, 0, 0, 0, 0));
    EXPECT_EQ(manager.Find(61)->filled_qty, 100);
    EXPECT_EQ(manager.Find(61)->remaining_qty, 900);
    EXPECT_TRUE(manager.VerifyAllInvariants());
  }
}

// ---------------------------------------------------------------------------
// Scenario 6b: RestoreAccounting only accepts open parent states.
// ---------------------------------------------------------------------------
TEST(RecoveryTest, RestoreAccountingRejectsNonOpenParentStates) {
  auto make_params = [](ParentOrderId id, Side side, Qty total) {
    ParentOrderParams params;
    params.parent_id = id;
    params.symbol_id = 600'000;
    params.account_id = 42;
    params.side = side;
    params.total_qty = total;
    params.lot_size = 100;
    params.start_ts_ms = 0;
    params.end_ts_ms = 60'000;
    return params;
  };

  {
    ParentOrderManager manager;
    ASSERT_TRUE(manager.CreateParent(make_params(70, Side::kBuy, 1'000)));
    ASSERT_EQ(manager.Find(70)->state, ParentState::kPending);
    EXPECT_FALSE(manager.RestoreAccounting(70, 0, 0, 0, 0));
    EXPECT_EQ(manager.Find(70)->state, ParentState::kPending);
  }
  {
    ParentOrderManager manager;
    ASSERT_TRUE(manager.CreateParent(make_params(71, Side::kBuy, 1'000)));
    ASSERT_TRUE(manager.Activate(71));
    ASSERT_TRUE(manager.ReserveNewChild(71, 1'000));
    ASSERT_TRUE(manager.OnChildAck(71, 1'000));
    ASSERT_TRUE(manager.OnChildFill(71, 1'000, ChildState::kLive));
    ASSERT_EQ(manager.Find(71)->state, ParentState::kCompleted);
    EXPECT_FALSE(manager.RestoreAccounting(71, 0, 0, 0, 0));
    EXPECT_EQ(manager.Find(71)->state, ParentState::kCompleted);
    EXPECT_TRUE(manager.VerifyAllInvariants());
  }
  {
    ParentOrderManager manager;
    ASSERT_TRUE(manager.CreateParent(make_params(72, Side::kSell, 150)));
    ASSERT_TRUE(manager.Activate(72));
    ASSERT_TRUE(manager.CompleteWithResidue(72));
    ASSERT_EQ(manager.Find(72)->state, ParentState::kCompletedWithResidue);
    EXPECT_FALSE(manager.RestoreAccounting(72, 0, 0, 0, 0));
    EXPECT_EQ(manager.Find(72)->state, ParentState::kCompletedWithResidue);
  }
  {
    ParentOrderManager manager;
    ASSERT_TRUE(manager.CreateParent(make_params(73, Side::kBuy, 1'000)));
    ASSERT_TRUE(manager.Cancel(73));
    ASSERT_EQ(manager.Find(73)->state, ParentState::kCancelled);
    EXPECT_FALSE(manager.RestoreAccounting(73, 0, 0, 0, 0));
    EXPECT_EQ(manager.Find(73)->state, ParentState::kCancelled);
  }
  {
    ParentOrderManager manager;
    ASSERT_TRUE(manager.CreateParent(make_params(74, Side::kBuy, 1'000)));
    ASSERT_TRUE(manager.Reject(74));
    ASSERT_EQ(manager.Find(74)->state, ParentState::kRejected);
    EXPECT_FALSE(manager.RestoreAccounting(74, 0, 0, 0, 0));
    EXPECT_EQ(manager.Find(74)->state, ParentState::kRejected);
  }
}

// ---------------------------------------------------------------------------
// Scenario 6c: ImportSnapshots rejects bucket totals that overflow int64 or
// wrap uint64 without mutating parent, tracker, or allocator.
// ---------------------------------------------------------------------------
TEST(RecoveryTest, ImportSnapshotsRejectsBucketSumOverflowWithoutMutation) {
  const Qty kMax = std::numeric_limits<Qty>::max();
  MockSender sender;
  MockMarketData market;
  MockClock clock;
  AlgoEngine engine(sender, market, clock);
  ASSERT_EQ(engine.SubmitParent(MakeParentRequest(80, Side::kBuy, kMax, 1))
                .status,
            SubmitStatus::kAccepted);

  auto expect_rejected = [&](const std::vector<ChildOrderSnapshot>& snapshots,
                             const char* label) {
    SCOPED_TRACE(label);
    EXPECT_FALSE(engine.ImportChildSnapshots(80, snapshots));
    EXPECT_TRUE(engine.VerifyAllInvariants());
    EXPECT_EQ(engine.ChildTracker().Size(), 0U);
    const ParentOrder& parent = GetParent(engine, 80);
    EXPECT_EQ(parent.state, ParentState::kActive);
    EXPECT_EQ(parent.filled_qty, 0);
    EXPECT_EQ(parent.pending_new_leaves, 0);
    EXPECT_EQ(parent.live_leaves, 0);
    EXPECT_EQ(parent.pending_cancel_leaves, 0);
    EXPECT_EQ(parent.remaining_qty, kMax);
  };

  // Two max fills overflow signed int64 accumulation.
  expect_rejected({MakeSnapshot(80, 1, ChildState::kFilled, kMax, kMax, 0),
                   MakeSnapshot(80, 2, ChildState::kFilled, kMax, kMax, 0)},
                  "two max filled snapshots");
  // Three max fills wrap uint64 accumulation past UINT64_MAX; the old code
  // saw 2^63 - 3 <= total_qty and accepted.
  expect_rejected({MakeSnapshot(80, 1, ChildState::kFilled, kMax, kMax, 0),
                   MakeSnapshot(80, 2, ChildState::kFilled, kMax, kMax, 0),
                   MakeSnapshot(80, 3, ChildState::kFilled, kMax, kMax, 0)},
                  "three max filled snapshots");
  // Leaves buckets overflow across active states.
  expect_rejected(
      {MakeSnapshot(80, 1, ChildState::kLive, kMax, 0, kMax),
       MakeSnapshot(80, 2, ChildState::kLive, kMax, 0, kMax)},
      "two max leaves snapshots");
  expect_rejected(
      {MakeSnapshot(80, 1, ChildState::kFilled, kMax, kMax, 0),
       MakeSnapshot(80, 2, ChildState::kLive, kMax, 0, kMax),
       MakeSnapshot(80, 3, ChildState::kPendingNew, kMax, 0, kMax)},
      "three max buckets snapshots");

  // Tracker and allocator are untouched; a valid import still succeeds.
  ASSERT_TRUE(engine.ImportChildSnapshots(
      80, {MakeSnapshot(80, 5, ChildState::kFilled, 5, 5, 0)}));
  EXPECT_EQ(GetParent(engine, 80).filled_qty, 5);
  EXPECT_EQ(GetParent(engine, 80).remaining_qty, kMax - 5);
  EXPECT_TRUE(engine.VerifyAllInvariants());
}

// ---------------------------------------------------------------------------
// Scenario 6d: Recovery finalizes already-complete and buy odd-lot residue
// parents.
// ---------------------------------------------------------------------------
TEST(RecoveryTest, RecoveryFinalizesCompletedAndBuyOddLotResidueParents) {
  {
    MockSender sender;
    MockMarketData market;
    MockClock clock;
    AlgoEngine engine(sender, market, clock);
    ASSERT_EQ(engine.SubmitParent(MakeParentRequest(90, Side::kBuy, 400, 100))
                  .status,
              SubmitStatus::kAccepted);
    ASSERT_TRUE(engine.ImportChildSnapshots(
        90, {MakeSnapshot(90, 1, ChildState::kFilled, 350, 350, 0)}));
    EXPECT_TRUE(engine.VerifyAllInvariants());
    const ParentOrder& parent = GetParent(engine, 90);
    EXPECT_EQ(parent.state, ParentState::kCompletedWithResidue);
    EXPECT_EQ(parent.residue_reason, ResidueReason::kBuyOddLot);
    EXPECT_EQ(parent.filled_qty, 350);
    EXPECT_EQ(parent.remaining_qty, 50);
    EXPECT_EQ(parent.ActiveLeaves(), 0);
    EXPECT_TRUE(parent.CheckInvariant());
  }
  {
    MockSender sender;
    MockMarketData market;
    MockClock clock;
    AlgoEngine engine(sender, market, clock);
    ASSERT_EQ(
        engine.SubmitParent(MakeParentRequest(91, Side::kBuy, 1'000, 100))
            .status,
        SubmitStatus::kAccepted);
    ASSERT_TRUE(engine.ImportChildSnapshots(
        91, {MakeSnapshot(91, 1, ChildState::kFilled, 1'000, 1'000, 0)}));
    EXPECT_TRUE(engine.VerifyAllInvariants());
    const ParentOrder& parent = GetParent(engine, 91);
    EXPECT_EQ(parent.state, ParentState::kCompleted);
    EXPECT_EQ(parent.residue_reason, ResidueReason::kNone);
    EXPECT_EQ(parent.filled_qty, 1'000);
    EXPECT_EQ(parent.remaining_qty, 0);
    EXPECT_EQ(parent.ActiveLeaves(), 0);
    EXPECT_TRUE(parent.CheckInvariant());
  }
}

// ---------------------------------------------------------------------------
// Scenario 6e: Cross-parent child_id collision is rejected atomically.
// ---------------------------------------------------------------------------
TEST(RecoveryTest, CrossParentChildIdCollisionRejectedAtomically) {
  MockSender sender;
  MockMarketData market;
  MockClock clock;
  AlgoEngine engine(sender, market, clock);
  ASSERT_EQ(
      engine.SubmitParent(MakeParentRequest(100, Side::kBuy, 1'000, 100))
          .status,
      SubmitStatus::kAccepted);
  ASSERT_EQ(
      engine.SubmitParent(MakeParentRequest(101, Side::kBuy, 1'000, 100))
          .status,
      SubmitStatus::kAccepted);

  const ChildOrderSnapshot first =
      MakeSnapshot(100, 7, ChildState::kLive, 300, 100, 200);
  ASSERT_TRUE(engine.ImportChildSnapshots(100, {first}));
  ASSERT_TRUE(engine.VerifyAllInvariants());
  const ParentOrder before_100 = GetParent(engine, 100);
  const ParentOrder before_101 = GetParent(engine, 101);

  const ChildOrderSnapshot colliding =
      MakeSnapshot(101, 7, ChildState::kLive, 500, 0, 500);
  EXPECT_FALSE(engine.ImportChildSnapshots(101, {colliding}));
  EXPECT_TRUE(engine.VerifyAllInvariants());

  const ParentOrder& after_100 = GetParent(engine, 100);
  const ParentOrder& after_101 = GetParent(engine, 101);
  EXPECT_EQ(after_100.state, before_100.state);
  EXPECT_EQ(after_100.filled_qty, before_100.filled_qty);
  EXPECT_EQ(after_100.live_leaves, before_100.live_leaves);
  EXPECT_EQ(after_100.remaining_qty, before_100.remaining_qty);
  EXPECT_EQ(after_101.state, before_101.state);
  EXPECT_EQ(after_101.filled_qty, 0);
  EXPECT_EQ(after_101.pending_new_leaves, 0);
  EXPECT_EQ(after_101.live_leaves, 0);
  EXPECT_EQ(after_101.pending_cancel_leaves, 0);
  EXPECT_EQ(after_101.remaining_qty, 1'000);
  EXPECT_EQ(engine.ChildTracker().Size(), 1U);
  const std::optional<ChildOrderSnapshot> restored_first =
      engine.ChildTracker().GetSnapshot(7);
  ASSERT_TRUE(restored_first.has_value());
  EXPECT_EQ(restored_first->parent_id, 100U);
  ExpectSnapshotsEqual(*restored_first, first);

  // A batch with a fresh id before the colliding id leaves no partial child.
  EXPECT_FALSE(engine.ImportChildSnapshots(
      101, {MakeSnapshot(101, 8, ChildState::kLive, 100, 0, 100), colliding}));
  EXPECT_TRUE(engine.VerifyAllInvariants());
  EXPECT_EQ(engine.ChildTracker().Size(), 1U);
  EXPECT_FALSE(engine.ChildTracker().GetSnapshot(8).has_value());
  EXPECT_EQ(GetParent(engine, 101).remaining_qty, 1'000);
  EXPECT_EQ(GetParent(engine, 101).live_leaves, 0);
}

}  // namespace
