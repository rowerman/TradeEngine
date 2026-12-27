#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <random>
#include <unordered_map>
#include <vector>

#include "gateway/protocol/md_wire.h"
#include "gateway/protocol/order_wire.h"
#include "mm/local_book_mirror.h"
#include "mm/multi_symbol_mm.h"
#include "mm/transport.h"
#include "trading_common/types.h"

namespace {

using namespace gateway::wire;
using trading::Price;
using trading::Qty;
using trading::Side;
using trading::SymbolId;

constexpr std::uint64_t kAccount = 42;
constexpr std::uint64_t kSession = 7;
constexpr SymbolId kSym = 1;
constexpr Price kTick = trading::kPriceTick;
constexpr Qty kBookQty = 100;
constexpr std::uint64_t kStepNs = 100'000'000ULL;

struct RestingOrder {
  SymbolId symbol{0}; Side side{Side::kBuy}; std::uint64_t request_id{0}; std::uint64_t order_id{0};
  Price price{0}; Qty qty{0}; Qty leaves{0};
};
struct Aggressive { Side side{Side::kBuy}; Price price{0}; Qty qty{0}; };
struct Event { bool is_reject{false}; ExecReportMessage exec{}; RejectMessage reject{}; };

ExecReportMessage MakeExec(ExecType type, Side side, SymbolId sym, std::uint64_t oid, std::uint64_t rid,
                           std::uint64_t ts, Price price, Qty qty, Qty exec_qty, Qty leaves,
                           std::uint64_t trade_id = 0) {
  return ExecReportMessage{
      .order_id = oid, .request_id = rid, .trade_id = trade_id, .timestamp_ns = ts, .account_id = kAccount,
      .price = price, .qty = qty, .exec_price = type == ExecType::kFill ? price : 0, .exec_qty = exec_qty,
      .leaves_qty = leaves, .symbol_id = sym, .side = side, .exec_type = type};
}

class SimExchange final : public mm::IStrategyTransport {
 public:
  void SetMaker(mm::MultiSymbolMarketMaker* m) { maker_ = m; }
  bool SendLogon(const LogonMessage&) override { return true; }
  bool SendHeartbeat(const HeartbeatMessage&) override { return true; }
  bool SendTestRequest(const TestRequestMessage&) override { return true; }
  bool SendResendRequest(const ResendRequestMessage&) override { return true; }
  std::size_t Poll(std::size_t) override { return 0; }
  bool IsConnected() const noexcept override { return true; }

  bool SendNewOrder(const NewOrderMessage& m) override {
    ++new_orders;
    if (m.price <= 0 || m.price % kTick != 0 || m.qty <= 0) ++invalid_orders;
    if (maker_ != nullptr && maker_->kill_switch().is_tripped()) ++orders_while_tripped;
    CheckInventoryInvariant(m.side == Side::kBuy ? m.qty : 0,
                            m.side == Side::kSell ? m.qty : 0);
    for (const auto& [id, r] : resting_) {
      (void)id;
      if (r.symbol == m.symbol_id && r.side != m.side &&
          (m.side == Side::kBuy ? m.price >= r.price : m.price <= r.price)) ++self_crosses;
    }
    const RestingOrder r{m.symbol_id, m.side, m.request_id, next_order_id_++, m.price, m.qty, m.qty};
    const std::uint64_t oid = r.order_id;
    resting_.emplace(oid, r);
    PushExec(MakeExec(ExecType::kAck, m.side, m.symbol_id, oid, m.request_id, m.timestamp_ns, m.price, m.qty, 0, m.qty));
    return true;
  }

