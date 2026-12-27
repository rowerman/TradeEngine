#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <iomanip>
#include <iostream>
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

using gateway::wire::CancelOrderMessage;
using gateway::wire::ExecReportMessage;
using gateway::wire::ExecType;
using gateway::wire::HeartbeatMessage;
using gateway::wire::LevelDeltaMessage;
using gateway::wire::LogonMessage;
using gateway::wire::MarketDataMessage;
using gateway::wire::NewOrderMessage;
using gateway::wire::RejectMessage;
using gateway::wire::ResendRequestMessage;
using gateway::wire::SnapshotBeginMessage;
using gateway::wire::SnapshotEndMessage;
using gateway::wire::SnapshotLevelMessage;
using gateway::wire::TestRequestMessage;
using gateway::wire::TradeMessage;
using trading::Price;
using trading::Qty;
using trading::Side;
using trading::SymbolId;

constexpr std::uint64_t kAccount = 42;
constexpr std::uint64_t kSession = 7;
constexpr SymbolId kSym = 1;
constexpr Price kTick = trading::kPriceTick;
constexpr Price kBaseBid = 100'000;  // 10.00 yuan
constexpr Qty kBookQty = 100;
constexpr std::uint64_t kStepNs = 10'000'000ULL;
constexpr int kTicks = 5000;
constexpr std::uint64_t kSeed = 0x5EED1234ULL;
constexpr Qty kMaxInv = 300;
constexpr Qty kSoftInv = 220;
constexpr Qty kBaseQty = 50;

struct RestingOrder {
  SymbolId symbol{0};
  Side side{Side::kBuy};
  std::uint64_t request_id{0};
  std::uint64_t order_id{0};
  Price price{0};
  Qty qty{0};
  Qty leaves{0};
};

struct Aggressive {
  Side side{Side::kBuy};
  Price price{0};
  Qty qty{0};
};

struct Event {
  bool is_reject{false};
  ExecReportMessage exec{};
  RejectMessage reject{};
};

class MatchingStub final : public mm::IStrategyTransport {
 public:
  bool SendLogon(const LogonMessage&) override { return true; }
  bool SendHeartbeat(const HeartbeatMessage&) override { return true; }
  bool SendTestRequest(const TestRequestMessage&) override { return true; }
  bool SendResendRequest(const ResendRequestMessage&) override { return true; }
  std::size_t Poll(std::size_t) override { return 0; }
  bool IsConnected() const noexcept override { return true; }

  bool SendNewOrder(const NewOrderMessage& message) override {
    ++new_orders;
    if (message.price <= 0 || message.price % kTick != 0 || message.qty <= 0) {
      ++invalid_orders;
    }
    for (const auto& [id, resting] : resting_) {
      (void)id;
      if (resting.symbol != message.symbol_id || resting.side == message.side) {
        continue;
      }
      const bool crosses =
          message.side == Side::kBuy ? message.price >= resting.price
                                     : message.price <= resting.price;
      if (crosses) {
        ++self_crosses;
      }
    }
    const RestingOrder order{message.symbol_id, message.side,
                             message.request_id, next_order_id_++,
                             message.price, message.qty, message.qty};
    const std::uint64_t order_id = order.order_id;
    resting_.emplace(order_id, order);
    ExecReportMessage ack{};
    ack.order_id = order_id;
    ack.request_id = message.request_id;
    ack.timestamp_ns = message.timestamp_ns;
    ack.account_id = message.account_id;
    ack.price = message.price;
    ack.qty = message.qty;
    ack.leaves_qty = message.qty;
    ack.symbol_id = message.symbol_id;
    ack.side = message.side;
    ack.order_type = message.order_type;
    ack.exec_type = ExecType::kAck;
    PushExec(ack);
    return true;
  }

