#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "backtest/events.h"
#include "backtest/examples/dual_ma_strategy.h"
#include "backtest/examples/l2_imbalance_strategy.h"
#include "backtest/performance_analyzer.h"
#include "backtest/portfolio.h"
#include "backtest/report_exporter.h"
#include "backtest/strategy.h"
#include "bar_matcher.h"
#include "l2_queue_matcher.h"
#include "trading_common/fixed_point.h"
#include "trading_common/types.h"

namespace {

__extension__ using Int128 = __int128;

using backtest::BacktestReport;
using backtest::BarEvent;
using backtest::BarMatcher;
using backtest::BarMatcherConfig;
using backtest::BarMatcherOrder;
using backtest::BookLevel;
using backtest::BookSnapshotEvent;
using backtest::EquityPoint;
using backtest::FeeBreakdown;
using backtest::FillEvent;
using backtest::IStrategy;
using backtest::IStrategyContext;
using backtest::L2Fill;
using backtest::L2QueueConfig;
using backtest::L2QueueMatcher;
using backtest::OrderRequest;
using backtest::OrderStatus;
using backtest::OrderUpdateEvent;
using backtest::PerformanceAnalyzer;
using backtest::PerformanceConfig;
using backtest::PerformanceMetrics;
using backtest::PortfolioConfig;
using backtest::PreOpenRollEvent;
using backtest::RejectReason;
using backtest::ReportExporter;
using backtest::SettlementMode;
using backtest::SimPortfolio;
using backtest::TimestampNs;
using backtest::TradeTickEvent;
using backtest::examples::DualMaConfig;
using backtest::examples::DualMaStrategy;
using backtest::examples::L2ImbalanceConfig;
using backtest::examples::L2ImbalanceStrategy;
using backtest::kMaxBookDepth;
using trading::OrderId;
using trading::OrderType;
using trading::Price;
using trading::Qty;
using trading::Side;
using trading::SymbolId;
using trading::ToFixedPrice;

Price Px(double yuan) { return ToFixedPrice(yuan); }

std::vector<double> MakeCrossCloses() {
  return {100.0, 98.0, 96.0, 94.0, 92.0, 90.0, 92.0, 95.0,
          99.0,  103.0, 107.0, 111.0, 105.0, 99.0, 93.0, 87.0};
}

BarEvent MakeBar(SymbolId symbol, TimestampNs ts_ns, Price open, Price high,
                 Price low, Price close, Qty volume) {
  BarEvent bar;
  bar.symbol = symbol;
  bar.ts_ns = ts_ns;
  bar.open = open;
  bar.high = high;
  bar.low = low;
  bar.close = close;
  bar.volume = volume;
  bar.vwap = close;
  return bar;
}

BarEvent MakeBarFromCloses(SymbolId symbol, TimestampNs ts_ns, Price prev_close,
                           Price close, Qty volume) {
  const Price open = prev_close > 0 ? prev_close : close;
  const Price wick = 5'000;  // 0.5 yuan in fixed-point units.
  return MakeBar(symbol, ts_ns, open, std::max(open, close) + wick,
                 std::min(open, close) - wick, close, volume);
}

BookSnapshotEvent MakeBook(
    SymbolId symbol, TimestampNs ts_ns,
    std::initializer_list<std::pair<Price, Qty>> bids,
    std::initializer_list<std::pair<Price, Qty>> asks) {
  BookSnapshotEvent book;
  book.symbol = symbol;
  book.ts_ns = ts_ns;
  std::size_t i = 0;
  for (const auto& [price, qty] : bids) {
    if (i >= kMaxBookDepth) {
      break;
    }
    book.bids[i++] = BookLevel{price, qty};
  }
  book.bid_count = static_cast<std::uint8_t>(i);
  i = 0;
  for (const auto& [price, qty] : asks) {
    if (i >= kMaxBookDepth) {
      break;
    }
    book.asks[i++] = BookLevel{price, qty};
  }
  book.ask_count = static_cast<std::uint8_t>(i);
  return book;
}

TradeTickEvent MakeTrade(SymbolId symbol, TimestampNs ts_ns, Price price,
                         Qty qty) {
  TradeTickEvent trade;
  trade.symbol = symbol;
  trade.ts_ns = ts_ns;
  trade.price = price;
  trade.qty = qty;
  return trade;
}

class RecordingContext final : public IStrategyContext {
 public:
  OrderId SubmitOrder(const OrderRequest& req) override {
    requests.push_back(req);
    return next_id_++;
  }
  bool CancelOrder(OrderId id) override {
    cancels.push_back(id);
    return true;
  }
  TimestampNs NowNs() const noexcept override { return now_ns; }

  std::vector<OrderRequest> requests{};
  std::vector<OrderId> cancels{};
  TimestampNs now_ns{0};

 private:
  OrderId next_id_{1};
};

class JsonValidator {
 public:
  explicit JsonValidator(std::string_view text) : text_(text) {}

  bool Validate() {
    SkipWs();
    if (!ParseValue()) {
      return false;
    }
    SkipWs();
    return pos_ == text_.size();
  }

 private:
  void SkipWs() {
    while (pos_ < text_.size()) {
      const char c = text_[pos_];
      if (c == ' ' || c == '\n' || c == '\r' || c == '\t') {
        ++pos_;
      } else {
        break;
      }
    }
  }

  bool Consume(char expected) {
    if (pos_ < text_.size() && text_[pos_] == expected) {
      ++pos_;
      return true;
    }
    return false;
  }

  bool ParseValue() {
    SkipWs();
    if (pos_ >= text_.size()) {
      return false;
    }
    switch (text_[pos_]) {
      case '{':
        return ParseObject();
      case '[':
        return ParseArray();
      case '"':
        return ParseString();
      case 't':
        return ParseLiteral("true");
      case 'f':
        return ParseLiteral("false");
      case 'n':
        return ParseLiteral("null");
      default:
        return ParseNumber();
    }
  }