  bool SendCancelOrder(const CancelOrderMessage& m) override {
    auto it = resting_.find(m.order_id);
    if (it == resting_.end()) {
      PushReject(RejectMessage{.request_id = m.request_id, .order_id = m.order_id,
                               .timestamp_ns = m.timestamp_ns, .symbol_id = m.symbol_id,
                               .cmd_type = trading::CmdType::kCancelOrder});
      ++unmatched_cancels;
      return true;
    }
    const RestingOrder r = it->second;
    ++cancel_attempts;
    if (reject_cancels && reject_every_nth_cancel > 0 &&
        cancel_attempts % reject_every_nth_cancel == 0) {
      PushReject(RejectMessage{
          .request_id = m.request_id, .order_id = m.order_id, .timestamp_ns = m.timestamp_ns,
          .price = r.price, .qty = r.qty, .symbol_id = r.symbol, .side = r.side,
          .cmd_type = trading::CmdType::kCancelOrder});
      ++cancel_rejects;
      return true;
    }
    resting_.erase(it);
    PushExec(MakeExec(ExecType::kCanceled, r.side, r.symbol, r.order_id, r.request_id, m.timestamp_ns, r.price, r.qty, 0, 0));
    ++cancels_acked;
    return true;
  }

  void AggressiveTrade(SymbolId sym, Side aggressor, Price trade_price, Qty qty,
                       std::uint64_t now_ns, std::uint64_t trade_id) {
    Qty remaining = qty;
    while (remaining > 0) {
      auto it = std::find_if(resting_.begin(), resting_.end(), [&](const auto& kv) {
        const RestingOrder& r = kv.second;
        if (r.symbol != sym || r.side == aggressor || r.leaves <= 0) return false;
        return aggressor == Side::kSell ? r.price >= trade_price : r.price <= trade_price;
      });
      if (it == resting_.end()) break;
      RestingOrder& r = it->second;
      const Qty fill = std::min(remaining, r.leaves);
      r.leaves -= fill;
      remaining -= fill;
      PushExec(MakeExec(ExecType::kFill, r.side, sym, r.order_id, r.request_id, now_ns, r.price, r.qty, fill, r.leaves, trade_id));
      ++fills;
      if (r.leaves == 0) resting_.erase(it);
    }
  }

  void Flush(mm::MultiSymbolMarketMaker& maker, std::uint64_t now_ns) {
    while (!events_.empty()) {
      const Event ev = events_.front();
      events_.pop_front();
      if (ev.is_reject) maker.OnReject(ev.reject, 0, now_ns);
      else maker.OnExecReport(ev.exec, 0, now_ns);
    }
  }

  std::size_t resting_count() const { return resting_.size(); }
  bool has_resting(std::uint64_t oid) const { return resting_.find(oid) != resting_.end(); }

  void SetMaxInv(Qty max_inv) { max_inv_ = max_inv; }

  void CheckInventoryInvariant(Qty pending_buy = 0, Qty pending_sell = 0) const {
    if (maker_ == nullptr || max_inv_ <= 0) return;
    const mm::QuoteManager* qm = maker_->quote_manager(kSym);
    if (qm == nullptr) return;
    Qty resting_buy = 0;
    Qty resting_sell = 0;
    for (const auto& [id, r] : resting_) {
      (void)id;
      if (r.symbol != kSym) continue;
      if (r.side == Side::kBuy) resting_buy += r.leaves;
      else resting_sell += r.leaves;
    }
    const auto& buy_slot = qm->slot(Side::kBuy);
    const auto& sell_slot = qm->slot(Side::kSell);
    const Qty pending_cancel_buy =
        buy_slot.state == mm::QuoteSlotState::kPendingCancel &&
                !has_resting(buy_slot.order_id)
            ? qm->non_terminal_qty(Side::kBuy) : 0;
    const Qty pending_cancel_sell =
        sell_slot.state == mm::QuoteSlotState::kPendingCancel &&
                !has_resting(sell_slot.order_id)
            ? qm->non_terminal_qty(Side::kSell) : 0;
    const Qty buy_pending = pending_cancel_buy + pending_buy;
    const Qty sell_pending = pending_cancel_sell + pending_sell;
    const Qty pos = qm->position();
    EXPECT_LE(pos + resting_buy + buy_pending, max_inv_)
        << "buy exposure pos=" << pos << " resting=" << resting_buy
        << " pending=" << buy_pending;
    EXPECT_LE(-pos + resting_sell + sell_pending, max_inv_)
        << "sell exposure pos=" << pos << " resting=" << resting_sell
        << " pending=" << sell_pending;
    EXPECT_EQ(resting_buy + pending_cancel_buy,
              qm->non_terminal_qty(Side::kBuy));
    EXPECT_EQ(resting_sell + pending_cancel_sell,
              qm->non_terminal_qty(Side::kSell));
  }