  bool SendCancelOrder(const CancelOrderMessage& message) override {
    const auto it = resting_.find(message.order_id);
    if (it == resting_.end()) {
      RejectMessage reject{};
      reject.request_id = message.request_id;
      reject.order_id = message.order_id;
      reject.timestamp_ns = message.timestamp_ns;
      reject.symbol_id = message.symbol_id;
      reject.cmd_type = trading::CmdType::kCancelOrder;
      PushReject(reject);
      ++unmatched_cancels;
      return true;
    }
    const RestingOrder order = it->second;
    resting_.erase(it);
    ExecReportMessage canceled{};
    canceled.order_id = order.order_id;
    canceled.request_id = message.request_id;
    canceled.timestamp_ns = message.timestamp_ns;
    canceled.account_id = kAccount;
    canceled.price = order.price;
    canceled.qty = order.qty;
    canceled.leaves_qty = 0;
    canceled.symbol_id = order.symbol;
    canceled.side = order.side;
    canceled.exec_type = ExecType::kCanceled;
    PushExec(canceled);
    return true;
  }

  void AggressiveTrade(SymbolId symbol, Side aggressor, Price trade_price,
                       Qty qty, std::uint64_t now_ns, std::uint64_t trade_id) {
    Qty remaining = qty;
    while (remaining > 0) {
      const auto it = std::find_if(
          resting_.begin(), resting_.end(), [&](const auto& entry) {
            const RestingOrder& order = entry.second;
            if (order.symbol != symbol || order.side == aggressor ||
                order.leaves <= 0) {
              return false;
            }
            return aggressor == Side::kSell ? order.price >= trade_price
                                            : order.price <= trade_price;
          });
      if (it == resting_.end()) {
        break;
      }
      RestingOrder& order = it->second;
      const Qty fill = std::min(remaining, order.leaves);
      order.leaves -= fill;
      remaining -= fill;
      ExecReportMessage report{};
      report.order_id = order.order_id;
      report.request_id = order.request_id;
      report.trade_id = trade_id;
      report.timestamp_ns = now_ns;
      report.account_id = kAccount;
      report.price = order.price;
      report.qty = order.qty;
      report.exec_price = order.price;
      report.exec_qty = fill;
      report.leaves_qty = order.leaves;
      report.symbol_id = symbol;
      report.side = order.side;
      report.exec_type = ExecType::kFill;
      PushExec(report);
      ++fills;
      if (order.leaves == 0) {
        resting_.erase(it);
      }
    }
  }

  void Flush(mm::MultiSymbolMarketMaker& maker, std::uint64_t now_ns) {
    while (!events_.empty()) {
      const Event event = events_.front();
      events_.pop_front();
      if (event.is_reject) {
        maker.OnReject(event.reject, 0, now_ns);
      } else {
        maker.OnExecReport(event.exec, 0, now_ns);
      }
    }
  }

  std::size_t new_orders{0};
  std::size_t invalid_orders{0};
  std::size_t self_crosses{0};
  std::size_t fills{0};
  std::size_t unmatched_cancels{0};

 private:
  void PushExec(const ExecReportMessage& report) {
    Event event{};
    event.exec = report;
    events_.push_back(event);
  }
  void PushReject(const RejectMessage& reject) {
    Event event{};
    event.is_reject = true;
    event.reject = reject;
    events_.push_back(event);
  }

  std::unordered_map<std::uint64_t, RestingOrder> resting_;
  std::deque<Event> events_;
  std::uint64_t next_order_id_{1};
};

struct TickInput {
  Price bid{0};
  Price ask{0};
  Aggressive agg{};
};