  bool ParseObject() {
    if (!Consume('{')) {
      return false;
    }
    SkipWs();
    if (Consume('}')) {
      return true;
    }
    while (true) {
      SkipWs();
      if (!ParseString()) {
        return false;
      }
      SkipWs();
      if (!Consume(':')) {
        return false;
      }
      if (!ParseValue()) {
        return false;
      }
      SkipWs();
      if (Consume('}')) {
        return true;
      }
      if (!Consume(',')) {
        return false;
      }
    }
  }

  bool ParseArray() {
    if (!Consume('[')) {
      return false;
    }
    SkipWs();
    if (Consume(']')) {
      return true;
    }
    while (true) {
      if (!ParseValue()) {
        return false;
      }
      SkipWs();
      if (Consume(']')) {
        return true;
      }
      if (!Consume(',')) {
        return false;
      }
    }
  }

  bool ParseString() {
    if (!Consume('"')) {
      return false;
    }
    while (pos_ < text_.size()) {
      const unsigned char c = static_cast<unsigned char>(text_[pos_++]);
      if (c == '"') {
        return true;
      }
      if (c < 0x20) {
        return false;
      }
      if (c == '\\') {
        if (pos_ >= text_.size()) {
          return false;
        }
        const char esc = text_[pos_++];
        if (esc == 'u') {
          for (int i = 0; i < 4; ++i) {
            if (pos_ >= text_.size()) {
              return false;
            }
            const char hex = text_[pos_++];
            const bool is_hex = (hex >= '0' && hex <= '9') ||
                                (hex >= 'a' && hex <= 'f') ||
                                (hex >= 'A' && hex <= 'F');
            if (!is_hex) {
              return false;
            }
          }
        } else if (esc != '"' && esc != '\\' && esc != '/' && esc != 'b' &&
                   esc != 'f' && esc != 'n' && esc != 'r' && esc != 't') {
          return false;
        }
      }
    }
    return false;
  }

  bool ParseLiteral(std::string_view literal) {
    if (pos_ + literal.size() > text_.size()) {
      return false;
    }
    if (text_.substr(pos_, literal.size()) != literal) {
      return false;
    }
    pos_ += literal.size();
    return true;
  }

  bool ParseNumber() {
    if (pos_ < text_.size() && text_[pos_] == '-') {
      ++pos_;
    }
    if (pos_ >= text_.size()) {
      return false;
    }
    if (text_[pos_] == '0') {
      ++pos_;
    } else if (text_[pos_] >= '1' && text_[pos_] <= '9') {
      while (pos_ < text_.size() && text_[pos_] >= '0' &&
             text_[pos_] <= '9') {
        ++pos_;
      }
    } else {
      return false;
    }
    if (pos_ < text_.size() && text_[pos_] == '.') {
      ++pos_;
      if (pos_ >= text_.size() || text_[pos_] < '0' || text_[pos_] > '9') {
        return false;
      }
      while (pos_ < text_.size() && text_[pos_] >= '0' &&
             text_[pos_] <= '9') {
        ++pos_;
      }
    }
    if (pos_ < text_.size() &&
        (text_[pos_] == 'e' || text_[pos_] == 'E')) {
      ++pos_;
      if (pos_ < text_.size() &&
          (text_[pos_] == '+' || text_[pos_] == '-')) {
        ++pos_;
      }
      if (pos_ >= text_.size() || text_[pos_] < '0' || text_[pos_] > '9') {
        return false;
      }
      while (pos_ < text_.size() && text_[pos_] >= '0' &&
             text_[pos_] <= '9') {
        ++pos_;
      }
    }
    return true;
  }

  std::string_view text_;
  std::size_t pos_{0};
};

bool IsValidJson(const std::string& text) {
  if (text.empty()) {
    return false;
  }
  return JsonValidator(text).Validate();
}

void ExpectFiniteMetrics(const PerformanceMetrics& metrics) {
  EXPECT_TRUE(std::isfinite(metrics.total_return));
  EXPECT_TRUE(std::isfinite(metrics.annual_return));
  EXPECT_TRUE(std::isfinite(metrics.annual_volatility));
  EXPECT_TRUE(std::isfinite(metrics.sharpe_ratio));
  EXPECT_TRUE(std::isfinite(metrics.sortino_ratio));
  EXPECT_TRUE(std::isfinite(metrics.max_drawdown));
  EXPECT_TRUE(std::isfinite(metrics.calmar_ratio));
  EXPECT_TRUE(std::isfinite(metrics.turnover));
  EXPECT_TRUE(std::isfinite(metrics.mean_equity));
  EXPECT_TRUE(std::isfinite(metrics.risk_free_rate_annual));
  EXPECT_TRUE(std::isfinite(metrics.annualization_factor));
  EXPECT_GE(metrics.max_drawdown, 0.0);
  for (const backtest::DrawdownPoint& point : metrics.drawdown_series) {
    EXPECT_TRUE(std::isfinite(point.drawdown));
    EXPECT_GE(point.drawdown, 0.0);
  }
}

// Minimal in-test harness wiring a strategy to BarMatcher + SimPortfolio.
class BarHarness final : public IStrategyContext {
 public:
  BarHarness(IStrategy& strategy, PortfolioConfig portfolio_config,
             BarMatcherConfig matcher_config = {})
      : strategy_(strategy),
        matcher_(matcher_config),
        portfolio_(portfolio_config) {}