  std::size_t self_crosses{0}, invalid_orders{0}, new_orders{0};
  std::size_t orders_while_tripped{0}, cancels_acked{0}, cancel_rejects{0};
  std::size_t fills{0}, unmatched_cancels{0}, cancel_attempts{0};
  bool reject_cancels{false};
  std::uint64_t reject_every_nth_cancel{0};

 private:
  void PushExec(ExecReportMessage e) { Event ev{}; ev.exec = e; events_.push_back(ev); }
  void PushReject(RejectMessage r) { Event ev{}; ev.is_reject = true; ev.reject = r; events_.push_back(ev); }
  mm::MultiSymbolMarketMaker* maker_{nullptr};
  Qty max_inv_{0};
  std::unordered_map<std::uint64_t, RestingOrder> resting_;
  std::deque<Event> events_;
  std::uint64_t next_order_id_{1};
};

class SimHarness {
 public:
  SimHarness(mm::MultiSymbolConfig g, mm::SymbolConfig s) : maker(g, exchange) {
    exchange.SetMaxInv(s.pricer.max_abs_inventory);
    exchange.SetMaker(&maker); maker.AddSymbol(s);
  }

  void InitBook(Price bid, Price ask, std::uint64_t now_ns) {
    bid_ = bid; ask_ = ask;
    constexpr std::uint64_t kSnapId = 1;
    const std::vector<SnapshotLevelMessage> levels{
        SnapshotLevelMessage{now_ns, kSnapId, bid, kBookQty, kSym, 1, Side::kBuy},
        SnapshotLevelMessage{now_ns, kSnapId, ask, kBookQty, kSym, 1, Side::kSell}};
    const auto count = static_cast<std::uint32_t>(levels.size());
    maker.OnMarketData(MarketDataMessage{SnapshotBeginMessage{now_ns, kSnapId, feed_seq_, kSym, count}}, 0, now_ns);
    for (const auto& level : levels) maker.OnMarketData(MarketDataMessage{level}, 0, now_ns);
    maker.OnMarketData(MarketDataMessage{SnapshotEndMessage{now_ns, kSnapId, kSym, count,
                                                            mm::ComputeSnapshotLevelsCrc32(levels)}}, 0, now_ns);
  }

  void RunTick(Price bid, Price ask, std::uint64_t now_ns, Aggressive agg = {}) {
    if (agg.qty > 0) {
      const mm::QuoteManager* qm0 = maker.quote_manager(kSym);
      if (qm0 != nullptr &&
          (qm0->slot(Side::kBuy).state == mm::QuoteSlotState::kPendingCancel ||
           qm0->slot(Side::kSell).state == mm::QuoteSlotState::kPendingCancel)) {
        ++fills_while_pending_cancel;
      }
    }
    const Price old_bid = bid_, old_ask = ask_;
    bid_ = bid; ask_ = ask;
    SendDelta(Side::kBuy, old_bid, 0, now_ns); SendDelta(Side::kSell, old_ask, 0, now_ns);
    SendDelta(Side::kBuy, bid_, kBookQty, now_ns); SendDelta(Side::kSell, ask_, kBookQty, now_ns);
    if (agg.qty > 0) {
      maker.OnMarketData(MarketDataMessage{TradeMessage{now_ns, ++md_trade_id_, agg.price, agg.qty,
                                                        kSym, agg.side}}, ++feed_seq_, now_ns);
      exchange.AggressiveTrade(kSym, agg.side, agg.price, agg.qty, now_ns, ++agg_trade_id_);
      exchange.Flush(maker, now_ns);
    }
    const mm::QuoteManager* qm = maker.quote_manager(kSym);
    if (qm != nullptr) {
      const bool pending_new =
          qm->slot(Side::kBuy).state == mm::QuoteSlotState::kPendingNew ||
          qm->slot(Side::kSell).state == mm::QuoteSlotState::kPendingNew;
      const bool pending_cancel =
          qm->slot(Side::kBuy).state == mm::QuoteSlotState::kPendingCancel ||
          qm->slot(Side::kSell).state == mm::QuoteSlotState::kPendingCancel;
      if (pending_new) ++steps_while_pending_new;
      if (pending_cancel) ++steps_while_pending_cancel;
    }
    (void)maker.StepSymbol(kSym, now_ns);
    if (!defer_flush) {
      exchange.CheckInventoryInvariant();
      exchange.Flush(maker, now_ns);
    }
  }