std::vector<TickInput> GenerateTicks() {
  std::vector<TickInput> ticks;
  ticks.reserve(kTicks);
  std::mt19937_64 rng(kSeed);
  std::normal_distribution<double> normal(0.0, 1.0);
  const auto uniform01 = [&rng]() {
    return static_cast<double>(rng() >> 11) *
           (1.0 / static_cast<double>(1ULL << 53));
  };

  int dev = 0;
  for (int i = 0; i < kTicks; ++i) {
    double target = 0.0;
    double noise = 1.2;
    double buy_prob = 0.5;
    std::uint64_t qty_min = 10;
    std::uint64_t qty_max = 60;
    double trade_prob = 0.70;
    if (i < 1500) {
      // Quiet oscillation around the base.
    } else if (i < 2500) {
      // Aggressive one-sided buy sweep.
      const int p = i - 1500;
      target = 38.0 * static_cast<double>(p) / 1000.0;
      noise = 0.5;
      buy_prob = 0.88;
      qty_min = 120;
      qty_max = 260;
      trade_prob = 1.0;
    } else if (i < 3500) {
      // Mean-reverting recovery after the up-sweep with sell pressure.
      noise = 0.9;
      buy_prob = 0.35;
      qty_min = 60;
      qty_max = 140;
      trade_prob = 0.85;
    } else if (i < 4000) {
      // Second quiet window.
    } else if (i < 4600) {
      // Aggressive one-sided sell sweep.
      const int p = i - 4000;
      target = -36.0 * static_cast<double>(p) / 600.0;
      noise = 0.5;
      buy_prob = 0.12;
      qty_min = 120;
      qty_max = 260;
      trade_prob = 1.0;
    } else {
      // Mean-reverting recovery after the down-sweep with buy pressure.
      noise = 0.9;
      buy_prob = 0.65;
      qty_min = 50;
      qty_max = 120;
      trade_prob = 0.85;
    }

    const double raw = 0.85 * static_cast<double>(dev) + 0.15 * target +
                       noise * normal(rng);
    dev = std::clamp(static_cast<int>(std::llround(raw)), -55, 55);
    const Price bid = kBaseBid + static_cast<Price>(dev) * kTick;
    const Price ask = bid + kTick;

    TickInput input{};
    input.bid = bid;
    input.ask = ask;
    if (uniform01() < trade_prob) {
      const bool buy = uniform01() < buy_prob;
      input.agg.side = buy ? Side::kBuy : Side::kSell;
      input.agg.price = buy ? ask + 3 * kTick : bid - 3 * kTick;
      const std::uint64_t span = qty_max - qty_min + 1;
      input.agg.qty =
          static_cast<Qty>(qty_min + rng() % static_cast<std::uint64_t>(span));
    }
    ticks.push_back(input);
  }
  return ticks;
}

void InitBook(mm::MultiSymbolMarketMaker& maker, Price bid, Price ask,
              std::uint64_t now_ns, std::uint64_t& feed_seq) {
  constexpr std::uint64_t kSnapshotId = 1;
  const std::vector<SnapshotLevelMessage> levels{
      SnapshotLevelMessage{now_ns, kSnapshotId, bid, kBookQty, kSym, 1,
                           Side::kBuy},
      SnapshotLevelMessage{now_ns, kSnapshotId, ask, kBookQty, kSym, 1,
                           Side::kSell}};
  const auto count = static_cast<std::uint32_t>(levels.size());
  maker.OnMarketData(
      MarketDataMessage{
          SnapshotBeginMessage{now_ns, kSnapshotId, feed_seq, kSym, count}},
      0, now_ns);
  for (const auto& level : levels) {
    maker.OnMarketData(MarketDataMessage{level}, 0, now_ns);
  }
  maker.OnMarketData(
      MarketDataMessage{SnapshotEndMessage{
          now_ns, kSnapshotId, kSym, count,
          mm::ComputeSnapshotLevelsCrc32(levels)}},
      0, now_ns);
}

struct ConfigResult {
  double gamma{0.0};
  bool toxic_flow{false};
  double net_pnl{0.0};
  double realized_pnl{0.0};
  double total_fees{0.0};
  Qty max_abs_inv{0};
  double max_drawdown{0.0};
  std::uint64_t fills{0};
  double ns_per_tick{0.0};
};

mm::ToxicFlowConfig MakeToxicConfig(bool enabled) {
  mm::ToxicFlowConfig config;
  if (!enabled) {
    config.ofi_widen_threshold = 1e9;
    config.ofi_pull_threshold = 1e9;
    config.tfi_widen_threshold = 1e9;
    config.tfi_pull_threshold = 1e9;
  }
  return config;
}