  OrderId SubmitOrder(const OrderRequest& req) override {
    const OrderId id = ++next_order_id_;
    OrderRequest accepted = req;
    accepted.client_order_id = id;
    accepted.submit_ts_ns = now_ns_;
    const RejectReason reason = portfolio_.ReserveForOrder(
        accepted.client_order_id, accepted.symbol, accepted.side,
        accepted.price, accepted.qty);
    if (reason != RejectReason::kNone) {
      return 0;
    }
    ++submitted_orders_;
    live_orders_.push_back(LiveOrder{id, accepted.symbol, accepted.side,
                                     accepted.order_type, accepted.price,
                                     accepted.qty, 0,
                                     accepted.submit_ts_ns});
    return id;
  }

  bool CancelOrder(OrderId id) override {
    for (auto it = live_orders_.begin(); it != live_orders_.end(); ++it) {
      if (it->id == id) {
        const bool released = portfolio_.ReleaseOrder(id);
        live_orders_.erase(it);
        return released;
      }
    }
    return false;
  }

  TimestampNs NowNs() const noexcept override { return now_ns_; }

  void PreOpenRoll(std::uint32_t day_key, TimestampNs ts_ns) {
    now_ns_ = ts_ns;
    portfolio_.OnPreOpenRoll();
    PreOpenRollEvent roll;
    roll.trading_day_key = day_key;
    roll.ts_ns = ts_ns;
    strategy_.OnPreOpen(roll, *this);
    ok_ = ok_ && portfolio_.CheckInvariants();
  }

  void ProcessBar(const BarEvent& bar) {
    now_ns_ = bar.ts_ns;
    ok_ = ok_ && portfolio_.CheckInvariants();
    if (bar.close > 0) {
      portfolio_.UpdateMarkPrice(bar.symbol, bar.close);
    }

    Qty remaining_cap = BarMatcher::ComputeBarVolumeCap(
        bar.volume, matcher_.Config().max_participation);
    for (auto it = live_orders_.begin(); it != live_orders_.end();) {
      LiveOrder& order = *it;
      if (order.symbol != bar.symbol) {
        ++it;
        continue;
      }
      BarMatcherOrder view;
      view.client_order_id = order.id;
      view.symbol = order.symbol;
      view.side = order.side;
      view.order_type = order.order_type;
      view.limit_price = order.limit_price;
      view.leaves_qty = order.leaves_qty;
      view.submit_ts_ns = order.submit_ts_ns;
      view.arrival_ts_ns = 0;
      const auto fill = matcher_.Match(view, bar, &remaining_cap);
      if (!fill.has_value()) {
        ++it;
        continue;
      }
      FeeBreakdown fee{};
      const bool applied = portfolio_.ApplyFill(
          order.id, fill->fill_price, fill->fill_qty, &fee);
      ok_ = ok_ && applied && portfolio_.CheckInvariants();
      if (!applied) {
        ++it;
        continue;
      }
      order.leaves_qty -= fill->fill_qty;
      order.cum_qty += fill->fill_qty;

      FillEvent fill_event;
      fill_event.client_order_id = order.id;
      fill_event.trade_id = ++next_trade_id_;
      fill_event.symbol = bar.symbol;
      fill_event.side = order.side;
      fill_event.fill_price = fill->fill_price;
      fill_event.fill_qty = fill->fill_qty;
      fill_event.fee = fee.commission + fee.transfer_fee;
      fill_event.stamp_tax = fee.stamp_tax;
      fill_event.ts_ns = bar.ts_ns;
      fills_.push_back(fill_event);
      notional_ += static_cast<Int128>(fill_event.fill_price) *
                   static_cast<Int128>(fill_event.fill_qty);
      strategy_.OnFill(fill_event, *this);

      OrderUpdateEvent update;
      update.client_order_id = order.id;
      update.symbol = order.symbol;
      update.leaves_qty = order.leaves_qty;
      update.cum_qty = order.cum_qty;
      update.ts_ns = bar.ts_ns;
      if (order.leaves_qty == 0) {
        update.status = OrderStatus::kFilled;
        strategy_.OnOrderUpdate(update, *this);
        it = live_orders_.erase(it);
      } else {
        update.status = OrderStatus::kPartiallyFilled;
        strategy_.OnOrderUpdate(update, *this);
        ++it;
      }
    }

    strategy_.OnBar(bar, *this);
    equity_curve_.push_back(EquityPoint{bar.ts_ns, portfolio_.TotalEquity()});
    ok_ = ok_ && portfolio_.CheckInvariants();
  }

  BacktestReport BuildReport(const std::string& run_name) const {
    BacktestReport report;
    report.run_name = run_name;
    report.equity_curve = equity_curve_;
    report.fills = fills_;
    PerformanceAnalyzer analyzer(PerformanceConfig{});
    report.metrics = analyzer.Analyze(
        report.equity_curve, static_cast<Price>(notional_));
    return report;
  }

  const SimPortfolio& Portfolio() const noexcept { return portfolio_; }
  const std::vector<FillEvent>& Fills() const noexcept { return fills_; }
  const std::vector<EquityPoint>& EquityCurve() const noexcept {
    return equity_curve_;
  }
  std::size_t SubmittedOrderCount() const noexcept {
    return submitted_orders_;
  }
  bool Ok() const noexcept { return ok_; }

 private:
  struct LiveOrder {
    OrderId id{0};
    SymbolId symbol{0};
    Side side{Side::kBuy};
    OrderType order_type{OrderType::kLimit};
    Price limit_price{0};
    Qty leaves_qty{0};
    Qty cum_qty{0};
    TimestampNs submit_ts_ns{0};
  };

