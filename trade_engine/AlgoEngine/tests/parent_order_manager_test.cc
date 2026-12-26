#include <gtest/gtest.h>

#include <cstdint>
#include <limits>

#include "algo/parent_order_manager.h"

namespace {

using algo::AlgoType;
using algo::ChildState;
using algo::ParentOrder;
using algo::ParentOrderId;
using algo::ParentOrderManager;
using algo::ParentOrderParams;
using algo::ParentState;
using algo::Qty;
using algo::ResidueReason;
using algo::Side;

ParentOrderParams MakeParams(ParentOrderId id, Side side, Qty total,
                             Qty lot = 100) {
  ParentOrderParams params;
  params.parent_id = id;
  params.symbol_id = 600'000;
  params.account_id = 42;
  params.algo_type = AlgoType::kTwap;
  params.side = side;
  params.total_qty = total;
  params.lot_size = lot;
  params.limit_price = 0;
  params.start_ts_ms = 1'000;
  params.end_ts_ms = 2'000;
  return params;
}

const ParentOrder& Get(const ParentOrderManager& mgr, ParentOrderId id) {
  const ParentOrder* order = mgr.Find(id);
  if (order == nullptr) {
    ADD_FAILURE() << "missing parent order " << id;
    static const ParentOrder kDummy{};
    return kDummy;
  }
  return *order;
}

void ExpectUnchanged(const ParentOrder& before, const ParentOrderManager& mgr,
                     ParentOrderId id) {
  const ParentOrder& now = Get(mgr, id);
  EXPECT_EQ(now.state, before.state);
  EXPECT_EQ(now.residue_reason, before.residue_reason);
  EXPECT_EQ(now.filled_qty, before.filled_qty);
  EXPECT_EQ(now.pending_new_leaves, before.pending_new_leaves);
  EXPECT_EQ(now.live_leaves, before.live_leaves);
  EXPECT_EQ(now.pending_cancel_leaves, before.pending_cancel_leaves);
  EXPECT_EQ(now.remaining_qty, before.remaining_qty);
  EXPECT_EQ(now.total_qty, before.total_qty);
  EXPECT_TRUE(now.CheckInvariant());
}

void CreateActivated(ParentOrderManager& mgr, ParentOrderId id, Side side,
                     Qty total, Qty lot = 100) {
  ASSERT_TRUE(mgr.CreateParent(MakeParams(id, side, total, lot)));
  ASSERT_TRUE(mgr.Activate(id));
  ASSERT_TRUE(mgr.VerifyAllInvariants());
}

void PutLiveLeaves(ParentOrderManager& mgr, ParentOrderId id, Qty qty) {
  ASSERT_TRUE(mgr.ReserveNewChild(id, qty));
  ASSERT_TRUE(mgr.OnChildAck(id, qty));
  ASSERT_TRUE(mgr.VerifyAllInvariants());
}

void ExpectTerminalRejectsAll(ParentOrderManager& mgr, ParentOrderId id) {
  const ParentOrder before = *mgr.Find(id);
  const ParentState terminal = before.state;
  ASSERT_TRUE(terminal == ParentState::kCompleted ||
              terminal == ParentState::kCompletedWithResidue ||
              terminal == ParentState::kCancelled ||
              terminal == ParentState::kRejected);

  EXPECT_FALSE(mgr.Activate(id));
  EXPECT_FALSE(mgr.Reject(id));
  EXPECT_FALSE(mgr.Pause(id));
  EXPECT_FALSE(mgr.Resume(id));
  EXPECT_FALSE(mgr.BeginCancel(id));
  EXPECT_FALSE(mgr.Cancel(id));
  EXPECT_FALSE(mgr.CompleteWithResidue(id));
  EXPECT_FALSE(mgr.TryFinalizeBuyOddLotResidue(id));

  EXPECT_FALSE(mgr.ReserveNewChild(id, 100));
  EXPECT_FALSE(mgr.RollbackNewChild(id, 100));
  EXPECT_FALSE(mgr.OnChildAck(id, 100));
  EXPECT_FALSE(mgr.OnChildNewReject(id, 100));
  EXPECT_FALSE(mgr.OnChildPendingCancel(id, 100));
  EXPECT_FALSE(mgr.OnChildCancelReject(id, 100));
  EXPECT_FALSE(mgr.OnChildCanceled(id, 100, ChildState::kLive));
  EXPECT_FALSE(mgr.OnChildFill(id, 100, ChildState::kLive));

  EXPECT_EQ(mgr.ComputeOrderableSlice(id, 100), 0);
  ExpectUnchanged(before, mgr, id);
}

// ---------------------------------------------------------------------------
// Creation validation
// ---------------------------------------------------------------------------
TEST(ParentOrderManagerTest, CreateParentValidation) {
  ParentOrderManager mgr;
  EXPECT_EQ(mgr.Size(), 0U);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  ParentOrderParams p = MakeParams(1, Side::kBuy, 1'000, 100);
  EXPECT_TRUE(mgr.CreateParent(p));
  EXPECT_EQ(mgr.Size(), 1U);

  const ParentOrder* o = mgr.Find(1);
  ASSERT_NE(o, nullptr);
  EXPECT_EQ(o->parent_id, 1U);
  EXPECT_EQ(o->symbol_id, 600'000U);
  EXPECT_EQ(o->account_id, 42U);
  EXPECT_EQ(o->algo_type, AlgoType::kTwap);
  EXPECT_EQ(o->side, Side::kBuy);
  EXPECT_EQ(o->total_qty, 1'000);
  EXPECT_EQ(o->lot_size, 100);
  EXPECT_EQ(o->limit_price, 0);
  EXPECT_EQ(o->start_ts_ms, 1'000);
  EXPECT_EQ(o->end_ts_ms, 2'000);
  EXPECT_EQ(o->state, ParentState::kPending);
  EXPECT_EQ(o->residue_reason, ResidueReason::kNone);
  EXPECT_EQ(o->filled_qty, 0);
  EXPECT_EQ(o->pending_new_leaves, 0);
  EXPECT_EQ(o->live_leaves, 0);
  EXPECT_EQ(o->pending_cancel_leaves, 0);
  EXPECT_EQ(o->remaining_qty, 1'000);
  EXPECT_EQ(o->ActiveLeaves(), 0);
  EXPECT_TRUE(o->CheckInvariant());

  EXPECT_NE(mgr.Find(1), nullptr);
  EXPECT_EQ(mgr.Find(999), nullptr);

  // Duplicate parent_id rejected, existing order untouched.
  EXPECT_FALSE(mgr.CreateParent(p));
  EXPECT_EQ(mgr.Size(), 1U);
  EXPECT_EQ(Get(mgr, 1).remaining_qty, 1'000);

  // Invalid quantity / lot / limit price.
  EXPECT_FALSE(mgr.CreateParent(MakeParams(2, Side::kBuy, 0, 100)));
  EXPECT_FALSE(mgr.CreateParent(MakeParams(3, Side::kBuy, -100, 100)));
  EXPECT_FALSE(mgr.CreateParent(MakeParams(4, Side::kBuy, 1'000, 0)));
  EXPECT_FALSE(mgr.CreateParent(MakeParams(5, Side::kBuy, 1'000, -100)));

  // Invalid time window: end_ts_ms must not precede start_ts_ms.
  ParentOrderParams backwards = MakeParams(13, Side::kBuy, 1'000, 100);
  backwards.start_ts_ms = 2'000;
  backwards.end_ts_ms = 1'999;
  EXPECT_FALSE(mgr.CreateParent(backwards));

  ParentOrderParams equal_ts = MakeParams(14, Side::kBuy, 1'000, 100);
  equal_ts.start_ts_ms = 500;
  equal_ts.end_ts_ms = 500;
  EXPECT_TRUE(mgr.CreateParent(equal_ts));

  ParentOrderParams zero_ts;
  zero_ts.parent_id = 15;
  zero_ts.symbol_id = 1;
  zero_ts.account_id = 2;
  zero_ts.side = Side::kBuy;
  zero_ts.total_qty = 200;
  EXPECT_EQ(zero_ts.start_ts_ms, 0);
  EXPECT_EQ(zero_ts.end_ts_ms, 0);
  EXPECT_TRUE(mgr.CreateParent(zero_ts));

  ParentOrderParams bad_limit = MakeParams(6, Side::kBuy, 1'000, 100);
  bad_limit.limit_price = -1;
  EXPECT_FALSE(mgr.CreateParent(bad_limit));

  ParentOrderParams ok_limit = MakeParams(7, Side::kBuy, 1'000, 100);
  ok_limit.limit_price = 1'000;
  EXPECT_TRUE(mgr.CreateParent(ok_limit));

  // Non-lot-multiple buy rejected, including buy below one lot.
  EXPECT_FALSE(mgr.CreateParent(MakeParams(8, Side::kBuy, 150, 100)));
  EXPECT_FALSE(mgr.CreateParent(MakeParams(9, Side::kBuy, 50, 100)));

  // Odd-lot sells are allowed.
  EXPECT_TRUE(mgr.CreateParent(MakeParams(10, Side::kSell, 250, 100)));
  EXPECT_TRUE(mgr.CreateParent(MakeParams(11, Side::kSell, 50, 100)));

  // Default lot size is 100.
  ParentOrderParams defaults;
  defaults.parent_id = 12;
  defaults.symbol_id = 1;
  defaults.account_id = 2;
  defaults.side = Side::kBuy;
  defaults.total_qty = 200;
  EXPECT_EQ(defaults.lot_size, 100);
  EXPECT_TRUE(mgr.CreateParent(defaults));

  EXPECT_EQ(mgr.Size(), 7U);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

// ---------------------------------------------------------------------------
// FSM: valid transitions
// ---------------------------------------------------------------------------
TEST(ParentOrderManagerTest, FsmValidTransitions) {
  ParentOrderManager mgr;

  // Pending -> Active -> Paused -> Active -> Cancelled (no active leaves).
  ASSERT_TRUE(mgr.CreateParent(MakeParams(1, Side::kBuy, 1'000)));
  EXPECT_TRUE(mgr.Activate(1));
  EXPECT_EQ(Get(mgr, 1).state, ParentState::kActive);
  EXPECT_TRUE(mgr.Pause(1));
  EXPECT_EQ(Get(mgr, 1).state, ParentState::kPaused);
  EXPECT_TRUE(mgr.Resume(1));
  EXPECT_EQ(Get(mgr, 1).state, ParentState::kActive);
  EXPECT_TRUE(mgr.Cancel(1));
  EXPECT_EQ(Get(mgr, 1).state, ParentState::kCancelled);

  // Active -> Cancelling via active leaves -> Cancelled after last leaf.
  CreateActivated(mgr, 2, Side::kBuy, 1'000);
  ASSERT_TRUE(mgr.ReserveNewChild(2, 200));
  EXPECT_TRUE(mgr.BeginCancel(2));
  EXPECT_EQ(Get(mgr, 2).state, ParentState::kCancelling);
  EXPECT_TRUE(mgr.OnChildCanceled(2, 200, ChildState::kPendingNew));
  EXPECT_EQ(Get(mgr, 2).state, ParentState::kCancelled);

  // Pending -> Cancelled.
  ASSERT_TRUE(mgr.CreateParent(MakeParams(3, Side::kBuy, 1'000)));
  EXPECT_TRUE(mgr.Cancel(3));
  EXPECT_EQ(Get(mgr, 3).state, ParentState::kCancelled);

  // Pending -> Rejected.
  ASSERT_TRUE(mgr.CreateParent(MakeParams(4, Side::kBuy, 1'000)));
  EXPECT_TRUE(mgr.Reject(4));
  EXPECT_EQ(Get(mgr, 4).state, ParentState::kRejected);

  // Paused -> Cancelling with active leaves.
  CreateActivated(mgr, 5, Side::kBuy, 1'000);
  ASSERT_TRUE(mgr.ReserveNewChild(5, 100));
  ASSERT_TRUE(mgr.Pause(5));
  EXPECT_TRUE(mgr.BeginCancel(5));
  EXPECT_EQ(Get(mgr, 5).state, ParentState::kCancelling);

  // Active with no active leaves -> direct Cancelled via Cancel / BeginCancel.
  CreateActivated(mgr, 6, Side::kBuy, 1'000);
  EXPECT_TRUE(mgr.BeginCancel(6));
  EXPECT_EQ(Get(mgr, 6).state, ParentState::kCancelled);

  CreateActivated(mgr, 7, Side::kBuy, 1'000);
  EXPECT_TRUE(mgr.Cancel(7));
  EXPECT_EQ(Get(mgr, 7).state, ParentState::kCancelled);

  CreateActivated(mgr, 8, Side::kSell, 250);
  ASSERT_TRUE(mgr.Pause(8));
  EXPECT_TRUE(mgr.Cancel(8));
  EXPECT_EQ(Get(mgr, 8).state, ParentState::kCancelled);

  // Explicit CompleteWithResidue from Active / Paused.
  CreateActivated(mgr, 9, Side::kBuy, 1'000);
  EXPECT_TRUE(mgr.CompleteWithResidue(9));
  EXPECT_EQ(Get(mgr, 9).state, ParentState::kCompletedWithResidue);
  EXPECT_EQ(Get(mgr, 9).residue_reason, ResidueReason::kPriceLimit);
  EXPECT_EQ(Get(mgr, 9).remaining_qty, 1'000);

  CreateActivated(mgr, 10, Side::kBuy, 1'000);
  ASSERT_TRUE(mgr.Pause(10));
  EXPECT_TRUE(mgr.CompleteWithResidue(10));
  EXPECT_EQ(Get(mgr, 10).state, ParentState::kCompletedWithResidue);

  // Explicit residue requires remaining > 0 and no active leaves.
  CreateActivated(mgr, 11, Side::kBuy, 1'000);
  ASSERT_TRUE(mgr.ReserveNewChild(11, 1'000));
  EXPECT_FALSE(mgr.CompleteWithResidue(11));
  EXPECT_EQ(Get(mgr, 11).state, ParentState::kActive);

  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

// ---------------------------------------------------------------------------
// FSM: invalid transitions
// ---------------------------------------------------------------------------
TEST(ParentOrderManagerTest, FsmInvalidTransitions) {
  ParentOrderManager mgr;
  const ParentOrderId missing = 999;

  EXPECT_FALSE(mgr.Activate(missing));
  EXPECT_FALSE(mgr.Reject(missing));
  EXPECT_FALSE(mgr.Pause(missing));
  EXPECT_FALSE(mgr.Resume(missing));
  EXPECT_FALSE(mgr.BeginCancel(missing));
  EXPECT_FALSE(mgr.Cancel(missing));
  EXPECT_FALSE(mgr.CompleteWithResidue(missing));
  EXPECT_FALSE(mgr.TryFinalizeBuyOddLotResidue(missing));
  EXPECT_FALSE(mgr.HasBuyOddLotResidue(missing));
  EXPECT_EQ(mgr.ComputeOrderableSlice(missing, 100), 0);
  EXPECT_FALSE(mgr.ReserveNewChild(missing, 100));
  EXPECT_FALSE(mgr.RollbackNewChild(missing, 100));
  EXPECT_FALSE(mgr.OnChildAck(missing, 100));
  EXPECT_FALSE(mgr.OnChildNewReject(missing, 100));
  EXPECT_FALSE(mgr.OnChildPendingCancel(missing, 100));
  EXPECT_FALSE(mgr.OnChildCancelReject(missing, 100));
  EXPECT_FALSE(mgr.OnChildCanceled(missing, 100, ChildState::kLive));
  EXPECT_FALSE(mgr.OnChildFill(missing, 100, ChildState::kLive));

  // Pending restrictions.
  ASSERT_TRUE(mgr.CreateParent(MakeParams(1, Side::kBuy, 1'000)));
  const ParentOrder pending = Get(mgr, 1);
  EXPECT_FALSE(mgr.Pause(1));
  EXPECT_FALSE(mgr.Resume(1));
  EXPECT_FALSE(mgr.BeginCancel(1));
  EXPECT_FALSE(mgr.CompleteWithResidue(1));
  EXPECT_FALSE(mgr.TryFinalizeBuyOddLotResidue(1));
  EXPECT_FALSE(mgr.ReserveNewChild(1, 100));
  ExpectUnchanged(pending, mgr, 1);

  // Active restrictions.
  ASSERT_TRUE(mgr.Activate(1));
  const ParentOrder active = Get(mgr, 1);
  EXPECT_FALSE(mgr.Activate(1));
  EXPECT_FALSE(mgr.Reject(1));
  EXPECT_FALSE(mgr.Resume(1));
  EXPECT_FALSE(mgr.TryFinalizeBuyOddLotResidue(1));
  ExpectUnchanged(active, mgr, 1);

  // Paused restrictions.
  ASSERT_TRUE(mgr.Pause(1));
  const ParentOrder paused = Get(mgr, 1);
  EXPECT_FALSE(mgr.Activate(1));
  EXPECT_FALSE(mgr.Reject(1));
  EXPECT_FALSE(mgr.Pause(1));
  ExpectUnchanged(paused, mgr, 1);
  ASSERT_TRUE(mgr.Resume(1));

  // Cancelling restrictions.
  ASSERT_TRUE(mgr.ReserveNewChild(1, 200));
  ASSERT_TRUE(mgr.BeginCancel(1));
  const ParentOrder cancelling = Get(mgr, 1);
  EXPECT_FALSE(mgr.Activate(1));
  EXPECT_FALSE(mgr.Reject(1));
  EXPECT_FALSE(mgr.Pause(1));
  EXPECT_FALSE(mgr.Resume(1));
  EXPECT_FALSE(mgr.BeginCancel(1));
  EXPECT_FALSE(mgr.Cancel(1));
  EXPECT_FALSE(mgr.CompleteWithResidue(1));
  EXPECT_FALSE(mgr.TryFinalizeBuyOddLotResidue(1));
  ExpectUnchanged(cancelling, mgr, 1);

  // Build each terminal state and assert all outgoing transitions fail.
  CreateActivated(mgr, 201, Side::kBuy, 1'000);
  PutLiveLeaves(mgr, 201, 1'000);
  ASSERT_TRUE(mgr.OnChildFill(201, 1'000, ChildState::kLive));
  ASSERT_EQ(Get(mgr, 201).state, ParentState::kCompleted);
  ExpectTerminalRejectsAll(mgr, 201);

  CreateActivated(mgr, 202, Side::kBuy, 1'000);
  PutLiveLeaves(mgr, 202, 1'000);
  ASSERT_TRUE(mgr.OnChildFill(202, 950, ChildState::kLive));
  ASSERT_TRUE(mgr.OnChildCanceled(202, 50, ChildState::kLive));
  ASSERT_EQ(Get(mgr, 202).state, ParentState::kCompletedWithResidue);
  ExpectTerminalRejectsAll(mgr, 202);

  ASSERT_TRUE(mgr.CreateParent(MakeParams(203, Side::kBuy, 1'000)));
  ASSERT_TRUE(mgr.Cancel(203));
  ASSERT_EQ(Get(mgr, 203).state, ParentState::kCancelled);
  ExpectTerminalRejectsAll(mgr, 203);

  ASSERT_TRUE(mgr.CreateParent(MakeParams(204, Side::kBuy, 1'000)));
  ASSERT_TRUE(mgr.Reject(204));
  ASSERT_EQ(Get(mgr, 204).state, ParentState::kRejected);
  ExpectTerminalRejectsAll(mgr, 204);

  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

// ---------------------------------------------------------------------------
// Five-bucket accounting
// ---------------------------------------------------------------------------
TEST(ParentOrderManagerTest, FiveBucketHappyPath) {
  ParentOrderManager mgr;
  CreateActivated(mgr, 1, Side::kBuy, 1'000);

  // Reserve: remaining -> pending_new.
  ASSERT_TRUE(mgr.ReserveNewChild(1, 400));
  {
    const ParentOrder& o = Get(mgr, 1);
    EXPECT_EQ(o.remaining_qty, 600);
    EXPECT_EQ(o.pending_new_leaves, 400);
    EXPECT_EQ(o.live_leaves, 0);
    EXPECT_EQ(o.pending_cancel_leaves, 0);
    EXPECT_EQ(o.filled_qty, 0);
    EXPECT_TRUE(o.CheckInvariant());
  }

  // Rollback (SendNewOrder == false): pending_new -> remaining.
  ASSERT_TRUE(mgr.RollbackNewChild(1, 100));
  {
    const ParentOrder& o = Get(mgr, 1);
    EXPECT_EQ(o.remaining_qty, 700);
    EXPECT_EQ(o.pending_new_leaves, 300);
    EXPECT_TRUE(mgr.VerifyAllInvariants());
  }

  // Ack: pending_new -> live.
  ASSERT_TRUE(mgr.OnChildAck(1, 300));
  {
    const ParentOrder& o = Get(mgr, 1);
    EXPECT_EQ(o.pending_new_leaves, 0);
    EXPECT_EQ(o.live_leaves, 300);
    EXPECT_EQ(o.remaining_qty, 700);
    EXPECT_TRUE(mgr.VerifyAllInvariants());
  }

  // New reject: pending_new -> remaining.
  ASSERT_TRUE(mgr.ReserveNewChild(1, 200));
  ASSERT_TRUE(mgr.OnChildNewReject(1, 200));
  {
    const ParentOrder& o = Get(mgr, 1);
    EXPECT_EQ(o.pending_new_leaves, 0);
    EXPECT_EQ(o.remaining_qty, 700);
    EXPECT_EQ(o.live_leaves, 300);
    EXPECT_TRUE(mgr.VerifyAllInvariants());
  }

  // Cancel reject: pending_cancel -> live, never remaining.
  ASSERT_TRUE(mgr.OnChildPendingCancel(1, 300));
  {
    const ParentOrder& o = Get(mgr, 1);
    EXPECT_EQ(o.live_leaves, 0);
    EXPECT_EQ(o.pending_cancel_leaves, 300);
    EXPECT_EQ(o.remaining_qty, 700);
  }
  ASSERT_TRUE(mgr.OnChildCancelReject(1, 300));
  {
    const ParentOrder& o = Get(mgr, 1);
    EXPECT_EQ(o.pending_cancel_leaves, 0);
    EXPECT_EQ(o.live_leaves, 300);
    EXPECT_EQ(o.remaining_qty, 700);
    EXPECT_TRUE(mgr.VerifyAllInvariants());
  }

  // Partial fills from live.
  ASSERT_TRUE(mgr.OnChildFill(1, 100, ChildState::kLive));
  ASSERT_TRUE(mgr.OnChildFill(1, 100, ChildState::kLive));
  {
    const ParentOrder& o = Get(mgr, 1);
    EXPECT_EQ(o.filled_qty, 200);
    EXPECT_EQ(o.live_leaves, 100);
    EXPECT_EQ(o.remaining_qty, 700);
    EXPECT_EQ(o.state, ParentState::kActive);
    EXPECT_TRUE(mgr.VerifyAllInvariants());
  }

  // Canceled from live: leaves -> remaining.
  ASSERT_TRUE(mgr.OnChildCanceled(1, 100, ChildState::kLive));
  {
    const ParentOrder& o = Get(mgr, 1);
    EXPECT_EQ(o.live_leaves, 0);
    EXPECT_EQ(o.remaining_qty, 800);
    EXPECT_EQ(o.filled_qty, 200);
    EXPECT_EQ(o.state, ParentState::kActive);
    EXPECT_TRUE(mgr.VerifyAllInvariants());
  }

  // Fill directly from pending_new.
  ASSERT_TRUE(mgr.ReserveNewChild(1, 300));
  ASSERT_TRUE(mgr.OnChildFill(1, 100, ChildState::kPendingNew));
  {
    const ParentOrder& o = Get(mgr, 1);
    EXPECT_EQ(o.pending_new_leaves, 200);
    EXPECT_EQ(o.filled_qty, 300);
    EXPECT_EQ(o.remaining_qty, 500);
    EXPECT_TRUE(mgr.VerifyAllInvariants());
  }

  // Fill from pending_cancel.
  ASSERT_TRUE(mgr.OnChildAck(1, 200));
  ASSERT_TRUE(mgr.OnChildPendingCancel(1, 200));
  ASSERT_TRUE(mgr.OnChildFill(1, 100, ChildState::kPendingCancel));
  ASSERT_TRUE(mgr.OnChildFill(1, 100, ChildState::kPendingCancel));
  {
    const ParentOrder& o = Get(mgr, 1);
    EXPECT_EQ(o.pending_cancel_leaves, 0);
    EXPECT_EQ(o.filled_qty, 500);
    EXPECT_EQ(o.remaining_qty, 500);
    EXPECT_EQ(o.state, ParentState::kActive);
    EXPECT_TRUE(mgr.VerifyAllInvariants());
  }

  // Fill last slice to completion.
  PutLiveLeaves(mgr, 1, 500);
  ASSERT_TRUE(mgr.OnChildFill(1, 500, ChildState::kLive));
  {
    const ParentOrder& o = Get(mgr, 1);
    EXPECT_EQ(o.state, ParentState::kCompleted);
    EXPECT_EQ(o.filled_qty, 1'000);
    EXPECT_EQ(o.remaining_qty, 0);
    EXPECT_EQ(o.ActiveLeaves(), 0);
    EXPECT_EQ(o.residue_reason, ResidueReason::kNone);
    EXPECT_TRUE(o.CheckInvariant());
  }
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

TEST(ParentOrderManagerTest, OnChildCanceledFromAllActiveChildStates) {
  ParentOrderManager mgr;

  // From kLive.
  CreateActivated(mgr, 1, Side::kBuy, 1'000);
  PutLiveLeaves(mgr, 1, 400);
  ASSERT_TRUE(mgr.OnChildCanceled(1, 150, ChildState::kLive));
  {
    const ParentOrder& o = Get(mgr, 1);
    EXPECT_EQ(o.live_leaves, 250);
    EXPECT_EQ(o.remaining_qty, 750);
    EXPECT_EQ(o.filled_qty, 0);
    EXPECT_EQ(o.state, ParentState::kActive);
    EXPECT_TRUE(o.CheckInvariant());
  }

  // From kPendingCancel.
  CreateActivated(mgr, 2, Side::kBuy, 1'000);
  PutLiveLeaves(mgr, 2, 400);
  ASSERT_TRUE(mgr.OnChildPendingCancel(2, 150));
  ASSERT_TRUE(mgr.OnChildCanceled(2, 150, ChildState::kPendingCancel));
  {
    const ParentOrder& o = Get(mgr, 2);
    EXPECT_EQ(o.live_leaves, 250);
    EXPECT_EQ(o.pending_cancel_leaves, 0);
    EXPECT_EQ(o.remaining_qty, 750);
    EXPECT_TRUE(o.CheckInvariant());
  }

  // From kPendingNew (late cancel).
  CreateActivated(mgr, 3, Side::kBuy, 1'000);
  ASSERT_TRUE(mgr.ReserveNewChild(3, 400));
  ASSERT_TRUE(mgr.OnChildCanceled(3, 250, ChildState::kPendingNew));
  {
    const ParentOrder& o = Get(mgr, 3);
    EXPECT_EQ(o.pending_new_leaves, 150);
    EXPECT_EQ(o.remaining_qty, 850);
    EXPECT_EQ(o.live_leaves, 0);
    EXPECT_TRUE(o.CheckInvariant());
  }

  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

// ---------------------------------------------------------------------------
// Slice sizing & zero-lot rules
// ---------------------------------------------------------------------------
TEST(ParentOrderManagerTest, ComputeOrderableSliceBuy) {
  ParentOrderManager mgr;
  ASSERT_TRUE(mgr.CreateParent(MakeParams(1, Side::kBuy, 1'000, 100)));
  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 500), 0);  // still pending
  ASSERT_TRUE(mgr.Activate(1));

  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 0), 0);
  EXPECT_EQ(mgr.ComputeOrderableSlice(1, -100), 0);
  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 99), 0);
  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 150), 100);
  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 1'000), 1'000);
  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 5'000), 1'000);

  ASSERT_TRUE(mgr.ReserveNewChild(1, 400));
  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 250), 200);
  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 600), 600);
  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 1'000), 600);

  ASSERT_TRUE(mgr.Pause(1));
  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 100), 0);
  ASSERT_TRUE(mgr.Resume(1));
  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 100), 100);

  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

TEST(ParentOrderManagerTest, ComputeOrderableSliceSell) {
  ParentOrderManager mgr;
  ASSERT_TRUE(mgr.CreateParent(MakeParams(1, Side::kSell, 350, 100)));
  ASSERT_TRUE(mgr.Activate(1));

  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 0), 0);
  EXPECT_EQ(mgr.ComputeOrderableSlice(1, -50), 0);
  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 50), 0);  // below one lot while remaining >= lot
  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 100), 100);
  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 120), 100);
  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 350), 350);
  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 1'000), 350);

  ASSERT_TRUE(mgr.ReserveNewChild(1, 200));
  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 120), 100);
  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 150), 150);  // exact remaining tail
  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 1'000), 150);

  // Remaining below one lot is always offered as the exact residual tail.
  ParentOrderManager small;
  ASSERT_TRUE(small.CreateParent(MakeParams(2, Side::kSell, 150, 100)));
  ASSERT_TRUE(small.Activate(2));
  ASSERT_TRUE(small.ReserveNewChild(2, 100));
  EXPECT_EQ(small.ComputeOrderableSlice(2, 10), 50);
  EXPECT_EQ(small.ComputeOrderableSlice(2, 50), 50);
  EXPECT_EQ(small.ComputeOrderableSlice(2, 500), 50);
  EXPECT_EQ(small.ComputeOrderableSlice(2, -1), 0);

  EXPECT_TRUE(mgr.VerifyAllInvariants());
  EXPECT_TRUE(small.VerifyAllInvariants());
}

TEST(ParentOrderManagerTest, ReserveNewChildLotConstraints) {
  ParentOrderManager mgr;
  CreateActivated(mgr, 1, Side::kBuy, 1'000);

  // Odd-lot buy reservation refused without mutation.
  const ParentOrder before = Get(mgr, 1);
  EXPECT_FALSE(mgr.ReserveNewChild(1, 50));
  EXPECT_FALSE(mgr.ReserveNewChild(1, 150));
  ExpectUnchanged(before, mgr, 1);

  ASSERT_TRUE(mgr.ReserveNewChild(1, 1'000));
  EXPECT_EQ(Get(mgr, 1).remaining_qty, 0);
  EXPECT_EQ(Get(mgr, 1).pending_new_leaves, 1'000);

  // Sell odd-lot reservation allowed.
  CreateActivated(mgr, 2, Side::kSell, 250);
  EXPECT_TRUE(mgr.ReserveNewChild(2, 250));
  EXPECT_EQ(Get(mgr, 2).remaining_qty, 0);
  EXPECT_EQ(Get(mgr, 2).pending_new_leaves, 250);

  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

// ---------------------------------------------------------------------------
// Buy odd-lot residue
// ---------------------------------------------------------------------------
TEST(ParentOrderManagerTest, BuyOddLotResidueAutoFinalize) {
  ParentOrderManager mgr;
  CreateActivated(mgr, 1, Side::kBuy, 1'000);

  PutLiveLeaves(mgr, 1, 1'000);
  ASSERT_TRUE(mgr.OnChildFill(1, 950, ChildState::kLive));
  {
    const ParentOrder& o = Get(mgr, 1);
    EXPECT_EQ(o.state, ParentState::kActive);
    EXPECT_EQ(o.filled_qty, 950);
    EXPECT_EQ(o.live_leaves, 50);
    EXPECT_EQ(o.remaining_qty, 0);
    EXPECT_FALSE(mgr.HasBuyOddLotResidue(1));
  }

  // Canceling the remaining 50 shares returns them to remaining, which is
  // below one lot and cannot be re-sent => kCompletedWithResidue.
  ASSERT_TRUE(mgr.OnChildCanceled(1, 50, ChildState::kLive));
  {
    const ParentOrder& o = Get(mgr, 1);
    EXPECT_EQ(o.state, ParentState::kCompletedWithResidue);
    EXPECT_EQ(o.residue_reason, ResidueReason::kBuyOddLot);
    EXPECT_EQ(o.filled_qty, 950);
    EXPECT_EQ(o.remaining_qty, 50);
    EXPECT_EQ(o.ActiveLeaves(), 0);
    EXPECT_TRUE(o.CheckInvariant());
  }
  EXPECT_TRUE(mgr.HasBuyOddLotResidue(1));
  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 50), 0);
  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 1'000), 0);
  EXPECT_FALSE(mgr.TryFinalizeBuyOddLotResidue(1));

  const ParentOrder before = Get(mgr, 1);
  EXPECT_FALSE(mgr.ReserveNewChild(1, 50));
  EXPECT_FALSE(mgr.ReserveNewChild(1, 100));
  ExpectUnchanged(before, mgr, 1);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

TEST(ParentOrderManagerTest, BuyOddLotResidueAfterPartialFillAtSliceBoundary) {
  ParentOrderManager mgr;
  CreateActivated(mgr, 7, Side::kBuy, 1'000);

  PutLiveLeaves(mgr, 7, 1'000);
  ASSERT_TRUE(mgr.OnChildFill(7, 750, ChildState::kLive));
  ASSERT_TRUE(mgr.OnChildCanceled(7, 250, ChildState::kLive));
  {
    const ParentOrder& o = Get(mgr, 7);
    EXPECT_EQ(o.state, ParentState::kActive);
    EXPECT_EQ(o.filled_qty, 750);
    EXPECT_EQ(o.remaining_qty, 250);
    EXPECT_EQ(mgr.ComputeOrderableSlice(7, 300), 200);
    EXPECT_FALSE(mgr.HasBuyOddLotResidue(7));
  }

  // Reserve a lot-multiple slice, leaving a 50-share buy residue.
  ASSERT_TRUE(mgr.ReserveNewChild(7, 200));
  const ParentOrder before_bad = Get(mgr, 7);
  EXPECT_FALSE(mgr.ReserveNewChild(7, 50));
  ExpectUnchanged(before_bad, mgr, 7);
  ASSERT_TRUE(mgr.OnChildAck(7, 200));
  ASSERT_TRUE(mgr.OnChildFill(7, 200, ChildState::kLive));
  {
    const ParentOrder& o = Get(mgr, 7);
    EXPECT_EQ(o.state, ParentState::kCompletedWithResidue);
    EXPECT_EQ(o.residue_reason, ResidueReason::kBuyOddLot);
    EXPECT_EQ(o.filled_qty, 950);
    EXPECT_EQ(o.remaining_qty, 50);
    EXPECT_TRUE(o.CheckInvariant());
  }
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

TEST(ParentOrderManagerTest, HasBuyOddLotResidueConditions) {
  ParentOrderManager mgr;

  // Pending buy: false.
  ASSERT_TRUE(mgr.CreateParent(MakeParams(1, Side::kBuy, 1'000)));
  EXPECT_FALSE(mgr.HasBuyOddLotResidue(1));

  // Active buy with remaining >= lot before residue: false.
  ASSERT_TRUE(mgr.Activate(1));
  EXPECT_FALSE(mgr.HasBuyOddLotResidue(1));

  // Active buy with remaining >= lot and no leaves: false.
  ASSERT_TRUE(mgr.ReserveNewChild(1, 1'000));
  ASSERT_TRUE(mgr.OnChildAck(1, 1'000));
  EXPECT_FALSE(mgr.HasBuyOddLotResidue(1));
  ASSERT_TRUE(mgr.OnChildFill(1, 900, ChildState::kLive));
  EXPECT_FALSE(mgr.HasBuyOddLotResidue(1));
  ASSERT_TRUE(mgr.OnChildCanceled(1, 100, ChildState::kLive));
  EXPECT_EQ(Get(mgr, 1).remaining_qty, 100);
  EXPECT_FALSE(mgr.HasBuyOddLotResidue(1));

  // Sell odd-lot tail is never a buy residue.
  CreateActivated(mgr, 2, Side::kSell, 250);
  ASSERT_TRUE(mgr.ReserveNewChild(2, 200));
  EXPECT_FALSE(mgr.OnChildCanceled(2, 0, ChildState::kPendingNew));
  ASSERT_TRUE(mgr.OnChildCanceled(2, 200, ChildState::kPendingNew));
  ASSERT_TRUE(mgr.ReserveNewChild(2, 200));
  EXPECT_EQ(Get(mgr, 2).remaining_qty, 50);
  EXPECT_FALSE(mgr.HasBuyOddLotResidue(2));

  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

TEST(ParentOrderManagerTest, CompleteWithResiduePriceLimit) {
  ParentOrderManager mgr;
  CreateActivated(mgr, 1, Side::kBuy, 1'000);
  EXPECT_TRUE(mgr.CompleteWithResidue(1));
  const ParentOrder& o = Get(mgr, 1);
  EXPECT_EQ(o.state, ParentState::kCompletedWithResidue);
  EXPECT_EQ(o.residue_reason, ResidueReason::kPriceLimit);
  EXPECT_EQ(o.remaining_qty, 1'000);
  EXPECT_EQ(o.ActiveLeaves(), 0);
  EXPECT_TRUE(o.CheckInvariant());

  // Sell side price-limit residue likewise allowed.
  CreateActivated(mgr, 2, Side::kSell, 250);
  EXPECT_TRUE(mgr.CompleteWithResidue(2));
  EXPECT_EQ(Get(mgr, 2).state, ParentState::kCompletedWithResidue);
  EXPECT_EQ(Get(mgr, 2).residue_reason, ResidueReason::kPriceLimit);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

// ---------------------------------------------------------------------------
// Sell odd-lot final tail
// ---------------------------------------------------------------------------
TEST(ParentOrderManagerTest, SellOddLotFinalTailCompletes) {
  ParentOrderManager mgr;
  CreateActivated(mgr, 1, Side::kSell, 250, 100);

  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 250), 250);
  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 1'000), 250);
  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 100), 100);
  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 120), 100);

  ASSERT_TRUE(mgr.ReserveNewChild(1, 200));
  {
    const ParentOrder& o = Get(mgr, 1);
    EXPECT_EQ(o.remaining_qty, 50);
    EXPECT_EQ(o.pending_new_leaves, 200);
    EXPECT_TRUE(o.CheckInvariant());
  }
  ASSERT_TRUE(mgr.OnChildAck(1, 200));
  ASSERT_TRUE(mgr.OnChildFill(1, 200, ChildState::kLive));
  {
    const ParentOrder& o = Get(mgr, 1);
    EXPECT_EQ(o.state, ParentState::kActive);
    EXPECT_EQ(o.filled_qty, 200);
    EXPECT_EQ(o.remaining_qty, 50);
    EXPECT_EQ(o.ActiveLeaves(), 0);
    EXPECT_FALSE(mgr.HasBuyOddLotResidue(1));
    EXPECT_TRUE(o.CheckInvariant());
  }

  // Residual odd-lot tail is orderable and exactly sellable.
  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 50), 50);
  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 10), 50);
  ASSERT_TRUE(mgr.ReserveNewChild(1, 50));
  ASSERT_TRUE(mgr.OnChildAck(1, 50));
  ASSERT_TRUE(mgr.OnChildFill(1, 50, ChildState::kLive));
  {
    const ParentOrder& o = Get(mgr, 1);
    EXPECT_EQ(o.state, ParentState::kCompleted);
    EXPECT_EQ(o.filled_qty, 250);
    EXPECT_EQ(o.remaining_qty, 0);
    EXPECT_EQ(o.ActiveLeaves(), 0);
    EXPECT_TRUE(o.CheckInvariant());
  }
  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 50), 0);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

// ---------------------------------------------------------------------------
// Rollback semantics
// ---------------------------------------------------------------------------
TEST(ParentOrderManagerTest, RollbackNewChildSemantics) {
  ParentOrderManager mgr;
  CreateActivated(mgr, 1, Side::kBuy, 1'000);

  ASSERT_TRUE(mgr.ReserveNewChild(1, 400));
  ASSERT_TRUE(mgr.RollbackNewChild(1, 150));
  {
    const ParentOrder& o = Get(mgr, 1);
    EXPECT_EQ(o.pending_new_leaves, 250);
    EXPECT_EQ(o.remaining_qty, 750);
    EXPECT_EQ(o.live_leaves, 0);
    EXPECT_EQ(o.filled_qty, 0);
    EXPECT_TRUE(o.CheckInvariant());
  }

  const ParentOrder snapshot = Get(mgr, 1);
  EXPECT_FALSE(mgr.RollbackNewChild(1, 0));
  EXPECT_FALSE(mgr.RollbackNewChild(1, -50));
  EXPECT_FALSE(mgr.RollbackNewChild(1, 300));
  ExpectUnchanged(snapshot, mgr, 1);

  ASSERT_TRUE(mgr.RollbackNewChild(1, 250));
  {
    const ParentOrder& o = Get(mgr, 1);
    EXPECT_EQ(o.pending_new_leaves, 0);
    EXPECT_EQ(o.remaining_qty, 1'000);
    EXPECT_EQ(o.state, ParentState::kActive);
  }
  EXPECT_FALSE(mgr.RollbackNewChild(1, 1));

  // Sell rollback too.
  CreateActivated(mgr, 2, Side::kSell, 250);
  ASSERT_TRUE(mgr.ReserveNewChild(2, 250));
  ASSERT_TRUE(mgr.RollbackNewChild(2, 250));
  EXPECT_EQ(Get(mgr, 2).pending_new_leaves, 0);
  EXPECT_EQ(Get(mgr, 2).remaining_qty, 250);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

// ---------------------------------------------------------------------------
// Over-drain / invalid inputs never mutate state
// ---------------------------------------------------------------------------
TEST(ParentOrderManagerTest, OverDrainRejectedWithoutMutation) {
  ParentOrderManager mgr;
  CreateActivated(mgr, 1, Side::kBuy, 1'000);

  ASSERT_TRUE(mgr.ReserveNewChild(1, 500));
  const ParentOrder reserved = Get(mgr, 1);

  // Reserve failures.
  EXPECT_FALSE(mgr.ReserveNewChild(1, 0));
  EXPECT_FALSE(mgr.ReserveNewChild(1, -100));
  EXPECT_FALSE(mgr.ReserveNewChild(1, 501));
  EXPECT_FALSE(mgr.ReserveNewChild(1, 150));  // odd-lot buy
  ExpectUnchanged(reserved, mgr, 1);

  // Rollback failures.
  EXPECT_FALSE(mgr.RollbackNewChild(1, 0));
  EXPECT_FALSE(mgr.RollbackNewChild(1, -1));
  EXPECT_FALSE(mgr.RollbackNewChild(1, 501));
  ExpectUnchanged(reserved, mgr, 1);

  // Bucket-drain failures against pending_new.
  EXPECT_FALSE(mgr.OnChildAck(1, 0));
  EXPECT_FALSE(mgr.OnChildAck(1, -1));
  EXPECT_FALSE(mgr.OnChildAck(1, 501));
  EXPECT_FALSE(mgr.OnChildNewReject(1, 0));
  EXPECT_FALSE(mgr.OnChildNewReject(1, -1));
  EXPECT_FALSE(mgr.OnChildNewReject(1, 501));
  EXPECT_FALSE(mgr.OnChildCanceled(1, 501, ChildState::kPendingNew));
  EXPECT_FALSE(mgr.OnChildCanceled(1, 0, ChildState::kPendingNew));
  EXPECT_FALSE(mgr.OnChildFill(1, 501, ChildState::kPendingNew));
  EXPECT_FALSE(mgr.OnChildFill(1, 0, ChildState::kPendingNew));
  EXPECT_FALSE(mgr.OnChildFill(1, -1, ChildState::kPendingNew));
  ExpectUnchanged(reserved, mgr, 1);

  // Bucket-drain failures against live / pending_cancel.
  ASSERT_TRUE(mgr.OnChildAck(1, 500));
  ASSERT_TRUE(mgr.OnChildFill(1, 100, ChildState::kLive));
  ASSERT_TRUE(mgr.OnChildPendingCancel(1, 200));
  const ParentOrder split = Get(mgr, 1);
  ASSERT_EQ(split.live_leaves, 200);
  ASSERT_EQ(split.pending_cancel_leaves, 200);

  EXPECT_FALSE(mgr.OnChildPendingCancel(1, 201));
  EXPECT_FALSE(mgr.OnChildPendingCancel(1, 0));
  EXPECT_FALSE(mgr.OnChildPendingCancel(1, -1));
  EXPECT_FALSE(mgr.OnChildCancelReject(1, 201));
  EXPECT_FALSE(mgr.OnChildCancelReject(1, 0));
  EXPECT_FALSE(mgr.OnChildCancelReject(1, -1));
  EXPECT_FALSE(mgr.OnChildFill(1, 201, ChildState::kLive));
  EXPECT_FALSE(mgr.OnChildFill(1, 201, ChildState::kPendingCancel));
  EXPECT_FALSE(mgr.OnChildFill(1, 0, ChildState::kLive));
  EXPECT_FALSE(mgr.OnChildFill(1, -1, ChildState::kLive));
  EXPECT_FALSE(mgr.OnChildCanceled(1, 201, ChildState::kLive));
  EXPECT_FALSE(mgr.OnChildCanceled(1, 201, ChildState::kPendingCancel));
  EXPECT_FALSE(mgr.OnChildCanceled(1, 0, ChildState::kLive));
  EXPECT_FALSE(mgr.OnChildCanceled(1, -1, ChildState::kLive));

  // Invalid child states rejected.
  EXPECT_FALSE(mgr.OnChildCanceled(1, 100, ChildState::kFilled));
  EXPECT_FALSE(mgr.OnChildCanceled(1, 100, ChildState::kCancelled));
  EXPECT_FALSE(mgr.OnChildCanceled(1, 100, ChildState::kRejected));
  EXPECT_FALSE(mgr.OnChildFill(1, 100, ChildState::kFilled));
  EXPECT_FALSE(mgr.OnChildFill(1, 100, ChildState::kCancelled));
  EXPECT_FALSE(mgr.OnChildFill(1, 100, ChildState::kRejected));

  // Empty pending_new bucket cannot be drained.
  EXPECT_FALSE(mgr.OnChildAck(1, 1));
  EXPECT_FALSE(mgr.OnChildNewReject(1, 1));
  EXPECT_FALSE(mgr.RollbackNewChild(1, 1));

  ExpectUnchanged(split, mgr, 1);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

// ---------------------------------------------------------------------------
// Auto-finalize behavior
// ---------------------------------------------------------------------------
TEST(ParentOrderManagerTest, AutoFinalizeOnAccountingTransitions) {
  ParentOrderManager mgr;

  // Cancelling finishes when last active leaf is canceled.
  CreateActivated(mgr, 1, Side::kBuy, 1'000);
  PutLiveLeaves(mgr, 1, 600);
  ASSERT_TRUE(mgr.ReserveNewChild(1, 400));
  ASSERT_TRUE(mgr.BeginCancel(1));
  ASSERT_EQ(Get(mgr, 1).state, ParentState::kCancelling);
  ASSERT_TRUE(mgr.OnChildCanceled(1, 600, ChildState::kLive));
  ASSERT_EQ(Get(mgr, 1).state, ParentState::kCancelling);
  ASSERT_TRUE(mgr.OnChildNewReject(1, 400));
  {
    const ParentOrder& o = Get(mgr, 1);
    EXPECT_EQ(o.state, ParentState::kCancelled);
    EXPECT_EQ(o.remaining_qty, 1'000);
    EXPECT_EQ(o.ActiveLeaves(), 0);
    EXPECT_TRUE(o.CheckInvariant());
  }

  // Cancel reject returns pending_cancel leaves to live, keeping Cancelling.
  CreateActivated(mgr, 2, Side::kBuy, 1'000);
  PutLiveLeaves(mgr, 2, 600);
  ASSERT_TRUE(mgr.OnChildPendingCancel(2, 600));
  ASSERT_TRUE(mgr.BeginCancel(2));
  ASSERT_TRUE(mgr.OnChildCancelReject(2, 600));
  {
    const ParentOrder& o = Get(mgr, 2);
    EXPECT_EQ(o.state, ParentState::kCancelling);
    EXPECT_EQ(o.live_leaves, 600);
    EXPECT_EQ(o.pending_cancel_leaves, 0);
    EXPECT_EQ(o.remaining_qty, 400);
    EXPECT_TRUE(o.CheckInvariant());
  }
  ASSERT_TRUE(mgr.OnChildCanceled(2, 600, ChildState::kLive));
  EXPECT_EQ(Get(mgr, 2).state, ParentState::kCancelled);

  // Full fill while paused completes the parent.
  CreateActivated(mgr, 3, Side::kBuy, 1'000);
  PutLiveLeaves(mgr, 3, 1'000);
  ASSERT_TRUE(mgr.Pause(3));
  ASSERT_TRUE(mgr.OnChildFill(3, 1'000, ChildState::kLive));
  EXPECT_EQ(Get(mgr, 3).state, ParentState::kCompleted);

  // Fill while cancelling still completes if fully filled.
  CreateActivated(mgr, 4, Side::kBuy, 1'000);
  PutLiveLeaves(mgr, 4, 1'000);
  ASSERT_TRUE(mgr.BeginCancel(4));
  ASSERT_EQ(Get(mgr, 4).state, ParentState::kCancelling);
  ASSERT_TRUE(mgr.OnChildFill(4, 1'000, ChildState::kLive));
  EXPECT_EQ(Get(mgr, 4).state, ParentState::kCompleted);

  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

// ---------------------------------------------------------------------------
// Multi-step scenario
// ---------------------------------------------------------------------------
TEST(ParentOrderManagerTest, MultiStepScenarioMaintainsInvariants) {
  ParentOrderManager mgr;
  ASSERT_TRUE(mgr.CreateParent(MakeParams(1, Side::kBuy, 2'000, 100)));
  ASSERT_TRUE(mgr.Activate(1));
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  ASSERT_TRUE(mgr.ReserveNewChild(1, 800));
  EXPECT_TRUE(mgr.VerifyAllInvariants());
  ASSERT_TRUE(mgr.RollbackNewChild(1, 300));
  EXPECT_TRUE(mgr.VerifyAllInvariants());
  ASSERT_TRUE(mgr.OnChildAck(1, 500));
  EXPECT_TRUE(mgr.VerifyAllInvariants());
  ASSERT_TRUE(mgr.ReserveNewChild(1, 600));
  EXPECT_TRUE(mgr.VerifyAllInvariants());
  ASSERT_TRUE(mgr.OnChildAck(1, 600));
  EXPECT_TRUE(mgr.VerifyAllInvariants());
  ASSERT_TRUE(mgr.OnChildFill(1, 300, ChildState::kLive));
  EXPECT_TRUE(mgr.VerifyAllInvariants());
  ASSERT_TRUE(mgr.OnChildPendingCancel(1, 500));
  EXPECT_TRUE(mgr.VerifyAllInvariants());
  ASSERT_TRUE(mgr.OnChildCancelReject(1, 500));
  EXPECT_TRUE(mgr.VerifyAllInvariants());
  {
    const ParentOrder& o = Get(mgr, 1);
    EXPECT_EQ(o.filled_qty, 300);
    EXPECT_EQ(o.live_leaves, 800);
    EXPECT_EQ(o.pending_cancel_leaves, 0);
    EXPECT_EQ(o.remaining_qty, 900);
    EXPECT_EQ(o.state, ParentState::kActive);
    EXPECT_TRUE(o.CheckInvariant());
  }

  ASSERT_TRUE(mgr.OnChildPendingCancel(1, 400));
  EXPECT_TRUE(mgr.VerifyAllInvariants());
  ASSERT_TRUE(mgr.OnChildCanceled(1, 400, ChildState::kPendingCancel));
  EXPECT_TRUE(mgr.VerifyAllInvariants());
  ASSERT_TRUE(mgr.OnChildFill(1, 400, ChildState::kLive));
  EXPECT_TRUE(mgr.VerifyAllInvariants());
  {
    const ParentOrder& o = Get(mgr, 1);
    EXPECT_EQ(o.filled_qty, 700);
    EXPECT_EQ(o.remaining_qty, 1'300);
    EXPECT_EQ(o.ActiveLeaves(), 0);
    EXPECT_EQ(o.state, ParentState::kActive);
  }

  ASSERT_TRUE(mgr.ReserveNewChild(1, 1'000));
  EXPECT_TRUE(mgr.VerifyAllInvariants());
  ASSERT_TRUE(mgr.OnChildAck(1, 1'000));
  EXPECT_TRUE(mgr.VerifyAllInvariants());
  ASSERT_TRUE(mgr.OnChildFill(1, 250, ChildState::kLive));
  EXPECT_TRUE(mgr.VerifyAllInvariants());
  ASSERT_TRUE(mgr.OnChildPendingCancel(1, 750));
  EXPECT_TRUE(mgr.VerifyAllInvariants());
  ASSERT_TRUE(mgr.OnChildCanceled(1, 750, ChildState::kPendingCancel));
  EXPECT_TRUE(mgr.VerifyAllInvariants());
  {
    const ParentOrder& o = Get(mgr, 1);
    EXPECT_EQ(o.filled_qty, 950);
    EXPECT_EQ(o.remaining_qty, 1'050);
    EXPECT_EQ(o.ActiveLeaves(), 0);
    EXPECT_EQ(o.state, ParentState::kActive);
  }

  ASSERT_TRUE(mgr.ReserveNewChild(1, 1'000));
  EXPECT_TRUE(mgr.VerifyAllInvariants());
  ASSERT_TRUE(mgr.OnChildAck(1, 1'000));
  EXPECT_TRUE(mgr.VerifyAllInvariants());
  ASSERT_TRUE(mgr.OnChildFill(1, 1'000, ChildState::kLive));
  EXPECT_TRUE(mgr.VerifyAllInvariants());
  {
    const ParentOrder& o = Get(mgr, 1);
    EXPECT_EQ(o.state, ParentState::kCompletedWithResidue);
    EXPECT_EQ(o.residue_reason, ResidueReason::kBuyOddLot);
    EXPECT_EQ(o.filled_qty, 1'950);
    EXPECT_EQ(o.remaining_qty, 50);
    EXPECT_EQ(o.ActiveLeaves(), 0);
    EXPECT_TRUE(o.CheckInvariant());
  }

  // Independent parents are tracked separately.
  ASSERT_TRUE(mgr.CreateParent(MakeParams(2, Side::kSell, 250, 100)));
  ASSERT_TRUE(mgr.Activate(2));
  ASSERT_TRUE(mgr.ReserveNewChild(2, 250));
  EXPECT_EQ(mgr.Size(), 2U);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
  const ParentOrder& first = Get(mgr, 1);
  EXPECT_EQ(first.state, ParentState::kCompletedWithResidue);
  EXPECT_EQ(first.remaining_qty, 50);
  const ParentOrder& second = Get(mgr, 2);
  EXPECT_EQ(second.state, ParentState::kActive);
  EXPECT_EQ(second.pending_new_leaves, 250);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

TEST(ParentOrderManagerTest, LotSizeOneCompletesCleanly) {
  ParentOrderManager mgr;
  CreateActivated(mgr, 1, Side::kBuy, 5, 1);
  EXPECT_EQ(mgr.ComputeOrderableSlice(1, 5), 5);

  ASSERT_TRUE(mgr.ReserveNewChild(1, 3));
  ASSERT_TRUE(mgr.OnChildAck(1, 3));
  ASSERT_TRUE(mgr.OnChildFill(1, 3, ChildState::kLive));
  {
    const ParentOrder& o = Get(mgr, 1);
    EXPECT_EQ(o.state, ParentState::kActive);
    EXPECT_EQ(o.filled_qty, 3);
    EXPECT_EQ(o.remaining_qty, 2);
    EXPECT_TRUE(o.CheckInvariant());
  }

  ASSERT_TRUE(mgr.ReserveNewChild(1, 2));
  ASSERT_TRUE(mgr.OnChildAck(1, 2));
  ASSERT_TRUE(mgr.OnChildFill(1, 2, ChildState::kLive));
  {
    const ParentOrder& o = Get(mgr, 1);
    EXPECT_EQ(o.state, ParentState::kCompleted);
    EXPECT_EQ(o.residue_reason, ResidueReason::kNone);
    EXPECT_EQ(o.filled_qty, 5);
    EXPECT_EQ(o.remaining_qty, 0);
    EXPECT_EQ(o.ActiveLeaves(), 0);
    EXPECT_TRUE(o.CheckInvariant());
  }
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

TEST(ParentOrderManagerTest, CancellingBuyOddLotResidueBecomesCancelled) {
  ParentOrderManager mgr;
  CreateActivated(mgr, 1, Side::kBuy, 1'000, 100);

  ASSERT_TRUE(mgr.ReserveNewChild(1, 1'000));
  ASSERT_TRUE(mgr.OnChildAck(1, 1'000));
  ASSERT_TRUE(mgr.BeginCancel(1));
  ASSERT_EQ(Get(mgr, 1).state, ParentState::kCancelling);

  ASSERT_TRUE(mgr.OnChildFill(1, 950, ChildState::kLive));
  ASSERT_EQ(Get(mgr, 1).state, ParentState::kCancelling);
  ASSERT_TRUE(mgr.OnChildCanceled(1, 50, ChildState::kLive));
  {
    const ParentOrder& o = Get(mgr, 1);
    EXPECT_EQ(o.state, ParentState::kCancelled);
    EXPECT_NE(o.state, ParentState::kCompletedWithResidue);
    EXPECT_EQ(o.residue_reason, ResidueReason::kNone);
    EXPECT_EQ(o.filled_qty, 950);
    EXPECT_EQ(o.remaining_qty, 50);
    EXPECT_EQ(o.ActiveLeaves(), 0);
    EXPECT_TRUE(o.CheckInvariant());
  }
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

TEST(ParentOrderManagerTest, TryFinalizeBuyOddLotResidueRejectsCancelling) {
  ParentOrderManager mgr;
  CreateActivated(mgr, 1, Side::kBuy, 1'000, 100);

  ASSERT_TRUE(mgr.ReserveNewChild(1, 100));
  ASSERT_TRUE(mgr.OnChildAck(1, 100));
  ASSERT_TRUE(mgr.OnChildFill(1, 50, ChildState::kLive));
  ASSERT_TRUE(mgr.ReserveNewChild(1, 900));
  ASSERT_TRUE(mgr.BeginCancel(1));
  ASSERT_EQ(Get(mgr, 1).state, ParentState::kCancelling);
  ASSERT_TRUE(mgr.OnChildCanceled(1, 50, ChildState::kLive));
  {
    const ParentOrder& o = Get(mgr, 1);
    EXPECT_EQ(o.state, ParentState::kCancelling);
    EXPECT_EQ(o.remaining_qty, 50);
    EXPECT_GT(o.ActiveLeaves(), 0);
    EXPECT_TRUE(o.CheckInvariant());
  }

  const ParentOrder before = Get(mgr, 1);
  EXPECT_FALSE(mgr.TryFinalizeBuyOddLotResidue(1));
  ExpectUnchanged(before, mgr, 1);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

TEST(ParentOrderManagerTest, ActiveLeavesSumsMultipleBuckets) {
  ParentOrderManager mgr;
  CreateActivated(mgr, 1, Side::kBuy, 1'000, 100);

  ASSERT_TRUE(mgr.ReserveNewChild(1, 600));
  ASSERT_TRUE(mgr.OnChildAck(1, 400));
  ASSERT_TRUE(mgr.OnChildPendingCancel(1, 100));
  {
    const ParentOrder& o = Get(mgr, 1);
    EXPECT_EQ(o.pending_new_leaves, 200);
    EXPECT_EQ(o.live_leaves, 300);
    EXPECT_EQ(o.pending_cancel_leaves, 100);
    EXPECT_EQ(o.ActiveLeaves(), 600);
    EXPECT_TRUE(o.CheckInvariant());
  }
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

// ---------------------------------------------------------------------------
// Invariant checks and verification toggle
// ---------------------------------------------------------------------------
TEST(ParentOrderManagerTest, CheckInvariantAndVerifyAllDetection) {
  ParentOrder fresh{};
  EXPECT_TRUE(fresh.CheckInvariant());

  ParentOrder order{};
  order.total_qty = 100;
  order.remaining_qty = 100;
  EXPECT_TRUE(order.CheckInvariant());

  order.remaining_qty = 90;
  EXPECT_FALSE(order.CheckInvariant());

  order.remaining_qty = 100;
  order.filled_qty = 10;
  EXPECT_FALSE(order.CheckInvariant());

  order.filled_qty = 0;
  order.live_leaves = -1;
  order.remaining_qty = 101;
  EXPECT_FALSE(order.CheckInvariant());

  ParentOrder negative_total{};
  negative_total.total_qty = -100;
  negative_total.remaining_qty = -100;
  EXPECT_FALSE(negative_total.CheckInvariant());

  // Overflow-safe summation: 3 * INT64_MAX exceeds uint64 range.
  ParentOrder huge{};
  huge.total_qty = std::numeric_limits<Qty>::max();
  huge.filled_qty = std::numeric_limits<Qty>::max();
  huge.pending_new_leaves = std::numeric_limits<Qty>::max();
  huge.remaining_qty = 1;
  EXPECT_FALSE(huge.CheckInvariant());

  // VerifyAllInvariants accepts a populated manager with splits across buckets.
  ParentOrderManager mgr;
  ASSERT_TRUE(mgr.CreateParent(MakeParams(1, Side::kBuy, 1'000)));
  ASSERT_TRUE(mgr.Activate(1));
  ASSERT_TRUE(mgr.ReserveNewChild(1, 400));
  ASSERT_TRUE(mgr.OnChildAck(1, 300));
  ASSERT_TRUE(mgr.ReserveNewChild(1, 200));
  ASSERT_TRUE(mgr.OnChildPendingCancel(1, 100));
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  // Disabling verification still rejects invalid preconditions cleanly.
  ParentOrderManager unchecked(false);
  EXPECT_TRUE(unchecked.CreateParent(MakeParams(1, Side::kSell, 250, 100)));
  EXPECT_TRUE(unchecked.Activate(1));
  EXPECT_TRUE(unchecked.ReserveNewChild(1, 200));
  EXPECT_FALSE(unchecked.ReserveNewChild(1, 100));  // exceeds remaining 50
  EXPECT_TRUE(unchecked.VerifyAllInvariants());
  EXPECT_FALSE(unchecked.CreateParent(MakeParams(2, Side::kBuy, 150, 100)));
  EXPECT_EQ(unchecked.Size(), 1U);
}

}  // namespace