ConfigResult RunConfig(double gamma, bool toxic_on,
                       const std::vector<TickInput>& ticks, bool& finite_ok,
                       bool& self_trade_ok) {
  MatchingStub exchange;
  mm::MultiSymbolConfig global;
  global.account_id = kAccount;
  global.session_id = kSession;
  global.max_total_notional = 0.0;
  global.kill_switch.max_loss = 0.0;
  global.kill_switch.max_feed_stale_ns = 0;
  global.kill_switch.max_consecutive_rejects = 0;
  global.kill_switch.trip_on_crossed_book = true;
  global.kill_switch.require_manual_reset = true;
  global.require_fair_value_warmup = false;

  mm::MultiSymbolMarketMaker maker(global, exchange);

  mm::SymbolConfig symbol;
  symbol.symbol_id = kSym;
  symbol.pricer.gamma = gamma;
  symbol.pricer.max_abs_inventory = kMaxInv;
  symbol.pricer.soft_inventory_limit = kSoftInv;
  symbol.pricer.base_quote_qty = kBaseQty;
  symbol.pricer.min_quote_qty = 1;
  symbol.pricer.tick_size = kTick;
  symbol.toxic_flow = MakeToxicConfig(toxic_on);
  symbol.throttler.tick_size = kTick;
  symbol.fees.maker_fee_bps = -0.2;
  symbol.fees.taker_fee_bps = 2.0;
  maker.AddSymbol(symbol);

  std::uint64_t now = kStepNs;
  std::uint64_t feed_seq = 0;
  std::uint64_t md_trade_id = 0;
  std::uint64_t agg_trade_id = 0;
  InitBook(maker, ticks.front().bid, ticks.front().ask, now, feed_seq);
  Price old_bid = ticks.front().bid;
  Price old_ask = ticks.front().ask;

  const auto send_delta = [&](Side side, Price price, Qty qty,
                              std::uint64_t ts) {
    LevelDeltaMessage delta{};
    delta.timestamp_ns = ts;
    delta.price = price;
    delta.qty = qty;
    delta.symbol_id = kSym;
    delta.order_count = qty > 0 ? 1U : 0U;
    delta.side = side;
    delta.flags = qty > 0 ? std::uint8_t{0} : gateway::wire::kMarketDeleteFlag;
    maker.OnMarketData(MarketDataMessage{delta}, ++feed_seq, ts);
  };

  Qty max_abs_inv = 0;
  double peak_pnl = 0.0;
  double max_drawdown = 0.0;
  std::int64_t decision_ns = 0;
  finite_ok = true;

  for (const TickInput& tick : ticks) {
    now += kStepNs;
    send_delta(Side::kBuy, old_bid, 0, now);
    send_delta(Side::kSell, old_ask, 0, now);
    send_delta(Side::kBuy, tick.bid, kBookQty, now);
    send_delta(Side::kSell, tick.ask, kBookQty, now);
    old_bid = tick.bid;
    old_ask = tick.ask;

    if (tick.agg.qty > 0) {
      TradeMessage trade{};
      trade.timestamp_ns = now;
      trade.trade_id = ++md_trade_id;
      trade.price = tick.agg.price;
      trade.qty = tick.agg.qty;
      trade.symbol_id = kSym;
      trade.side = tick.agg.side;
      maker.OnMarketData(MarketDataMessage{trade}, ++feed_seq, now);

      exchange.AggressiveTrade(kSym, tick.agg.side, tick.agg.price,
                               tick.agg.qty, now, ++agg_trade_id);
      exchange.Flush(maker, now);
    }

    const auto t0 = std::chrono::steady_clock::now();
    (void)maker.StepSymbol(kSym, now);
    const auto t1 = std::chrono::steady_clock::now();
    decision_ns +=
        std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();

    exchange.Flush(maker, now);

    const mm::PositionAndPnlTracker* tracker = maker.pnl_tracker(kSym);
    if (tracker == nullptr) {
      finite_ok = false;
      continue;
    }
    const mm::PnlSnapshot snap = tracker->snapshot();
    const mm::GlobalRiskSnapshot risk = maker.global_risk();
    finite_ok = finite_ok && std::isfinite(snap.net_pnl) &&
                std::isfinite(snap.realized_pnl) &&
                std::isfinite(snap.unrealized_pnl) &&
                std::isfinite(snap.total_fees) &&
                std::isfinite(snap.spread_capture) &&
                std::isfinite(snap.mark_price) &&
                std::isfinite(risk.total_net_pnl) &&
                std::isfinite(risk.total_realized_pnl) &&
                std::isfinite(risk.total_fees) &&
                std::isfinite(risk.total_gross_notional);

    const Qty abs_pos = snap.position >= 0 ? snap.position : -snap.position;
    max_abs_inv = std::max(max_abs_inv, abs_pos);
    peak_pnl = std::max(peak_pnl, snap.net_pnl);
    max_drawdown = std::max(max_drawdown, peak_pnl - snap.net_pnl);
  }

  const mm::PositionAndPnlTracker* tracker = maker.pnl_tracker(kSym);
  const mm::PnlSnapshot snap =
      tracker != nullptr ? tracker->snapshot() : mm::PnlSnapshot{};
  ConfigResult result;
  result.gamma = gamma;
  result.toxic_flow = toxic_on;
  result.net_pnl = snap.net_pnl;
  result.realized_pnl = snap.realized_pnl;
  result.total_fees = snap.total_fees;
  result.max_abs_inv = max_abs_inv;
  result.max_drawdown = max_drawdown;
  result.fills = exchange.fills;
  result.ns_per_tick =
      static_cast<double>(decision_ns) / static_cast<double>(kTicks);

  self_trade_ok = exchange.self_crosses == 0 &&
                  exchange.invalid_orders == 0 &&
                  exchange.unmatched_cancels == 0;
  if (!self_trade_ok) {
    std::cerr << "invariant violation: self_crosses=" << exchange.self_crosses
              << " invalid_orders=" << exchange.invalid_orders
              << " unmatched_cancels=" << exchange.unmatched_cancels
              << " gamma=" << gamma << " toxic=" << (toxic_on ? "ON" : "OFF")
              << "\n";
  }
  if (!std::isfinite(result.net_pnl) || !std::isfinite(result.realized_pnl) ||
      !std::isfinite(result.total_fees) ||
      !std::isfinite(result.max_drawdown) ||
      !std::isfinite(result.ns_per_tick)) {
    finite_ok = false;
  }
  return result;
}

}  // namespace