  IStrategy& strategy_;
  BarMatcher matcher_;
  SimPortfolio portfolio_;
  TimestampNs now_ns_{0};
  OrderId next_order_id_{0};
  std::uint64_t next_trade_id_{0};
  std::size_t submitted_orders_{0};
  std::vector<LiveOrder> live_orders_{};
  std::vector<FillEvent> fills_{};
  std::vector<EquityPoint> equity_curve_{};
  Int128 notional_{0};
  bool ok_{true};
};

// Minimal in-test harness wiring a strategy to L2QueueMatcher + SimPortfolio.
class L2Harness final : public IStrategyContext {
 public:
  L2Harness(IStrategy& strategy, PortfolioConfig portfolio_config,
            L2QueueConfig matcher_config = {})
      : strategy_(strategy),
        matcher_(matcher_config),
        portfolio_(portfolio_config) {}

  OrderId SubmitOrder(const OrderRequest& req) override {
    const OrderId id = ++next_order_id_;
    OrderRequest accepted = req;
    accepted.client_order_id = id;
    accepted.submit_ts_ns = now_ns_;
    const RejectReason reason = portfolio_.ReserveForOrder(
        accepted.client_order_id, accepted.symbol, accepted.side,
        accepted.price, accepted.qty);
    if (reason != RejectReason::kNone) {
      return 0;
    }
    pending_orders_.push_back(accepted);
    return id;
  }

  bool CancelOrder(OrderId id) override {
    for (auto it = pending_orders_.begin(); it != pending_orders_.end();
         ++it) {
      if (it->client_order_id == id) {
        portfolio_.ReleaseOrder(id);
        pending_orders_.erase(it);
        return true;
      }
    }
    const auto live_it = live_orders_.find(id);
    if (live_it == live_orders_.end()) {
      return false;
    }
    if (!matcher_.CancelOrder(id)) {
      return false;
    }
    portfolio_.ReleaseOrder(id);
    const LiveRestingOrder removed = live_it->second;
    live_orders_.erase(live_it);
    OrderUpdateEvent update;
    update.client_order_id = id;
    update.symbol = removed.symbol;
    update.status = OrderStatus::kCancelled;
    update.leaves_qty = removed.leaves_qty;
    update.cum_qty = removed.cum_qty;
    update.ts_ns = now_ns_;
    strategy_.OnOrderUpdate(update, *this);
    return true;
  }

  TimestampNs NowNs() const noexcept override { return now_ns_; }

  void ProcessBook(const BookSnapshotEvent& book, TimestampNs ts_ns) {
    now_ns_ = ts_ns;
    ok_ = ok_ && portfolio_.CheckInvariants();
    if (has_prev_book_ && prev_book_.symbol == book.symbol) {
      matcher_.OnBookSnapshot(prev_book_, book);
    }
    prev_book_ = book;
    has_prev_book_ = true;
    current_book_ = book;
    UpdateMarkFromBook(book);
    strategy_.OnBook(book, *this);
    FlushPendingOrders();
    equity_curve_.push_back(EquityPoint{ts_ns, portfolio_.TotalEquity()});
    ok_ = ok_ && portfolio_.CheckInvariants();
  }

  void ProcessTrade(const TradeTickEvent& trade, TimestampNs ts_ns) {
    now_ns_ = ts_ns;
    ok_ = ok_ && portfolio_.CheckInvariants();
    if (trade.price > 0) {
      portfolio_.UpdateMarkPrice(trade.symbol, trade.price);
    }
    const std::vector<L2Fill> fills = matcher_.OnTrade(trade);
    for (const L2Fill& fill : fills) {
      const auto it = live_orders_.find(fill.client_order_id);
      if (it == live_orders_.end()) {
        continue;
      }
      LiveRestingOrder& live = it->second;
      ApplyL2Fill(live, fill, trade.ts_ns);
      OrderUpdateEvent update;
      update.client_order_id = fill.client_order_id;
      update.symbol = live.symbol;
      update.leaves_qty = live.leaves_qty;
      update.cum_qty = live.cum_qty;
      update.ts_ns = trade.ts_ns;
      if (live.leaves_qty <= 0) {
        update.status = OrderStatus::kFilled;
        live_orders_.erase(it);
        strategy_.OnOrderUpdate(update, *this);
      } else {
        update.status = OrderStatus::kPartiallyFilled;
        strategy_.OnOrderUpdate(update, *this);
      }
    }
    strategy_.OnTrade(trade, *this);
    FlushPendingOrders();
    equity_curve_.push_back(EquityPoint{ts_ns, portfolio_.TotalEquity()});
    ok_ = ok_ && portfolio_.CheckInvariants();
  }

  BacktestReport BuildReport(const std::string& run_name) const {
    BacktestReport report;
    report.run_name = run_name;
    report.equity_curve = equity_curve_;
    report.fills = fills_;
    PerformanceAnalyzer analyzer(PerformanceConfig{});
    report.metrics = analyzer.Analyze(
        report.equity_curve, static_cast<Price>(notional_));
    return report;
  }

  const SimPortfolio& Portfolio() const noexcept { return portfolio_; }
  const std::vector<FillEvent>& Fills() const noexcept { return fills_; }
  const std::vector<EquityPoint>& EquityCurve() const noexcept {
    return equity_curve_;
  }
  std::size_t RestingOrderCount() const noexcept {
    return live_orders_.size();
  }
  bool Ok() const noexcept { return ok_; }

 private:
  struct LiveRestingOrder {
    SymbolId symbol{0};
    Side side{Side::kBuy};
    Qty qty{0};
    Qty cum_qty{0};
    Qty leaves_qty{0};
  };

  void UpdateMarkFromBook(const BookSnapshotEvent& book) {
    if (book.bid_count == 0 || book.ask_count == 0) {
      return;
    }
    const Price bid = book.bids[0].price;
    const Price ask = book.asks[0].price;
    if (bid > 0 && ask > 0) {
      portfolio_.UpdateMarkPrice(book.symbol, (bid + ask) / 2);
    } else if (bid > 0) {
      portfolio_.UpdateMarkPrice(book.symbol, bid);
    }
  }