  SimExchange exchange;
  mm::MultiSymbolMarketMaker maker;
  bool defer_flush{false};
  std::size_t steps_while_pending_new{0};
  std::size_t steps_while_pending_cancel{0};
  std::size_t fills_while_pending_cancel{0};

 private:
  void SendDelta(Side side, Price price, Qty qty, std::uint64_t now_ns) {
    maker.OnMarketData(MarketDataMessage{LevelDeltaMessage{now_ns, price, qty, kSym, qty > 0 ? 1U : 0U,
                                                           side, qty > 0 ? std::uint8_t{0} : kMarketDeleteFlag}},
                       ++feed_seq_, now_ns);
  }
  Price bid_{0}, ask_{0};
  std::uint64_t feed_seq_{0}, md_trade_id_{0}, agg_trade_id_{0};
};

mm::MultiSymbolConfig MakeGlobalConfig(double max_loss) {
  return mm::MultiSymbolConfig{
      .account_id = kAccount, .session_id = kSession,
      .kill_switch = mm::KillSwitchConfig{.max_loss = max_loss, .max_feed_stale_ns = 0,
          .max_consecutive_rejects = 0, .require_manual_reset = true},
      .require_fair_value_warmup = false};
}

mm::SymbolConfig MakeSymbolConfig(Qty max_inv, Qty soft, Qty base_qty) {
  return mm::SymbolConfig{
      .symbol_id = kSym,
      .pricer = mm::AsPricerConfig{.max_abs_inventory = max_inv, .base_quote_qty = base_qty,
          .soft_inventory_limit = soft, .min_quote_qty = 1, .tick_size = kTick},
      .throttler = mm::CancelThrottlerConfig{.tick_size = kTick}};
}

bool RiskFinite(const mm::MultiSymbolMarketMaker& maker) {
  const auto r = maker.global_risk();
  const auto p = maker.pnl_tracker(kSym)->snapshot();
  return std::isfinite(r.total_net_pnl) && std::isfinite(r.total_realized_pnl) &&
         std::isfinite(r.total_unrealized_pnl) && std::isfinite(r.total_fees) &&
         std::isfinite(r.total_gross_notional) && std::isfinite(p.avg_entry_price) &&
         std::isfinite(p.realized_pnl) && std::isfinite(p.unrealized_pnl) &&
         std::isfinite(p.net_pnl) && std::isfinite(p.spread_capture) && std::isfinite(p.mark_price);
}

bool SlotsConsistent(SimHarness& h) {
  const mm::QuoteManager* qm = h.maker.quote_manager(kSym);
  if (qm == nullptr) return false;
  std::size_t live = 0;
  for (const Side side : {Side::kBuy, Side::kSell}) {
    const auto& s = qm->slot(side);
    if (s.state == mm::QuoteSlotState::kPendingNew || s.state == mm::QuoteSlotState::kPendingCancel) return false;
    if (s.state == mm::QuoteSlotState::kLive) {
      if (!h.exchange.has_resting(s.order_id)) return false;
      ++live;
    }
  }
  return h.exchange.resting_count() == live;
}

bool BidPulledOrSpreadWidened(const SimHarness& h, Price base_spread, Qty max_inv) {
  const mm::QuoteManager* qm = h.maker.quote_manager(kSym);
  if (qm == nullptr) return false;
  const auto& bid = qm->slot(Side::kBuy); const auto& ask = qm->slot(Side::kSell);
  const bool both_live = bid.state == mm::QuoteSlotState::kLive &&
                         ask.state == mm::QuoteSlotState::kLive;
  if (both_live && ask.price - bid.price > base_spread) return true;
  const bool no_cross = h.exchange.self_crosses == 0;
  return bid.state == mm::QuoteSlotState::kIdle &&
         qm->position() < max_inv && no_cross;
}

Aggressive Agg(Side side, Price price, Qty qty) { return {side, price, qty}; }

void ExpectCleanExchange(const SimHarness& h) {
  EXPECT_EQ(h.exchange.self_crosses, 0U); EXPECT_EQ(h.exchange.invalid_orders, 0U);
  EXPECT_EQ(h.exchange.unmatched_cancels, 0U);
}

TEST(SimMmTest, NoiseFlowMeanReversionAndNoBreach) {
  constexpr Qty kMaxInv = 300;
  SimHarness h(MakeGlobalConfig(1'000'000.0), MakeSymbolConfig(kMaxInv, 220, 50));
  std::uint64_t now = kStepNs; Price bid = 100'000;
  h.InitBook(bid, bid + kTick, now);
  std::mt19937_64 rng(0xC0FFEEULL); std::normal_distribution<double> normal(0.0, 1.0);
  int dev = 0; Qty max_abs_pos = 0; bool finite = true;
  double sum_abs_pos = 0.0;
  for (int i = 0; i < 2000; ++i) {
    now += kStepNs;
    dev = std::clamp(static_cast<int>(std::llround(0.97 * dev + 0.8 * normal(rng))), -30, 30);
    bid = 100'000 + static_cast<Price>(dev) * kTick; const Price ask = bid + kTick;
    const bool buy = (rng() & 1ULL) != 0; const Qty qty = 20 + static_cast<Qty>(rng() % 100);
    h.RunTick(bid, ask, now, Agg(buy ? Side::kBuy : Side::kSell, buy ? ask + 3 * kTick : bid - 3 * kTick, qty));
    const Qty pos = h.maker.pnl_tracker(kSym)->position();
    const Qty abs_pos = pos >= 0 ? pos : -pos;
    max_abs_pos = std::max(max_abs_pos, abs_pos);
    sum_abs_pos += static_cast<double>(abs_pos);
    finite = finite && RiskFinite(h.maker);
  }
  const double mean_abs_pos = sum_abs_pos / 2000.0;
  ExpectCleanExchange(h);
  EXPECT_GT(h.exchange.new_orders, 0U); EXPECT_GT(h.exchange.fills, 0U);
  EXPECT_LE(max_abs_pos, kMaxInv);
  EXPECT_GT(max_abs_pos, 0);
  EXPECT_LT(mean_abs_pos, 0.7 * static_cast<double>(kMaxInv));
  EXPECT_EQ(h.maker.pnl_tracker(kSym)->position(), h.maker.quote_manager(kSym)->position());
  EXPECT_TRUE(finite);
}

TEST(SimMmTest, OneSidedTrendShockDefenseAndInventoryRegression) {
  constexpr Qty kMaxInv = 400;
  SimHarness h(MakeGlobalConfig(1'000'000.0), MakeSymbolConfig(kMaxInv, 300, 50));
  std::uint64_t now = kStepNs; Price bid = 100'000;
  h.InitBook(bid, bid + kTick, now);
  for (int i = 0; i < 20; ++i) { now += kStepNs; h.RunTick(bid, bid + kTick, now); }
  const mm::QuoteManager* qm_warm = h.maker.quote_manager(kSym);
  ASSERT_EQ(qm_warm->slot(Side::kBuy).state, mm::QuoteSlotState::kLive);
  ASSERT_EQ(qm_warm->slot(Side::kSell).state, mm::QuoteSlotState::kLive);
  const Price base_spread =
      qm_warm->slot(Side::kSell).price - qm_warm->slot(Side::kBuy).price;
  ASSERT_GT(base_spread, 0);
  Qty peak_pos = 0; bool defense = false;
  for (int i = 0; i < 40; ++i) {
    now += kStepNs; bid -= 2 * kTick; const Price ask = bid + kTick;
    h.RunTick(bid, ask, now, Agg(Side::kSell, bid - 2 * kTick, 800));
    peak_pos = std::max(peak_pos, h.maker.pnl_tracker(kSym)->position());
    defense = defense || BidPulledOrSpreadWidened(h, base_spread, kMaxInv);
  }
  ASSERT_GT(peak_pos, 0); ASSERT_TRUE(defense);
  const Price calm_bid = bid, calm_ask = calm_bid + kTick;
  for (int i = 0; i < 12; ++i) {
    now += kStepNs; h.RunTick(calm_bid, calm_ask, now, Agg(Side::kBuy, calm_ask + 5 * kTick, 5));
  }
  for (int i = 0; i < 20; ++i) { now += kStepNs; h.RunTick(calm_bid, calm_ask, now); }
  const Qty final_pos = h.maker.pnl_tracker(kSym)->position();
  const Qty half_peak = std::abs(peak_pos) / 2;
  const bool no_flip_past_half =
      peak_pos >= 0 ? final_pos >= -half_peak : final_pos <= half_peak;
  ExpectCleanExchange(h);
  EXPECT_LE(std::abs(peak_pos), kMaxInv); EXPECT_LE(std::abs(final_pos), kMaxInv);
  EXPECT_LT(std::abs(final_pos), std::abs(peak_pos));
  EXPECT_TRUE(std::abs(final_pos) <= half_peak || no_flip_past_half);
  EXPECT_TRUE(RiskFinite(h.maker));
}

TEST(SimMmTest, CancelRejectRaceNoCrossAndBoundedInventory) {
  constexpr Qty kMaxInv = 300;
  SimHarness h(MakeGlobalConfig(1'000'000.0), MakeSymbolConfig(kMaxInv, 200, 50));
  h.exchange.reject_cancels = true; h.exchange.reject_every_nth_cancel = 3;
  std::uint64_t now = kStepNs; Price bid = 100'000;
  h.InitBook(bid, bid + kTick, now);
  std::mt19937_64 rng(0x5EED1234ULL); std::normal_distribution<double> normal(0.0, 1.0);
  int dev = 0; Qty max_abs_pos = 0; bool consistent = true;
  for (int i = 0; i < 500; ++i) {
    now += kStepNs;
    dev = std::clamp(static_cast<int>(std::llround(0.8 * dev + 2.0 * normal(rng))), -20, 20);
    bid = 100'000 + static_cast<Price>(dev) * kTick; const Price ask = bid + kTick;
    const int phase = i % 13;
    h.defer_flush = (phase == 3 || phase == 8);
    const bool no_agg = (phase == 4);
    Aggressive a{};
    if (!no_agg) {
      const bool agg_buy = (rng() & 1ULL) != 0;
      const Qty qty = 30 + static_cast<Qty>(rng() % 90);
      a = Agg(agg_buy ? Side::kBuy : Side::kSell,
              agg_buy ? ask + 3 * kTick : bid - 3 * kTick, qty);
    }
    h.RunTick(bid, ask, now, a);
    const Qty pos = h.maker.pnl_tracker(kSym)->position();
    max_abs_pos = std::max(max_abs_pos, pos >= 0 ? pos : -pos);
    if (!h.defer_flush) consistent = consistent && SlotsConsistent(h);
  }
  h.defer_flush = false;
  h.exchange.Flush(h.maker, now);
  h.exchange.reject_cancels = false;
  for (int i = 0; i < 10; ++i) {
    now += kStepNs; (void)h.maker.CancelAllSymbols(now); h.exchange.Flush(h.maker, now);
  }
  const mm::QuoteManager* qm = h.maker.quote_manager(kSym);
  ExpectCleanExchange(h);
  EXPECT_GT(h.exchange.cancel_rejects, 0U); EXPECT_GT(h.exchange.cancels_acked, 0U);
  EXPECT_GT(h.exchange.fills, 0U); EXPECT_LE(max_abs_pos, kMaxInv);
  EXPECT_GT(h.steps_while_pending_cancel, 0U);
  EXPECT_GT(h.steps_while_pending_new, 0U);
  EXPECT_GT(h.fills_while_pending_cancel, 0U);
  EXPECT_TRUE(consistent);
  EXPECT_TRUE(SlotsConsistent(h));
  EXPECT_EQ(qm->slot(Side::kBuy).state, mm::QuoteSlotState::kIdle);
  EXPECT_EQ(qm->slot(Side::kSell).state, mm::QuoteSlotState::kIdle);
  EXPECT_EQ(h.exchange.resting_count(), 0U);
}

TEST(SimMmTest, KillSwitchMaxLossDuringAdverseTrend) {
  constexpr double kMaxLoss = 20.0;
  SimHarness h(MakeGlobalConfig(kMaxLoss), MakeSymbolConfig(1000, 800, 100));
  std::uint64_t now = kStepNs; Price bid = 100'000;
  h.InitBook(bid, bid + kTick, now);
  Qty peak_pos = 0; bool finite = true;
  for (int i = 0; i < 25; ++i) {
    now += kStepNs; h.RunTick(bid, bid + kTick, now, Agg(Side::kSell, bid - 2 * kTick, 100));
    peak_pos = std::max(peak_pos, h.maker.pnl_tracker(kSym)->position());
    finite = finite && RiskFinite(h.maker);
  }
  ASSERT_GT(peak_pos, 0); ASSERT_FALSE(h.maker.kill_switch().is_tripped());
  const std::size_t cancels_before_trip = h.exchange.cancels_acked;
  bool tripped = false;
  for (int i = 0; i < 50 && !tripped; ++i) {
    now += kStepNs; bid -= 3 * kTick;
    h.RunTick(bid, bid + kTick, now); finite = finite && RiskFinite(h.maker);
    tripped = h.maker.kill_switch().is_tripped();
  }
  ASSERT_TRUE(tripped);
  EXPECT_EQ(h.maker.kill_switch().reason(), mm::KillSwitchReason::kMaxLoss);
  EXPECT_GT(h.exchange.cancels_acked, cancels_before_trip);
  const std::size_t cancels_at_trip = h.exchange.cancels_acked;
  const std::size_t orders_at_trip = h.exchange.new_orders;
  for (int i = 0; i < 10; ++i) {
    now += kStepNs; bid -= 3 * kTick;
    h.RunTick(bid, bid + kTick, now); finite = finite && RiskFinite(h.maker);
  }
  const mm::QuoteManager* qm = h.maker.quote_manager(kSym);
  ExpectCleanExchange(h);
  EXPECT_EQ(h.exchange.orders_while_tripped, 0U); EXPECT_EQ(h.exchange.new_orders, orders_at_trip);
  EXPECT_GE(h.exchange.cancels_acked, cancels_at_trip);
  EXPECT_EQ(qm->slot(Side::kBuy).state, mm::QuoteSlotState::kIdle);
  EXPECT_EQ(qm->slot(Side::kSell).state, mm::QuoteSlotState::kIdle);
  EXPECT_EQ(h.exchange.resting_count(), 0U); EXPECT_TRUE(h.maker.global_risk().kill_switch_tripped);
  EXPECT_LE(h.maker.global_risk().total_net_pnl, -kMaxLoss); EXPECT_TRUE(finite);
}

}  // namespace
