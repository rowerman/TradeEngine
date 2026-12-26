#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <random>
#include <vector>

#include "algo/algo_engine.h"
#include "algo/executors/iceberg_executor.h"
#include "algo/executors/pov_executor.h"
#include "algo/executors/sniper_executor.h"
#include "algo/executors/twap_executor.h"
#include "algo/executors/vwap_executor.h"

namespace {

using namespace algo;

constexpr Price kPrice = 10'000;
constexpr Qty kLot = 100;
constexpr std::uint64_t kSeed = 0xF41F422026ULL;
constexpr int kEventsPerAlgo = 20'000;

struct MockSender : IOrderSender {
  bool fail_new{false}, fail_cancel{false};
  std::size_t new_failures{0}, cancel_failures{0}, cancel_calls{0};
  CancelChildRequest last_cancel_req{};
  bool SendNewOrder(const ChildOrderRequest&) override {
    if (!fail_new) return true;
    ++new_failures; return false;
  }
  bool SendCancelOrder(const CancelChildRequest& req) override {
    ++cancel_calls; last_cancel_req = req;
    if (!fail_cancel) return true;
    ++cancel_failures; return false;
  }
  bool IsConnected() const noexcept override { return true; }
};
struct MockMarketData : IMarketDataView {
  MarketSnapshot snapshot;
  Qty cum_market_volume{50'000}, self_volume{0}, own_fill_qty{0};
  std::size_t own_fill_calls{0};
  MockMarketData() {
    snapshot.best_bid = 10'000; snapshot.best_ask = 10'100;
    snapshot.bid_qty = snapshot.ask_qty = 2'000;
    snapshot.limit_up_price = 12'000; snapshot.limit_down_price = 8'000;
    snapshot.reference_price = 10'000; snapshot.valid = true;
  }
  bool GetSnapshot(SymbolId, MarketSnapshot& out) const noexcept override {
    out = snapshot; out.cum_market_volume = cum_market_volume;
    out.cum_other_volume = cum_market_volume > self_volume ? cum_market_volume - self_volume : 0;
    return true;
  }
  void RecordOwnFill(SymbolId, Qty qty) noexcept override {
    ++own_fill_calls; own_fill_qty += qty; self_volume += qty;
  }
};
struct MockClock : IClock {
  TimestampMs now_ms{1'000};
  TimestampMs NowMs() const noexcept override { return now_ms; }
};
enum class EventKind : std::uint8_t {
  kSubmitChild, kSendNewFail, kSendCancelFail, kAck, kFillPartial, kFillFull,
  kDupFill, kFillPendingNew, kFillPendingCancel, kFillAfterTerminal, kCanceled,
  kCanceledPendingNew, kCanceledAfterTerminal, kNewReject, kCancelRejectLeaves,
  kCancelRejectFilled, kCancelParentPendingNew, kCancelParentLive, kPause,
  kResume, kMarketUpdate, kTimerAdvance, kCount,
};
constexpr std::size_t kKindCount = static_cast<std::size_t>(EventKind::kCount);
constexpr unsigned kWeights[kKindCount] = {
    12, 4, 3, 10, 10, 8, 5, 4, 7, 3, 6, 3, 2, 3, 4, 3, 4, 4, 2, 2, 16, 4};

struct Counters {
  std::array<std::size_t, kKindCount> by_kind{};
  std::size_t parent_recreations{0}, buy_parents{0}, sell_parents{0};
  std::size_t deferred_cancels_fired{0};
};
bool IsParentTerminal(ParentState s) noexcept { return s == ParentState::kCompleted || s == ParentState::kCompletedWithResidue || s == ParentState::kCancelled || s == ParentState::kRejected; }
bool IsChildTerminal(ChildState s) noexcept { return s == ChildState::kFilled || s == ChildState::kCancelled || s == ChildState::kRejected; }
bool CanFill(const ChildOrderSnapshot& s) { return !IsChildTerminal(s.state) && s.leaves_qty > 0; }
bool CanPartial(const ChildOrderSnapshot& s) { return CanFill(s) && s.leaves_qty >= 2; }
bool IsPendingNew(const ChildOrderSnapshot& s) { return s.state == ChildState::kPendingNew; }
bool IsPendingCancel(const ChildOrderSnapshot& s) { return s.state == ChildState::kPendingCancel; }
bool IsTerminal(const ChildOrderSnapshot& s) { return IsChildTerminal(s.state); }
bool IsLive(const ChildOrderSnapshot& s) { return s.state == ChildState::kLive; }
bool IsFilled(const ChildOrderSnapshot& s) { return s.state == ChildState::kFilled; }
bool PendingNewFill(const ChildOrderSnapshot& s) { return IsPendingNew(s) && s.leaves_qty > 0; }
bool PendingCancelFill(const ChildOrderSnapshot& s) { return IsPendingCancel(s) && s.leaves_qty > 0; }
bool NewRejectable(const ChildOrderSnapshot& s) { return IsPendingNew(s) && s.filled_qty == 0 && s.leaves_qty > 0; }
bool PendingNewUnflagged(const ChildOrderSnapshot& s) { return IsPendingNew(s) && !s.cancel_pending_ack; }
bool ParentActive(ParentState s) { return s == ParentState::kActive; }
bool ParentPaused(ParentState s) { return s == ParentState::kPaused; }
bool ParentCancellable(ParentState s) { return ParentActive(s) || ParentPaused(s); }
bool ParentCanCancelChild(ParentState s) { return ParentCancellable(s) || s == ParentState::kCancelling; }
struct OrderIntent {
  Qty qty{0};
  Price price{kPrice};
  OrderType type{OrderType::kLimit};
};
OrderIntent LimitOrder(Qty qty) { return {qty, kPrice, OrderType::kLimit}; }
void RunAlgoFuzz(AlgoType algo, std::mt19937_64& rng, Counters& counters) {
  using E = EventKind;
  MockSender sender; MockMarketData market; MockClock clock;
  std::size_t timer_fired = 0;
  AlgoEngine engine(sender, market, clock);
  TwapConfig twap_cfg;
  twap_cfg.num_slices = 10; twap_cfg.time_jitter_ratio = 0.1; twap_cfg.qty_jitter_ratio = 0.1;
  twap_cfg.seed = 0x7A11ULL; twap_cfg.use_trading_calendar = false;
  VwapConfig vwap_cfg;
  vwap_cfg.num_slices = 8; vwap_cfg.max_catchup_participation = 0.25; vwap_cfg.use_trading_calendar = false;
  const PovConfig pov_cfg{0.2, 1'000, 100};
  const IcebergConfig iceberg_cfg{1'000, 0.2, 0, 0x1CEBULL};
  const SniperConfig sniper_cfg{100, 1'000, 100};

  std::optional<TwapPlan> twap_plan; std::optional<VwapPlan> vwap_plan;
  std::unique_ptr<IcebergExecutor> iceberg;
  std::vector<ChildOrderId> current_children; std::vector<ExecutionReport> applied_fills;
  ParentOrderId current_parent{0}, next_parent_id{1};
  OrderId next_exchange_id{10'000}; TradeId next_trade_id{1};
  std::size_t expected_own_fills{0}; Qty expected_own_qty{0};
  Qty finalized_parent_filled{0};
  const std::size_t buy_before = counters.buy_parents;
  const std::size_t sell_before = counters.sell_parents;
  const std::size_t recreations_before = counters.parent_recreations;
  auto bump = [&](E k) { ++counters.by_kind[static_cast<std::size_t>(k)]; };
  auto create_parent = [&]() -> bool {
    ParentSubmitRequest req;
    req.parent_id = next_parent_id; req.symbol_id = 600'000; req.account_id = 42;
    req.algo_type = algo; req.side = next_parent_id % 2 == 1 ? Side::kBuy : Side::kSell;
    req.total_qty = req.side == Side::kBuy ? 5'000 : 5'050;
    req.lot_size = kLot; req.tick_size = kPriceTick; req.participation_rate = 0.2;
    req.start_ts_ms = 0; req.end_ts_ms = 100'000;
    if (engine.SubmitParent(req).status != SubmitStatus::kAccepted) return false;
    current_parent = next_parent_id++;
    (req.side == Side::kBuy ? counters.buy_parents : counters.sell_parents) += 1;
    current_children.clear(); applied_fills.clear();
    twap_plan.reset(); vwap_plan.reset(); iceberg.reset();
    const ParentOrder* o = engine.FindParent(current_parent);
    if (o == nullptr) return false;
    ParentOrderParams p;
    p.parent_id = o->parent_id; p.symbol_id = o->symbol_id; p.account_id = o->account_id;
    p.algo_type = o->algo_type; p.side = o->side; p.total_qty = o->total_qty;
    p.lot_size = o->lot_size; p.limit_price = o->limit_price; p.tick_size = o->tick_size;
    p.start_ts_ms = o->start_ts_ms; p.end_ts_ms = o->end_ts_ms;
    if (algo == AlgoType::kTwap) { auto plan = TwapExecutor::BuildPlan(p, twap_cfg); if (!plan) return false; twap_plan = std::move(*plan); }
    else if (algo == AlgoType::kVwap) { auto plan = VwapExecutor::BuildPlan(p, vwap_cfg); if (!plan) return false; vwap_plan = std::move(*plan); }
    else if (algo == AlgoType::kIceberg) { iceberg = std::make_unique<IcebergExecutor>(iceberg_cfg); }
    return true;
  };
  ASSERT_TRUE(create_parent());
  auto snap_of = [&](ChildOrderId id) { return engine.ChildTracker().GetSnapshot(id); };
  auto pick_child = [&](auto pred) -> std::optional<ChildOrderSnapshot> {
    std::vector<ChildOrderSnapshot> m;
    for (ChildOrderId id : current_children) { auto s = snap_of(id); if (s && pred(*s)) m.push_back(*s); }
    if (m.empty()) return std::nullopt;
    return m[static_cast<std::size_t>(rng() % m.size())];
  };
  auto has_child = [&](auto pred) {
    for (ChildOrderId id : current_children) { auto s = snap_of(id); if (s && pred(*s)) return true; }
    return false;
  };
  auto parent_state = [&](auto pred) { const ParentOrder* p = engine.FindParent(current_parent); return p != nullptr && pred(p->state); };
  auto reconcile_parent = [&]() {
    const ParentOrder* parent = engine.FindParent(current_parent);
    EXPECT_NE(parent, nullptr);
    if (parent == nullptr) return;
    const auto snaps = engine.ChildTracker().ExportSnapshots(current_parent);
    Qty filled = 0, pending_new = 0, live = 0, pending_cancel = 0;
    for (const ChildOrderSnapshot& s : snaps) {
      filled += s.filled_qty;
      if (s.state == ChildState::kPendingNew) pending_new += s.leaves_qty;
      else if (s.state == ChildState::kLive) live += s.leaves_qty;
      else if (s.state == ChildState::kPendingCancel) pending_cancel += s.leaves_qty;
      if (!IsChildTerminal(s.state)) {
        EXPECT_EQ(s.orig_qty, s.filled_qty + s.leaves_qty);
        EXPECT_GT(s.leaves_qty, 0);
      } else if (s.state == ChildState::kFilled) {
        EXPECT_EQ(s.leaves_qty, 0);
        EXPECT_EQ(s.filled_qty, s.orig_qty);
      } else {
        EXPECT_EQ(s.leaves_qty, 0);
      }
    }
    EXPECT_EQ(filled, parent->filled_qty);
    EXPECT_EQ(pending_new, parent->pending_new_leaves);
    EXPECT_EQ(live, parent->live_leaves);
    EXPECT_EQ(pending_cancel, parent->pending_cancel_leaves);
  };
  auto compute_order = [&](const ParentOrder& parent) -> std::optional<OrderIntent> {
    if (algo == AlgoType::kTwap) {
      if (!twap_plan || twap_plan->slices.empty()) return std::nullopt;
      const auto& slices = twap_plan->slices;
      const std::size_t start = static_cast<std::size_t>(rng() % slices.size());
      for (std::size_t i = 0; i < slices.size(); ++i) {
        const TwapSlice& sl = slices[(start + i) % slices.size()];
        if (sl.target_qty <= 0) continue;
        Qty qty = sl.target_qty;
        if (parent.remaining_qty > 0 && qty > parent.remaining_qty) qty = parent.remaining_qty;
        if (parent.side == Side::kBuy) qty -= qty % parent.lot_size;
        if (qty > 0) return LimitOrder(qty);
      }
      return std::nullopt;
    }
    if (algo == AlgoType::kVwap) {
      if (!vwap_plan || vwap_plan->slices.empty()) return std::nullopt;
      const Qty vol = 400 + static_cast<Qty>(rng() % 8'000);
      const Qty qty = VwapExecutor::ComputeCatchupOrderQty(parent, *vwap_plan, vwap_plan->slices.back().fire_ts_ms, vol, vwap_cfg.max_catchup_participation, false);
      return qty > 0 ? std::optional<OrderIntent>(LimitOrder(qty)) : std::nullopt;
    }
    MarketSnapshot snap; market.GetSnapshot(parent.symbol_id, snap);
    if (algo == AlgoType::kPov) {
      const PovDecision d = PovExecutor::ComputeOrderQty(parent, snap, pov_cfg);
      return d.order_qty > 0 ? std::optional<OrderIntent>(LimitOrder(d.order_qty)) : std::nullopt;
    }
    if (algo == AlgoType::kIceberg) {
      if (!iceberg) return std::nullopt;
      const IcebergDecision d = iceberg->NextOrderQty(parent);
      return d.order_qty > 0 ? std::optional<OrderIntent>(LimitOrder(d.order_qty)) : std::nullopt;
    }
    const SniperDecision d = SniperExecutor::ComputeOrder(parent, snap, sniper_cfg);
    return d.order_qty > 0 ? std::optional<OrderIntent>(OrderIntent{d.order_qty, d.price, d.order_type}) : std::nullopt;
  };
  auto attempt_executor = [&](bool inject_fail) -> bool {
    const ParentOrder* p = engine.FindParent(current_parent);
    if (p == nullptr || p->state != ParentState::kActive) return false;
    const std::size_t rounds_before = iceberg ? iceberg->RoundsEmitted() : 0;
    auto intent = compute_order(*p);
    if (!intent || intent->qty <= 0) return false;
    const std::size_t children_before = engine.ChildTracker().Size();
    const Qty remaining_before = p->remaining_qty;
    const Qty pending_new_before = p->pending_new_leaves;
    sender.fail_new = inject_fail;
    const std::size_t fail_before = sender.new_failures;
    ChildOrderId id = 0;
    const bool ok = engine.SubmitChildOrder(current_parent, intent->qty, intent->price, intent->type, &id);
    const bool send_failed = sender.new_failures > fail_before;
    sender.fail_new = false;
    if (send_failed) {
      EXPECT_FALSE(ok);
      EXPECT_EQ(engine.ChildTracker().Size(), children_before);
      const ParentOrder* after = engine.FindParent(current_parent);
      EXPECT_NE(after, nullptr);
      if (after != nullptr) {
        EXPECT_EQ(after->remaining_qty, remaining_before);
        EXPECT_EQ(after->pending_new_leaves, pending_new_before);
      }
    }
    if (iceberg && !ok && send_failed) { iceberg->RollbackRound(); EXPECT_EQ(iceberg->RoundsEmitted(), rounds_before); }
    if (ok) {
      current_children.push_back(id);
      bump(E::kSubmitChild);
      return true;
    }
    if (inject_fail && send_failed) { bump(E::kSendNewFail); return true; }
    return false;
  };
  auto base_report = [&](const ChildOrderSnapshot& s, ReportKind kind) {
    return ExecutionReport{s.child_id, s.exchange_order_id, 0, kind, 0, 0, 0, clock.now_ms, 0};
  };
  auto send_report = [&](const ExecutionReport& r) {
    const ReportResult res = engine.OnOrderReport(r);
    if (r.kind == ReportKind::kFill && res.outcome == ReportOutcome::kApplied && r.exec_qty > 0) {
      ++expected_own_fills; expected_own_qty += r.exec_qty; applied_fills.push_back(r);
    }
    return res;
  };
  auto try_ack = [&]() -> bool {
    auto s = pick_child(IsPendingNew); if (!s) return false;
    const bool was_flagged = s->cancel_pending_ack;
    const std::size_t cancel_calls_before = sender.cancel_calls;
    auto r = base_report(*s, ReportKind::kAck);
    if (r.exchange_order_id == 0) r.exchange_order_id = next_exchange_id++;
    const ReportResult res = send_report(r);
    EXPECT_EQ(res.outcome, ReportOutcome::kApplied);
    if (was_flagged) {
      EXPECT_TRUE(res.should_send_deferred_cancel);
      EXPECT_EQ(res.deferred_cancel_req.child_id, s->child_id);
      EXPECT_EQ(res.deferred_cancel_req.exchange_order_id, r.exchange_order_id);
      EXPECT_EQ(sender.cancel_calls, cancel_calls_before + 1);
      EXPECT_EQ(sender.last_cancel_req.child_id, s->child_id);
      EXPECT_EQ(sender.last_cancel_req.exchange_order_id, r.exchange_order_id);
      ++counters.deferred_cancels_fired;
    } else {
      EXPECT_FALSE(res.should_send_deferred_cancel);
      EXPECT_EQ(sender.cancel_calls, cancel_calls_before);
    }
    bump(E::kAck); return true;
  };
  auto try_fill = [&](auto pred, E kind, bool partial, bool after) -> bool {
    auto s = pick_child(pred); if (!s) return false;
    const Qty leaves = s->leaves_qty;
    const Qty exec = after ? Qty{1} : (partial && leaves >= 2 ? 1 + static_cast<Qty>(rng() % static_cast<std::uint64_t>(leaves - 1)) : leaves);
    if (exec <= 0 || (!after && exec > leaves)) return false;
    auto r = base_report(*s, ReportKind::kFill);
    r.trade_id = next_trade_id++; r.exec_price = kPrice; r.exec_qty = exec; r.leaves_qty = after ? 0 : leaves - exec;
    const ReportResult res = send_report(r);
    EXPECT_EQ(res.outcome, after ? ReportOutcome::kReconcileMismatch : ReportOutcome::kApplied);
    bump(kind); return true;
  };
  auto try_dup_fill = [&]() -> bool {
    if (applied_fills.empty()) return false;
    const ReportResult res = send_report(applied_fills[static_cast<std::size_t>(rng() % applied_fills.size())]);
    EXPECT_EQ(res.outcome, ReportOutcome::kDuplicateIgnored);
    bump(E::kDupFill); return true;
  };
  auto try_canceled = [&](auto pred, E kind) -> bool {
    auto s = pick_child(pred); if (!s) return false;
    auto r = base_report(*s, ReportKind::kCanceled); r.leaves_qty = 0;
    send_report(r); bump(kind); return true;
  };
  auto try_new_reject = [&]() -> bool {
    auto s = pick_child(NewRejectable); if (!s) return false;
    auto r = base_report(*s, ReportKind::kNewReject); r.reject_reason = 1;
    const ReportResult res = send_report(r);
    EXPECT_EQ(res.outcome, ReportOutcome::kApplied);
    bump(E::kNewReject); return true;
  };
  auto try_cancel_reject = [&](auto pred, E kind) -> bool {
    auto s = pick_child(pred); if (!s) return false;
    auto r = base_report(*s, ReportKind::kCancelReject); r.leaves_qty = s->leaves_qty;
    const ReportResult res = send_report(r);
    const ChildState expected_state = kind == E::kCancelRejectLeaves ? ChildState::kLive : ChildState::kFilled;
    EXPECT_EQ(res.outcome, kind == E::kCancelRejectLeaves ? ReportOutcome::kApplied : ReportOutcome::kDuplicateIgnored);
    const auto after = snap_of(s->child_id);
    EXPECT_TRUE(after.has_value());
    if (after) { EXPECT_EQ(after->state, expected_state); }
    bump(kind); return true;
  };

  auto try_cancel_parent_deferred = [&]() -> bool {
    if (!parent_state(ParentCancellable) || !has_child(PendingNewUnflagged)) return false;
    auto target = pick_child(PendingNewUnflagged); if (!target) return false;
    const bool canceled = engine.CancelParent(current_parent);
    EXPECT_TRUE(canceled);
    if (!canceled) return false;
    const auto after = snap_of(target->child_id);
    EXPECT_TRUE(after.has_value());
    if (after) {
      EXPECT_EQ(after->state, ChildState::kPendingNew);
      EXPECT_TRUE(after->cancel_pending_ack);
    }
    bump(E::kCancelParentPendingNew); return true;
  };
  auto try_cancel_parent_live = [&]() -> bool {
    if (!parent_state(ParentCanCancelChild) || !has_child(IsLive)) return false;
    if (!engine.CancelParent(current_parent)) return false;
    bump(E::kCancelParentLive); return true;
  };
  auto try_send_cancel_fail = [&]() -> bool {
    if (!parent_state(ParentCanCancelChild) || !has_child(IsLive)) return false;
    sender.fail_cancel = true; const std::size_t before = sender.cancel_failures;
    const bool ok = engine.CancelParent(current_parent);
    sender.fail_cancel = false;
    if (!ok || sender.cancel_failures == before) return false;
    bump(E::kSendCancelFail); return true;
  };
  auto try_pause = [&]() -> bool {
    if (!parent_state(ParentActive) || !engine.PauseParent(current_parent)) return false;
    bump(E::kPause); return true;
  };
  auto try_resume = [&]() -> bool {
    if (!parent_state(ParentPaused) || !engine.ResumeParent(current_parent)) return false;
    bump(E::kResume); return true;
  };
  auto update_market = [&]() -> bool {
    const Price bid = 9'500 + static_cast<Price>(rng() % 11) * 100;
    market.snapshot.best_bid = bid; market.snapshot.best_ask = bid + 100;
    market.snapshot.bid_qty = 100 + static_cast<Qty>(rng() % 3'000);
    market.snapshot.ask_qty = 100 + static_cast<Qty>(rng() % 3'000);
    market.cum_market_volume += 100 + static_cast<Qty>(rng() % 5'000);
    market.snapshot.valid = true; bump(E::kMarketUpdate); return true;
  };
  auto advance_timer = [&]() -> bool {
    const TimestampMs delta = 1 + static_cast<TimestampMs>(rng() % 1'000);
    if ((rng() & 1U) == 0) {
      const TimestampMs delay = static_cast<TimestampMs>(rng() % static_cast<std::uint64_t>(delta + 1));
      engine.TimerWheel().ScheduleAfter(delay, [&timer_fired](TimerId) { ++timer_fired; });
    }
    clock.now_ms += delta; engine.OnTimerAdvanceTo(clock.now_ms);
    bump(E::kTimerAdvance); return true;
  };

  unsigned total_weight = 0;
  for (const unsigned w : kWeights) total_weight += w;
  for (int i = 0; i < kEventsPerAlgo; ++i) {
    unsigned pick = static_cast<unsigned>(rng() % total_weight); E kind = E::kMarketUpdate;
    for (std::size_t k = 0; k < kKindCount; ++k) { if (pick < kWeights[k]) { kind = static_cast<E>(k); break; } pick -= kWeights[k]; }
    bool did = false;
    switch (kind) {
      case E::kSubmitChild: did = attempt_executor(false); break;
      case E::kSendNewFail: did = attempt_executor(true); break;
      case E::kSendCancelFail: did = try_send_cancel_fail(); break;
      case E::kAck: did = try_ack(); break;
      case E::kFillPartial: did = try_fill(CanPartial, kind, true, false); break;
      case E::kFillFull: did = try_fill(CanFill, kind, false, false); break;
      case E::kDupFill: did = try_dup_fill(); break;
      case E::kFillPendingNew: did = try_fill(PendingNewFill, kind, true, false); break;
      case E::kFillPendingCancel: did = try_fill(PendingCancelFill, kind, true, false); break;
      case E::kFillAfterTerminal: did = try_fill(IsTerminal, kind, false, true); break;
      case E::kCanceled: did = try_canceled(CanFill, kind); break;
      case E::kCanceledPendingNew: did = try_canceled(IsPendingNew, kind); break;
      case E::kCanceledAfterTerminal: did = try_canceled(IsTerminal, kind); break;
      case E::kNewReject: did = try_new_reject(); break;
      case E::kCancelRejectLeaves: did = try_cancel_reject(IsPendingCancel, kind); break;
      case E::kCancelRejectFilled: did = try_cancel_reject(IsFilled, kind); break;
      case E::kCancelParentPendingNew: did = try_cancel_parent_deferred(); break;
      case E::kCancelParentLive: did = try_cancel_parent_live(); break;
      case E::kPause: did = try_pause(); break;
      case E::kResume: did = try_resume(); break;
      case E::kMarketUpdate: did = update_market(); break;
      case E::kTimerAdvance: did = advance_timer(); break;
      case E::kCount: break;
    }
    if (!did) update_market();
    ASSERT_TRUE(engine.VerifyAllInvariants());
    reconcile_parent();
    const ParentOrder* parent = engine.FindParent(current_parent);
    ASSERT_NE(parent, nullptr);
    ASSERT_EQ(finalized_parent_filled + parent->filled_qty, market.own_fill_qty);
    if (algo == AlgoType::kIceberg) { ASSERT_LE(parent->ActiveLeaves(), iceberg_cfg.display_qty); }
    ASSERT_EQ(market.own_fill_calls, expected_own_fills);
    ASSERT_EQ(market.own_fill_qty, expected_own_qty);
    const auto state = engine.GetParentState(current_parent); ASSERT_TRUE(state.has_value());
    if (IsParentTerminal(*state)) {
      finalized_parent_filled += parent->filled_qty;
      ASSERT_TRUE(create_parent());
      ++counters.parent_recreations;
      ASSERT_TRUE(engine.VerifyAllInvariants());
      reconcile_parent();
    }
  }
  ASSERT_GT(timer_fired, 0U);
  Qty summed_parent_filled = 0;
  for (ParentOrderId id = 1; id < next_parent_id; ++id) {
    const ParentOrder* p = engine.FindParent(id);
    EXPECT_NE(p, nullptr);
    if (p != nullptr) summed_parent_filled += p->filled_qty;
  }
  EXPECT_EQ(summed_parent_filled, market.own_fill_qty);
  EXPECT_GT(market.own_fill_calls, 0U);
  EXPECT_GT(counters.buy_parents - buy_before, 0U);
  EXPECT_GT(counters.sell_parents - sell_before, 0U);
  EXPECT_GT(counters.parent_recreations - recreations_before, 0U);
}

TEST(AlgoInvariantFuzz, HundredThousandMixedEventsPreserveInvariants) {
  Counters counters; std::mt19937_64 rng(kSeed);
  const AlgoType algos[] = {AlgoType::kTwap, AlgoType::kVwap, AlgoType::kPov, AlgoType::kIceberg, AlgoType::kSniperSweep};
  for (const AlgoType algo : algos) RunAlgoFuzz(algo, rng, counters);
  for (std::size_t i = 0; i < kKindCount; ++i) EXPECT_GT(counters.by_kind[i], 0U) << "event kind index " << i;
  EXPECT_GT(counters.deferred_cancels_fired, 0U);
  EXPECT_GT(counters.parent_recreations, 0U); EXPECT_GT(counters.buy_parents, 0U); EXPECT_GT(counters.sell_parents, 0U);
}

}  // namespace