  void ApplyL2Fill(LiveRestingOrder& live, const L2Fill& fill,
                   TimestampNs ts_ns) {
    FeeBreakdown fee{};
    const bool applied = portfolio_.ApplyFill(
        fill.client_order_id, fill.fill_price, fill.fill_qty, &fee);
    ok_ = ok_ && applied;
    if (!applied) {
      return;
    }
    live.leaves_qty -= fill.fill_qty;
    live.cum_qty += fill.fill_qty;

    FillEvent fill_event;
    fill_event.client_order_id = fill.client_order_id;
    fill_event.trade_id = ++next_trade_id_;
    fill_event.symbol = live.symbol;
    fill_event.side = live.side;
    fill_event.fill_price = fill.fill_price;
    fill_event.fill_qty = fill.fill_qty;
    fill_event.fee = fee.commission + fee.transfer_fee;
    fill_event.stamp_tax = fee.stamp_tax;
    fill_event.ts_ns = ts_ns;
    fills_.push_back(fill_event);
    notional_ += static_cast<Int128>(fill_event.fill_price) *
                 static_cast<Int128>(fill_event.fill_qty);
    strategy_.OnFill(fill_event, *this);
  }

  void FlushPendingOrders() {
    while (!pending_orders_.empty()) {
      const OrderRequest req = pending_orders_.front();
      pending_orders_.pop_front();
      const std::vector<L2Fill> fills = matcher_.ProcessNewOrder(
          req.client_order_id, req.symbol, req.side, req.order_type,
          req.price, req.qty, current_book_);
      Qty filled = 0;
      for (const L2Fill& fill : fills) {
        FeeBreakdown fee{};
        const bool applied = portfolio_.ApplyFill(
            req.client_order_id, fill.fill_price, fill.fill_qty, &fee);
        ok_ = ok_ && applied;
        if (!applied) {
          continue;
        }
        filled += fill.fill_qty;
        FillEvent fill_event;
        fill_event.client_order_id = req.client_order_id;
        fill_event.trade_id = ++next_trade_id_;
        fill_event.symbol = req.symbol;
        fill_event.side = req.side;
        fill_event.fill_price = fill.fill_price;
        fill_event.fill_qty = fill.fill_qty;
        fill_event.fee = fee.commission + fee.transfer_fee;
        fill_event.stamp_tax = fee.stamp_tax;
        fill_event.ts_ns = now_ns_;
        fills_.push_back(fill_event);
        notional_ += static_cast<Int128>(fill_event.fill_price) *
                     static_cast<Int128>(fill_event.fill_qty);
        strategy_.OnFill(fill_event, *this);
      }

      if (filled >= req.qty) {
        OrderUpdateEvent update;
        update.client_order_id = req.client_order_id;
        update.symbol = req.symbol;
        update.status = OrderStatus::kFilled;
        update.leaves_qty = 0;
        update.cum_qty = filled;
        update.ts_ns = now_ns_;
        strategy_.OnOrderUpdate(update, *this);
        continue;
      }

      const Qty leaves = req.qty - filled;
      OrderUpdateEvent update;
      update.client_order_id = req.client_order_id;
      update.symbol = req.symbol;
      update.leaves_qty = leaves;
      update.cum_qty = filled;
      update.ts_ns = now_ns_;
      if (matcher_.FindOrder(req.client_order_id) != nullptr) {
        live_orders_[req.client_order_id] = LiveRestingOrder{
            req.symbol, req.side, req.qty, filled, leaves};
        update.status = filled > 0 ? OrderStatus::kPartiallyFilled
                                   : OrderStatus::kNew;
      } else {
        portfolio_.ReleaseOrder(req.client_order_id);
        if (filled > 0) {
          update.status = OrderStatus::kCancelled;
        } else {
          update.status = OrderStatus::kRejected;
          update.reject_reason = RejectReason::kInvalidOrder;
        }
      }
      strategy_.OnOrderUpdate(update, *this);
    }
  }