int main() {
  const std::vector<TickInput> ticks = GenerateTicks();
  const std::vector<double> gammas{0.2, 1.0, 3.0};
  std::vector<ConfigResult> results;
  bool finite_ok = true;
  bool all_self_trade_ok = true;

  for (const double gamma : gammas) {
    for (const bool toxic_on : {true, false}) {
      bool config_finite = true;
      bool config_self_trade_ok = true;
      ConfigResult result =
          RunConfig(gamma, toxic_on, ticks, config_finite, config_self_trade_ok);
      finite_ok = finite_ok && config_finite;
      all_self_trade_ok = all_self_trade_ok && config_self_trade_ok;
      results.push_back(result);
    }
  }

  std::cout << "| gamma | toxic_flow | net_pnl | realized_pnl | total_fees | "
               "max_abs_inv | max_drawdown | fills | ns_per_tick |\n";
  std::cout << "|---:|:---|---:|---:|---:|---:|---:|---:|---:|\n";
  for (const ConfigResult& r : results) {
    std::cout << "| " << std::fixed << std::setprecision(1) << r.gamma << " | "
              << (r.toxic_flow ? "ON" : "OFF") << " | " << std::fixed
              << std::setprecision(4) << r.net_pnl << " | " << std::fixed
              << std::setprecision(4) << r.realized_pnl << " | " << std::fixed
              << std::setprecision(4) << r.total_fees << " | " << r.max_abs_inv
              << " | " << std::fixed << std::setprecision(4)
              << r.max_drawdown << " | " << r.fills << " | " << std::fixed
              << std::setprecision(1) << r.ns_per_tick << " |\n";
  }

  if (!finite_ok) {
    std::cerr << "FAIL: non-finite metric detected\n";
  }
  if (!all_self_trade_ok) {
    std::cerr << "FAIL: self-trade cross detected\n";
  }
  return (finite_ok && all_self_trade_ok) ? 0 : 1;
}
