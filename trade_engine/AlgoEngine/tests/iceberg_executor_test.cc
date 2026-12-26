#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "algo/executors/iceberg_executor.h"
#include "algo/parent_order_manager.h"

namespace {

using algo::AlgoType;
using algo::ChildState;
using algo::IcebergConfig;
using algo::IcebergDecision;
using algo::IcebergExecutor;
using algo::ParentOrder;
using algo::ParentOrderId;
using algo::ParentOrderManager;
using algo::ParentOrderParams;
using algo::ParentState;
using algo::Qty;
using algo::Side;

// Builds a parent whose five buckets satisfy the conservation invariant:
// remaining_qty = total_qty - filled - pending_new/live/pending_cancel.
ParentOrder MakeParent(Side side, Qty total_qty, Qty lot_size, Qty filled = 0,
                       Qty pending_new = 0, Qty live = 0,
                       Qty pending_cancel = 0,
                       ParentState state = ParentState::kActive) {
  ParentOrder parent;
  parent.side = side;
  parent.total_qty = total_qty;
  parent.lot_size = lot_size;
  parent.state = state;
  parent.filled_qty = filled;
  parent.pending_new_leaves = pending_new;
  parent.live_leaves = live;
  parent.pending_cancel_leaves = pending_cancel;
  parent.remaining_qty =
      total_qty - filled - pending_new - live - pending_cancel;
  return parent;
}

IcebergConfig MakeConfig(Qty display_qty, double jitter = 0.0,
                         std::size_t max_rounds = 0, std::uint64_t seed = 0) {
  IcebergConfig config;
  config.display_qty = display_qty;
  config.display_jitter_ratio = jitter;
  config.max_replenish_rounds = max_rounds;
  config.seed = seed;
  return config;
}

ParentOrderParams MakeBuyParams(ParentOrderId id, Qty total_qty) {
  ParentOrderParams params;
  params.parent_id = id;
  params.side = Side::kBuy;
  params.total_qty = total_qty;
  params.lot_size = 100;
  params.algo_type = AlgoType::kIceberg;
  return params;
}

// Drives a buy parent from creation to completion through ParentOrderManager,
// asserting the exposure cap and five-bucket invariant at every step.
void RunBuyIceberg(IcebergExecutor& exec, Qty total_qty, Qty display_qty,
                   std::vector<Qty>* slices_out) {
  ASSERT_NE(slices_out, nullptr);
  slices_out->clear();

  ParentOrderManager mgr;
  ASSERT_TRUE(mgr.CreateParent(MakeBuyParams(1, total_qty)));
  ASSERT_TRUE(mgr.Activate(1));

  std::size_t guard = 0;
  while (true) {
    const ParentOrder* parent = mgr.Find(1);
    ASSERT_NE(parent, nullptr);
    EXPECT_TRUE(parent->CheckInvariant());
    EXPECT_TRUE(mgr.VerifyAllInvariants());
    EXPECT_LE(parent->ActiveLeaves(), display_qty);
    if (parent->state != ParentState::kActive) {
      break;
    }

    const IcebergDecision d = exec.NextOrderQty(*parent);
    ASSERT_GT(d.order_qty, 0);
    ASSERT_LE(d.order_qty, display_qty);
    ASSERT_GT(d.round_index, 0u);
    EXPECT_FALSE(d.round_limit_reached);
    slices_out->push_back(d.order_qty);

    ASSERT_TRUE(mgr.ReserveNewChild(1, d.order_qty));
    parent = mgr.Find(1);
    ASSERT_NE(parent, nullptr);
    EXPECT_LE(parent->ActiveLeaves(), display_qty);
    EXPECT_TRUE(mgr.VerifyAllInvariants());

    ASSERT_TRUE(mgr.OnChildAck(1, d.order_qty));
    parent = mgr.Find(1);
    ASSERT_NE(parent, nullptr);
    EXPECT_LE(parent->ActiveLeaves(), display_qty);
    EXPECT_TRUE(mgr.VerifyAllInvariants());

    // Partial fill then the rest of the child slice.
    const Qty partial = d.order_qty / 2;
    ASSERT_GT(partial, 0);
    ASSERT_TRUE(mgr.OnChildFill(1, partial, ChildState::kLive));
    parent = mgr.Find(1);
    ASSERT_NE(parent, nullptr);
    EXPECT_LE(parent->ActiveLeaves(), display_qty);
    EXPECT_TRUE(mgr.VerifyAllInvariants());

    ASSERT_TRUE(mgr.OnChildFill(1, d.order_qty - partial, ChildState::kLive));
    parent = mgr.Find(1);
    ASSERT_NE(parent, nullptr);
    EXPECT_LE(parent->ActiveLeaves(), display_qty);
    EXPECT_TRUE(mgr.VerifyAllInvariants());

    ASSERT_LT(++guard, 100000u);
  }

  const ParentOrder* done = mgr.Find(1);
  ASSERT_NE(done, nullptr);
  EXPECT_EQ(done->filled_qty, total_qty);
  EXPECT_EQ(done->state, ParentState::kCompleted);
  EXPECT_EQ(done->ActiveLeaves(), 0);
  EXPECT_TRUE(mgr.VerifyAllInvariants());
}

TEST(IcebergExecutorTest, CoreAcceptanceBuyHundredLotAtATime) {
  ParentOrderManager mgr;
  ASSERT_TRUE(mgr.CreateParent(MakeBuyParams(1, 10'000)));
  ASSERT_TRUE(mgr.Activate(1));

  IcebergExecutor exec(MakeConfig(500));

  std::size_t rounds = 0;
  while (true) {
    const ParentOrder* parent = mgr.Find(1);
    ASSERT_NE(parent, nullptr);
    EXPECT_LE(parent->ActiveLeaves(), 500);
    EXPECT_TRUE(mgr.VerifyAllInvariants());
    if (parent->state != ParentState::kActive) {
      break;
    }

    const std::size_t before = exec.RoundsEmitted();
    const IcebergDecision d = exec.NextOrderQty(*parent);
    ASSERT_EQ(d.order_qty, 500);
    EXPECT_EQ(d.round_index, before + 1);
    EXPECT_EQ(exec.RoundsEmitted(), before + 1);
    EXPECT_FALSE(d.round_limit_reached);
    EXPECT_LE(parent->ActiveLeaves() + d.order_qty, 500);

    ASSERT_TRUE(mgr.ReserveNewChild(1, d.order_qty));
    parent = mgr.Find(1);
    ASSERT_NE(parent, nullptr);
    EXPECT_LE(parent->ActiveLeaves(), 500);
    EXPECT_TRUE(mgr.VerifyAllInvariants());

    ASSERT_TRUE(mgr.OnChildAck(1, d.order_qty));
    parent = mgr.Find(1);
    ASSERT_NE(parent, nullptr);
    EXPECT_LE(parent->ActiveLeaves(), 500);
    EXPECT_TRUE(mgr.VerifyAllInvariants());

    // Partial fill of 200 then full fill of the remaining 300.
    ASSERT_TRUE(mgr.OnChildFill(1, 200, ChildState::kLive));
    parent = mgr.Find(1);
    ASSERT_NE(parent, nullptr);
    EXPECT_LE(parent->ActiveLeaves(), 500);
    EXPECT_TRUE(mgr.VerifyAllInvariants());

    ASSERT_TRUE(mgr.OnChildFill(1, 300, ChildState::kLive));
    parent = mgr.Find(1);
    ASSERT_NE(parent, nullptr);
    EXPECT_LE(parent->ActiveLeaves(), 500);
    EXPECT_TRUE(mgr.VerifyAllInvariants());

    ++rounds;
    ASSERT_LT(rounds, 100u);
  }

  EXPECT_EQ(rounds, 20u);
  EXPECT_EQ(exec.RoundsEmitted(), 20u);

  const ParentOrder* done = mgr.Find(1);
  ASSERT_NE(done, nullptr);
  EXPECT_EQ(done->filled_qty, 10'000);
  EXPECT_EQ(done->state, ParentState::kCompleted);
  EXPECT_EQ(done->ActiveLeaves(), 0);
  EXPECT_TRUE(mgr.VerifyAllInvariants());

  const IcebergDecision after = exec.NextOrderQty(*done);
  EXPECT_EQ(after.order_qty, 0);
  EXPECT_EQ(after.round_index, 0u);
  EXPECT_FALSE(after.round_limit_reached);
}

TEST(IcebergExecutorTest, JitteredDisplayNeverExceedsCapAndIsDeterministic) {
  const IcebergConfig config = MakeConfig(500, 0.4, 0, 424242);

  IcebergExecutor exec1(config);
  std::vector<Qty> slices1;
  RunBuyIceberg(exec1, 10'000, 500, &slices1);
  ASSERT_FALSE(slices1.empty());

  Qty sum = 0;
  bool any_smaller_than_display = false;
  for (const Qty qty : slices1) {
    EXPECT_GT(qty, 0);
    EXPECT_LE(qty, 500);
    if (qty < 500) {
      any_smaller_than_display = true;
    }
    sum += qty;
  }
  EXPECT_EQ(sum, 10'000);
  EXPECT_TRUE(any_smaller_than_display);

  // Same seed reproduces the exact slice sequence.
  IcebergExecutor exec2(config);
  std::vector<Qty> slices2;
  RunBuyIceberg(exec2, 10'000, 500, &slices2);
  EXPECT_EQ(slices1, slices2);

  // Reset re-seeds the RNG and reproduces the exact slice sequence.
  exec1.Reset();
  EXPECT_EQ(exec1.RoundsEmitted(), 0u);
  std::vector<Qty> slices_reset;
  RunBuyIceberg(exec1, 10'000, 500, &slices_reset);
  EXPECT_EQ(slices1, slices_reset);

  // A different seed produces a different slice sequence.
  IcebergConfig other = config;
  other.seed = 987654321;
  IcebergExecutor exec3(other);
  std::vector<Qty> slices3;
  RunBuyIceberg(exec3, 10'000, 500, &slices3);
  EXPECT_NE(slices1, slices3);
}

TEST(IcebergExecutorTest, MaxReplenishRoundsStopsEmission) {
  ParentOrderManager mgr;
  ASSERT_TRUE(mgr.CreateParent(MakeBuyParams(1, 10'000)));
  ASSERT_TRUE(mgr.Activate(1));

  IcebergExecutor exec(MakeConfig(500, 0.0, 3));
  for (std::size_t i = 0; i < 3; ++i) {
    const ParentOrder* parent = mgr.Find(1);
    ASSERT_NE(parent, nullptr);
    const IcebergDecision d = exec.NextOrderQty(*parent);
    EXPECT_EQ(d.order_qty, 500);
    EXPECT_EQ(d.round_index, i + 1);
    EXPECT_FALSE(d.round_limit_reached);
    ASSERT_TRUE(mgr.ReserveNewChild(1, d.order_qty));
    ASSERT_TRUE(mgr.OnChildAck(1, d.order_qty));
    ASSERT_TRUE(mgr.OnChildFill(1, d.order_qty, ChildState::kLive));
  }

  EXPECT_EQ(exec.RoundsEmitted(), 3u);
  const ParentOrder* parent = mgr.Find(1);
  ASSERT_NE(parent, nullptr);
  EXPECT_EQ(parent->state, ParentState::kActive);
  EXPECT_EQ(parent->filled_qty, 1500);
  EXPECT_TRUE(parent->CheckInvariant());

  const IcebergDecision capped = exec.NextOrderQty(*parent);
  EXPECT_EQ(capped.order_qty, 0);
  EXPECT_EQ(capped.round_index, 0u);
  EXPECT_TRUE(capped.round_limit_reached);
  EXPECT_EQ(exec.RoundsEmitted(), 3u);
}

TEST(IcebergExecutorTest, RollbackRoundAfterFailedSend) {
  IcebergExecutor exec(MakeConfig(500, 0.0, 2));
  const ParentOrder parent = MakeParent(Side::kBuy, 10'000, 100);

  // Rollback on a fresh executor is a no-op.
  exec.RollbackRound();
  EXPECT_EQ(exec.RoundsEmitted(), 0u);

  // First emit's SendNewOrder fails -> round must be returned.
  IcebergDecision d = exec.NextOrderQty(parent);
  ASSERT_EQ(d.order_qty, 500);
  ASSERT_EQ(d.round_index, 1u);
  ASSERT_EQ(exec.RoundsEmitted(), 1u);
  exec.RollbackRound();
  EXPECT_EQ(exec.RoundsEmitted(), 0u);

  // Retry emits the same round number again.
  d = exec.NextOrderQty(parent);
  EXPECT_EQ(d.order_qty, 500);
  EXPECT_EQ(d.round_index, 1u);
  EXPECT_EQ(exec.RoundsEmitted(), 1u);

  // Second round consumes the cap.
  d = exec.NextOrderQty(parent);
  EXPECT_EQ(d.order_qty, 500);
  EXPECT_EQ(d.round_index, 2u);
  EXPECT_EQ(exec.RoundsEmitted(), 2u);

  d = exec.NextOrderQty(parent);
  EXPECT_EQ(d.order_qty, 0);
  EXPECT_EQ(d.round_index, 0u);
  EXPECT_TRUE(d.round_limit_reached);

  // Rolling back from the cap lets one more emission through.
  exec.RollbackRound();
  EXPECT_EQ(exec.RoundsEmitted(), 1u);
  d = exec.NextOrderQty(parent);
  EXPECT_EQ(d.order_qty, 500);
  EXPECT_EQ(d.round_index, 2u);
  EXPECT_FALSE(d.round_limit_reached);
  EXPECT_EQ(exec.RoundsEmitted(), 2u);
}

TEST(IcebergExecutorTest, BuyOddLotIsNeverEmitted) {
  IcebergExecutor exec(MakeConfig(500));

  // Remaining 50 < lot 100: buy odd lot must never be emitted.
  const ParentOrder buy_tail = MakeParent(Side::kBuy, 300, 100, 250);
  ASSERT_EQ(buy_tail.remaining_qty, 50);
  const IcebergDecision tail = exec.NextOrderQty(buy_tail);
  EXPECT_EQ(tail.order_qty, 0);
  EXPECT_EQ(tail.round_index, 0u);
  EXPECT_FALSE(tail.round_limit_reached);
  EXPECT_EQ(exec.RoundsEmitted(), 0u);

  // Display below one lot yields nothing.
  IcebergExecutor small(MakeConfig(50));
  const ParentOrder fresh = MakeParent(Side::kBuy, 10'000, 100);
  EXPECT_EQ(small.NextOrderQty(fresh).order_qty, 0);
  EXPECT_EQ(small.RoundsEmitted(), 0u);

  // Display 250 aligns down to 200.
  IcebergExecutor mid(MakeConfig(250));
  EXPECT_EQ(mid.NextOrderQty(fresh).order_qty, 200);

  // Remaining 150 >= lot 100 aligns down to 100.
  const ParentOrder buy_rem = MakeParent(Side::kBuy, 350, 100, 200);
  ASSERT_EQ(buy_rem.remaining_qty, 150);
  EXPECT_EQ(exec.NextOrderQty(buy_rem).order_qty, 100);
}

TEST(IcebergExecutorTest, SellOddLotFinalTailAllowedIffCapCoversIt) {
  // Sell remaining 50 < lot 100; display cap 500 covers it.
  IcebergExecutor exec(MakeConfig(500));
  const ParentOrder tail = MakeParent(Side::kSell, 250, 100, 200);
  ASSERT_EQ(tail.remaining_qty, 50);
  const IcebergDecision d = exec.NextOrderQty(tail);
  EXPECT_EQ(d.order_qty, 50);
  EXPECT_EQ(d.round_index, 1u);

  // Cap insufficient: live leaves 460 -> remaining_cap 40 < remaining 50.
  IcebergExecutor exec_capped(MakeConfig(500));
  const ParentOrder capped =
      MakeParent(Side::kSell, 710, 100, 200, 0, 460, 0);
  ASSERT_EQ(capped.remaining_qty, 50);
  ASSERT_TRUE(capped.CheckInvariant());
  const IcebergDecision dc = exec_capped.NextOrderQty(capped);
  EXPECT_EQ(dc.order_qty, 0);
  EXPECT_EQ(dc.round_index, 0u);
  EXPECT_EQ(exec_capped.RoundsEmitted(), 0u);

  // Exact cap: live leaves 450 -> remaining_cap 50 >= remaining 50.
  IcebergExecutor exec_exact(MakeConfig(500));
  const ParentOrder exact = MakeParent(Side::kSell, 700, 100, 200, 0, 450, 0);
  ASSERT_EQ(exact.remaining_qty, 50);
  ASSERT_TRUE(exact.CheckInvariant());
  EXPECT_EQ(exec_exact.NextOrderQty(exact).order_qty, 50);

  // Sell remaining >= lot floors down to a lot multiple.
  IcebergExecutor exec_normal(MakeConfig(550));
  const ParentOrder normal = MakeParent(Side::kSell, 1000, 100);
  EXPECT_EQ(exec_normal.NextOrderQty(normal).order_qty, 500);
}

TEST(IcebergExecutorTest, ValidateConfigRejectsInvalidInputs) {
  auto expect_invalid = [](const IcebergConfig& config) {
    std::string error = "sentinel";
    EXPECT_FALSE(IcebergExecutor::ValidateConfig(config, &error));
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error, "sentinel");
    EXPECT_FALSE(IcebergExecutor::ValidateConfig(config));
  };

  expect_invalid(MakeConfig(0));
  expect_invalid(MakeConfig(-100));
  expect_invalid(MakeConfig(500, -0.01));
  expect_invalid(MakeConfig(500, 1.0));
  expect_invalid(MakeConfig(500, 1.5));
  expect_invalid(MakeConfig(500, std::numeric_limits<double>::quiet_NaN()));
  expect_invalid(MakeConfig(500, std::numeric_limits<double>::infinity()));
  expect_invalid(
      MakeConfig(500, -std::numeric_limits<double>::infinity()));

  std::string error = "sentinel";
  EXPECT_TRUE(
      IcebergExecutor::ValidateConfig(MakeConfig(500, 0.0, 0, 7), &error));
  EXPECT_TRUE(error.empty());
  EXPECT_TRUE(IcebergExecutor::ValidateConfig(MakeConfig(1, 0.999, 5, 42)));
}

TEST(IcebergExecutorTest, InvalidConfigAndParentReturnZero) {
  const ParentOrder active = MakeParent(Side::kBuy, 10'000, 100);

  const IcebergConfig bad_configs[] = {
      MakeConfig(0),
      MakeConfig(-1),
      MakeConfig(500, -0.1),
      MakeConfig(500, 1.0),
      MakeConfig(500, std::numeric_limits<double>::quiet_NaN()),
      MakeConfig(500, std::numeric_limits<double>::infinity()),
  };
  for (const IcebergConfig& bad : bad_configs) {
    IcebergExecutor exec(bad);
    const IcebergDecision d = exec.NextOrderQty(active);
    EXPECT_EQ(d.order_qty, 0);
    EXPECT_EQ(d.round_index, 0u);
    EXPECT_FALSE(d.round_limit_reached);
    EXPECT_EQ(exec.RoundsEmitted(), 0u);
  }

  IcebergExecutor exec(MakeConfig(500));
  for (const ParentState state :
       {ParentState::kPending, ParentState::kPaused, ParentState::kCancelling,
        ParentState::kCompleted, ParentState::kCompletedWithResidue,
        ParentState::kCancelled, ParentState::kRejected}) {
    const ParentOrder p = MakeParent(Side::kBuy, 10'000, 100, 0, 0, 0, 0, state);
    const IcebergDecision d = exec.NextOrderQty(p);
    EXPECT_EQ(d.order_qty, 0);
    EXPECT_EQ(d.round_index, 0u);
    EXPECT_FALSE(d.round_limit_reached);
  }

  ParentOrder broken = MakeParent(Side::kBuy, 10'000, 100);
  broken.remaining_qty = 9000;
  EXPECT_EQ(exec.NextOrderQty(broken).order_qty, 0);

  const ParentOrder no_remaining = MakeParent(Side::kBuy, 1000, 100, 1000);
  ASSERT_EQ(no_remaining.remaining_qty, 0);
  EXPECT_EQ(exec.NextOrderQty(no_remaining).order_qty, 0);

  const ParentOrder zero_lot = MakeParent(Side::kBuy, 1000, 0);
  EXPECT_EQ(exec.NextOrderQty(zero_lot).order_qty, 0);
  EXPECT_EQ(exec.RoundsEmitted(), 0u);
}

TEST(IcebergExecutorTest, ActiveLeavesAtOrAboveDisplayQtyWait) {
  const IcebergConfig config = MakeConfig(500);

  // Live leaves equal the display cap.
  {
    IcebergExecutor exec(config);
    const ParentOrder p = MakeParent(Side::kBuy, 10'000, 100, 0, 0, 500, 0);
    const IcebergDecision d = exec.NextOrderQty(p);
    EXPECT_EQ(d.order_qty, 0);
    EXPECT_EQ(d.round_index, 0u);
    EXPECT_FALSE(d.round_limit_reached);
    EXPECT_EQ(exec.RoundsEmitted(), 0u);
  }
  // Live leaves above the display cap.
  {
    IcebergExecutor exec(config);
    const ParentOrder p = MakeParent(Side::kBuy, 10'000, 100, 0, 0, 600, 0);
    EXPECT_EQ(exec.NextOrderQty(p).order_qty, 0);
  }
  // Pending-new leaves fill the display cap.
  {
    IcebergExecutor exec(config);
    const ParentOrder p = MakeParent(Side::kBuy, 10'000, 100, 0, 500, 0, 0);
    EXPECT_EQ(exec.NextOrderQty(p).order_qty, 0);
  }
  // Pending-cancel leaves fill the display cap.
  {
    IcebergExecutor exec(config);
    const ParentOrder p = MakeParent(Side::kBuy, 10'000, 100, 0, 0, 0, 500);
    EXPECT_EQ(exec.NextOrderQty(p).order_qty, 0);
  }
  // Combined buckets meet the display cap.
  {
    IcebergExecutor exec(config);
    const ParentOrder p = MakeParent(Side::kBuy, 10'000, 100, 0, 200, 200, 100);
    EXPECT_EQ(exec.NextOrderQty(p).order_qty, 0);
  }
  // Partial room: live 400 leaves 100 of cap -> emit 100.
  {
    IcebergExecutor exec(config);
    const ParentOrder p = MakeParent(Side::kBuy, 10'000, 100, 0, 0, 400, 0);
    const IcebergDecision d = exec.NextOrderQty(p);
    EXPECT_EQ(d.order_qty, 100);
    EXPECT_EQ(d.round_index, 1u);
  }
  // Room below one lot: live 450 leaves 50 -> cannot emit a buy lot.
  {
    IcebergExecutor exec(config);
    const ParentOrder p = MakeParent(Side::kBuy, 10'000, 100, 0, 0, 450, 0);
    EXPECT_EQ(exec.NextOrderQty(p).order_qty, 0);
    EXPECT_EQ(exec.RoundsEmitted(), 0u);
  }
}

}  // namespace