  IStrategy& strategy_;
  L2QueueMatcher matcher_;
  SimPortfolio portfolio_;
  TimestampNs now_ns_{0};
  OrderId next_order_id_{0};
  std::uint64_t next_trade_id_{0};
  BookSnapshotEvent current_book_{};
  BookSnapshotEvent prev_book_{};
  bool has_prev_book_{false};
  std::deque<OrderRequest> pending_orders_{};
  std::map<OrderId, LiveRestingOrder> live_orders_{};
  std::vector<FillEvent> fills_{};
  std::vector<EquityPoint> equity_curve_{};
  Int128 notional_{0};
  bool ok_{true};
};

// --------------------------- DualMaStrategy E2E ---------------------------

TEST(ExampleStrategiesTest, DualMaStrategyEndToEndBarPipeline) {
  constexpr SymbolId kSymbol = 1;
  DualMaConfig config;
  config.symbol = kSymbol;
  config.short_window = 3;
  config.long_window = 5;
  config.order_qty = 100;

  DualMaStrategy strategy(config);
  PortfolioConfig portfolio_config;
  portfolio_config.initial_cash = Px(100'000.0);
  portfolio_config.settlement_mode = SettlementMode::kTPlus1;
  portfolio_config.allow_short = false;

  BarHarness harness(strategy, portfolio_config, BarMatcherConfig{0.10});
  harness.PreOpenRoll(20260101, 0);

  const std::vector<double> closes = MakeCrossCloses();
  ASSERT_EQ(closes.size(), 16u);
  Price prev_close = 0;
  constexpr TimestampNs kDay1FirstTs = 1'000;
  constexpr TimestampNs kDay2FirstTs = 21'000;
  for (std::size_t i = 0; i < closes.size(); ++i) {
    if (i == 14) {
      // Day-2 T+1 roll makes the day-1 buy sellable before the death cross.
      harness.PreOpenRoll(20260102, 20'000);
    }
    const Price close = Px(closes[i]);
    const TimestampNs ts_ns = i < 14
                                  ? kDay1FirstTs +
                                        static_cast<TimestampNs>(i) * 1'000
                                  : kDay2FirstTs +
                                        static_cast<TimestampNs>(i - 14) *
                                            1'000;
    harness.ProcessBar(
        MakeBarFromCloses(kSymbol, ts_ns, prev_close, close, 10'000));
    prev_close = close;
  }

  EXPECT_EQ(strategy.GoldenCrossCount(), 1u);
  EXPECT_EQ(strategy.DeathCrossCount(), 1u);
  EXPECT_EQ(strategy.SignalsGenerated(), 2u);
  EXPECT_EQ(strategy.NetPosition(), 0);
  EXPECT_EQ(harness.SubmittedOrderCount(), 2u);
  EXPECT_TRUE(harness.Ok());
  EXPECT_EQ(harness.Portfolio().TotalQty(kSymbol), 0);

  ASSERT_EQ(harness.Fills().size(), 2u);
  const FillEvent& buy_fill = harness.Fills()[0];
  EXPECT_EQ(buy_fill.side, Side::kBuy);
  EXPECT_EQ(buy_fill.fill_price, Px(99.0));
  EXPECT_EQ(buy_fill.fill_qty, 100);
  // Golden cross fired on the ts=9'000 bar; strict bar.ts > submit_ts
  // forces the fill onto the ts=10'000 bar.
  EXPECT_GT(buy_fill.ts_ns, 9'000u);
  EXPECT_EQ(buy_fill.ts_ns, 10'000u);

  const FillEvent& sell_fill = harness.Fills()[1];
  EXPECT_EQ(sell_fill.side, Side::kSell);
  EXPECT_EQ(sell_fill.fill_price, Px(93.0));
  EXPECT_EQ(sell_fill.fill_qty, 100);
  // Death cross fired on the ts=21'000 bar after the T+1 day roll.
  EXPECT_GT(sell_fill.ts_ns, 21'000u);
  EXPECT_EQ(sell_fill.ts_ns, 22'000u);

  EXPECT_FALSE(harness.EquityCurve().empty());
  EXPECT_EQ(harness.EquityCurve().size(), 16u);

  const BacktestReport report = harness.BuildReport("dual_ma_e2e");
  EXPECT_EQ(report.equity_curve.size(), 16u);
  EXPECT_EQ(report.fills.size(), 2u);
  EXPECT_EQ(report.metrics.num_periods, 15u);
  ExpectFiniteMetrics(report.metrics);

  const std::string json = ReportExporter::FormatFullReportJson(report);
  EXPECT_FALSE(json.empty());
  EXPECT_TRUE(IsValidJson(json));
  EXPECT_NE(json.find("\"fills_count\":2"), std::string::npos);
  EXPECT_NE(json.find("\"equity_curve_count\":16"), std::string::npos);
}

// ------------------------ L2ImbalanceStrategy E2E -------------------------

TEST(ExampleStrategiesTest, L2ImbalanceStrategyEndToEndL2Pipeline) {
  constexpr SymbolId kSymbol = 1;
  L2ImbalanceConfig config;
  config.symbol = kSymbol;
  config.depth = 5;
  config.entry_threshold = 0.6;
  config.exit_threshold = -0.6;
  config.order_qty = 100;
  config.max_position = 100;

  L2ImbalanceStrategy strategy(config);
  PortfolioConfig portfolio_config;
  portfolio_config.initial_cash = Px(100'000.0);
  portfolio_config.settlement_mode = SettlementMode::kTPlus0;
  portfolio_config.allow_short = false;

  L2Harness harness(strategy, portfolio_config, L2QueueConfig{});

  // Strong bid imbalance: (1500 + 500) vs (200 + 100) = 2000/2300 -> 0.739.
  const BookSnapshotEvent buy_book = MakeBook(
      kSymbol, 1'000, {{Px(10.00), 1500}, {Px(9.99), 500}},
      {{Px(10.01), 200}, {Px(10.02), 100}});
  // Strong ask imbalance: (120 + 50) vs (1500 + 500) = 170/2170 -> -0.843.
  const BookSnapshotEvent sell_book = MakeBook(
      kSymbol, 2'000, {{Px(10.00), 120}, {Px(9.99), 50}},
      {{Px(10.01), 1500}, {Px(10.02), 500}});

  harness.ProcessBook(buy_book, 1'000);
  harness.ProcessTrade(
      MakeTrade(kSymbol, 1'500, Px(10.01), 50), 1'500);
  harness.ProcessBook(sell_book, 2'000);
  harness.ProcessTrade(
      MakeTrade(kSymbol, 2'500, Px(10.00), 80), 2'500);

  EXPECT_NEAR(strategy.LastImbalance(), -1830.0 / 2170.0, 1e-12);
  EXPECT_EQ(strategy.BuySignals(), 1u);
  EXPECT_EQ(strategy.SellSignals(), 1u);
  EXPECT_EQ(strategy.NetPosition(), 0);
  EXPECT_TRUE(harness.Ok());
  EXPECT_EQ(harness.RestingOrderCount(), 0u);
  EXPECT_EQ(harness.Portfolio().TotalQty(kSymbol), 0);

  ASSERT_EQ(harness.Fills().size(), 2u);
  const FillEvent& buy_fill = harness.Fills()[0];
  EXPECT_EQ(buy_fill.side, Side::kBuy);
  // Crossing kLimit at best ask takes liquidity immediately in L2QueueMatcher.
  EXPECT_EQ(buy_fill.fill_price, Px(10.01));
  EXPECT_EQ(buy_fill.fill_qty, 100);
  EXPECT_EQ(buy_fill.ts_ns, 1'000u);

  const FillEvent& sell_fill = harness.Fills()[1];
  EXPECT_EQ(sell_fill.side, Side::kSell);
  // Crossing kLimit at best bid takes liquidity immediately in L2QueueMatcher.
  EXPECT_EQ(sell_fill.fill_price, Px(10.00));
  EXPECT_EQ(sell_fill.fill_qty, 100);
  EXPECT_EQ(sell_fill.ts_ns, 2'000u);

  EXPECT_FALSE(harness.EquityCurve().empty());
  EXPECT_EQ(harness.EquityCurve().size(), 4u);

  const BacktestReport report = harness.BuildReport("l2_imbalance_e2e");
  EXPECT_EQ(report.equity_curve.size(), 4u);
  EXPECT_EQ(report.fills.size(), 2u);
  EXPECT_EQ(report.metrics.num_periods, 3u);
  ExpectFiniteMetrics(report.metrics);

  const Price final_equity = report.equity_curve.back().equity;
  EXPECT_EQ(harness.Portfolio().TotalEquity(), final_equity);

  const std::string summary = ReportExporter::FormatSummaryJson(report);
  EXPECT_FALSE(summary.empty());
  EXPECT_TRUE(IsValidJson(summary));
  const std::string expected_final_field =
      "\"final_equity_fixed\":" + std::to_string(final_equity) + ",";
  EXPECT_NE(summary.find(expected_final_field), std::string::npos);
  EXPECT_NE(summary.find("\"fills_count\":2"), std::string::npos);
}

// -------------------------- Invalid config safety -------------------------

TEST(ExampleStrategiesTest, DualMaInvalidConfigIsInert) {
  const std::vector<DualMaConfig> bad_configs = {
      DualMaConfig{1, 0, 5, 100},
      DualMaConfig{1, 3, 3, 100},
      DualMaConfig{1, 5, 3, 100},
      DualMaConfig{1, 3, 5, 0},
      DualMaConfig{1, 3, 5, -100},
  };
  const std::vector<double> closes = MakeCrossCloses();

  for (const DualMaConfig& config : bad_configs) {
    DualMaStrategy strategy(config);
    RecordingContext ctx;
    Price prev_close = 0;
    for (std::size_t i = 0; i < closes.size(); ++i) {
      ctx.now_ns = 1'000 + static_cast<TimestampNs>(i) * 1'000;
      const Price close = Px(closes[i]);
      strategy.OnBar(
          MakeBarFromCloses(1, ctx.now_ns, prev_close, close, 10'000), ctx);
      prev_close = close;
    }
    EXPECT_TRUE(ctx.requests.empty());
    EXPECT_EQ(strategy.SignalsGenerated(), 0u);
    EXPECT_EQ(strategy.GoldenCrossCount(), 0u);
    EXPECT_EQ(strategy.DeathCrossCount(), 0u);
    EXPECT_EQ(strategy.NetPosition(), 0);
  }
}

TEST(ExampleStrategiesTest, DualMaIgnoresOtherSymbolsAndNonPositiveCloses) {
  DualMaStrategy strategy(DualMaConfig{1, 3, 5, 100});
  RecordingContext ctx;

  const std::vector<double> closes = MakeCrossCloses();
  Price prev_close = 0;
  for (std::size_t i = 0; i < closes.size(); ++i) {
    const TimestampNs ts = 1'000 + static_cast<TimestampNs>(i) * 1'000;
    const Price close = Px(closes[i]);
    strategy.OnBar(MakeBarFromCloses(2, ts, prev_close, close, 10'000), ctx);
    prev_close = close;
  }
  EXPECT_TRUE(ctx.requests.empty());
  EXPECT_EQ(strategy.GoldenCrossCount(), 0u);
  EXPECT_EQ(strategy.DeathCrossCount(), 0u);

  for (std::size_t i = 0; i < 10; ++i) {
    const TimestampNs ts = 100'000 + static_cast<TimestampNs>(i) * 1'000;
    const Price bad_close = (i % 2 == 0) ? 0 : -Px(10.0);
    strategy.OnBar(
        MakeBar(1, ts, Px(10.0), Px(10.5), Px(9.5), bad_close, 10'000), ctx);
  }
  EXPECT_TRUE(ctx.requests.empty());
  EXPECT_EQ(strategy.GoldenCrossCount(), 0u);
  EXPECT_EQ(strategy.DeathCrossCount(), 0u);
  EXPECT_EQ(strategy.NetPosition(), 0);
}

TEST(ExampleStrategiesTest, L2ImbalanceInvalidBooksAreSafe) {
  L2ImbalanceStrategy strategy(L2ImbalanceConfig{1, 5, 0.6, -0.6, 100, 100});
  RecordingContext ctx;

  // Empty book.
  BookSnapshotEvent empty;
  empty.symbol = 1;
  empty.ts_ns = 1'000;
  strategy.OnBook(empty, ctx);
  EXPECT_EQ(strategy.LastImbalance(), 0.0);

  // Missing ask side.
  const BookSnapshotEvent bids_only = MakeBook(
      1, 2'000, {{Px(10.00), 1000}}, {});
  strategy.OnBook(bids_only, ctx);
  EXPECT_EQ(strategy.LastImbalance(), 0.0);

  // Non-positive best bid price.
  BookSnapshotEvent bad_bid;
  bad_bid.symbol = 1;
  bad_bid.ts_ns = 3'000;
  bad_bid.bids[0] = BookLevel{0, 1000};
  bad_bid.bid_count = 1;
  bad_bid.asks[0] = BookLevel{Px(10.01), 100};
  bad_bid.ask_count = 1;
  strategy.OnBook(bad_bid, ctx);
  EXPECT_EQ(strategy.LastImbalance(), 0.0);

  // Non-positive best ask price.
  BookSnapshotEvent bad_ask;
  bad_ask.symbol = 1;
  bad_ask.ts_ns = 4'000;
  bad_ask.bids[0] = BookLevel{Px(10.00), 1000};
  bad_ask.bid_count = 1;
  bad_ask.asks[0] = BookLevel{-Px(10.0), 100};
  bad_ask.ask_count = 1;
  strategy.OnBook(bad_ask, ctx);
  EXPECT_EQ(strategy.LastImbalance(), 0.0);

  // Zero best quantity on one side.
  const BookSnapshotEvent zero_best_qty = MakeBook(
      1, 5'000, {{Px(10.00), 1000}}, {{Px(10.01), 0}});
  strategy.OnBook(zero_best_qty, ctx);
  EXPECT_EQ(strategy.LastImbalance(), 0.0);

  // Zero total quantity.
  const BookSnapshotEvent zero_total = MakeBook(
      1, 6'000, {{Px(10.00), 0}}, {{Px(10.01), 0}});
  strategy.OnBook(zero_total, ctx);
  EXPECT_EQ(strategy.LastImbalance(), 0.0);

  // Other symbol with a strong imbalance is ignored.
  const BookSnapshotEvent other_symbol = MakeBook(
      2, 7'000, {{Px(10.00), 5000}}, {{Px(10.01), 100}});
  strategy.OnBook(other_symbol, ctx);
  EXPECT_EQ(strategy.LastImbalance(), 0.0);

  EXPECT_TRUE(ctx.requests.empty());
  EXPECT_EQ(strategy.BuySignals(), 0u);
  EXPECT_EQ(strategy.SellSignals(), 0u);
  EXPECT_EQ(strategy.NetPosition(), 0);
}

TEST(ExampleStrategiesTest, L2ImbalanceDepthClampAndVolumeSummation) {
  // depth = 0 clamps to 1: top bid 100 vs top ask 100 => imbalance 0.
  L2ImbalanceStrategy shallow(L2ImbalanceConfig{1, 0, 0.6, -0.6, 100, 100});
  RecordingContext shallow_ctx;
  const BookSnapshotEvent book = MakeBook(
      1, 1'000, {{Px(10.00), 100}, {Px(9.99), 900}},
      {{Px(10.01), 100}, {Px(10.02), 100}});
  shallow.OnBook(book, shallow_ctx);
  EXPECT_EQ(shallow.LastImbalance(), 0.0);
  EXPECT_TRUE(shallow_ctx.requests.empty());

  // depth = 5 sums both levels: 1000 vs 200 => 800/1200 = 2/3.
  L2ImbalanceStrategy deep(L2ImbalanceConfig{1, 5, 0.6, -0.6, 100, 100});
  RecordingContext deep_ctx;
  deep_ctx.now_ns = 1'000;
  deep.OnBook(book, deep_ctx);
  EXPECT_NEAR(deep.LastImbalance(), 2.0 / 3.0, 1e-12);
  ASSERT_EQ(deep_ctx.requests.size(), 1u);
  EXPECT_EQ(deep_ctx.requests[0].symbol, 1u);
  EXPECT_EQ(deep_ctx.requests[0].side, Side::kBuy);
  EXPECT_EQ(deep_ctx.requests[0].order_type, OrderType::kLimit);
  EXPECT_EQ(deep_ctx.requests[0].price, Px(10.01));
  EXPECT_EQ(deep_ctx.requests[0].qty, 100);
  EXPECT_EQ(deep.BuySignals(), 1u);

  // depth = 100 clamps to kMaxBookDepth; ask_count > 10 must not read past
  // the fixed 10-level book arrays.
  L2ImbalanceStrategy capped(
      L2ImbalanceConfig{1, 100, 0.6, -0.6, 100, 100});
  RecordingContext capped_ctx;
  BookSnapshotEvent wide;
  wide.symbol = 1;
  wide.ts_ns = 2'000;
  wide.bids[0] = BookLevel{Px(10.00), 1000};
  wide.bid_count = 1;
  for (std::size_t i = 0; i < kMaxBookDepth; ++i) {
    wide.asks[i] =
        BookLevel{Px(10.01 + 0.01 * static_cast<double>(i)), 100};
  }
  wide.ask_count = 15;
  capped.OnBook(wide, capped_ctx);
  EXPECT_EQ(capped.LastImbalance(), 0.0);
  EXPECT_TRUE(capped_ctx.requests.empty());

  // Levels with non-positive price are skipped from the volume sums.
  L2ImbalanceStrategy skip(L2ImbalanceConfig{1, 5, 0.6, -0.6, 100, 100});
  RecordingContext skip_ctx;
  BookSnapshotEvent dirty;
  dirty.symbol = 1;
  dirty.ts_ns = 3'000;
  dirty.bids[0] = BookLevel{Px(10.00), 100};
  dirty.bids[1] = BookLevel{0, 900};
  dirty.bid_count = 2;
  dirty.asks[0] = BookLevel{Px(10.01), 100};
  dirty.asks[1] = BookLevel{Px(10.02), 100};
  dirty.ask_count = 2;
  skip.OnBook(dirty, skip_ctx);
  EXPECT_NEAR(skip.LastImbalance(), -100.0 / 300.0, 1e-12);
  EXPECT_TRUE(skip_ctx.requests.empty());
}

}  // namespace
