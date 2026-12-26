#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>

#include "backtest/events.h"
#include "backtest/strategy.h"
#include "trading_common/types.h"

namespace backtest::examples {

namespace detail {

__extension__ using Int128 = __int128;

}  // namespace detail

struct L2ImbalanceConfig {
  trading::SymbolId symbol{0};
  // Clamped to [1, kMaxBookDepth] by the strategy constructor.
  std::size_t depth{5};
  // imbalance = (bid_qty - ask_qty) / (bid_qty + ask_qty).
  double entry_threshold{0.6};
  double exit_threshold{-0.6};
  trading::Qty order_qty{100};
  trading::Qty max_position{100};
};

// Header-only top-of-book imbalance example strategy driven by
// BookSnapshotEvent, designed to exercise the L2QueueMatcher taker path.
//
// For a valid book the strategy sums top-`depth` bid/ask quantities in
// 128-bit arithmetic and computes imbalance over the combined depth. A zero
// total yields imbalance 0.0. Invalid books (missing side, non-positive best
// prices or best quantities) reset the last imbalance and emit no signal.
//
// Signal rules:
//   - Buy when imbalance >= entry_threshold, net_position + order_qty <=
//     max_position, and no order is pending. The limit price is the best ask,
//     so it crosses immediately and sweeps the ask side as a Taker in
//     L2QueueMatcher::ProcessNewOrder.
//   - Sell when imbalance <= exit_threshold, net_position >= order_qty, and
//     no order is pending. The limit price is the best bid, crossing as a
//     Taker against the bid side.
class L2ImbalanceStrategy final : public IStrategy {
 public:
  explicit L2ImbalanceStrategy(L2ImbalanceConfig config = {})
      : config_(config) {
    if (config_.depth < 1) {
      config_.depth = 1;
    }
    if (config_.depth > kMaxBookDepth) {
      config_.depth = kMaxBookDepth;
    }
  }

  void OnBook(const BookSnapshotEvent& book, IStrategyContext& ctx) override {
    if (!HasValidConfig()) {
      return;
    }
    if (book.symbol != config_.symbol) {
      return;
    }
    const std::size_t bid_levels = std::min<std::size_t>(
        std::min<std::size_t>(
            static_cast<std::size_t>(book.bid_count), kMaxBookDepth),
        config_.depth);
    const std::size_t ask_levels = std::min<std::size_t>(
        std::min<std::size_t>(
            static_cast<std::size_t>(book.ask_count), kMaxBookDepth),
        config_.depth);
    if (bid_levels == 0 || ask_levels == 0) {
      last_imbalance_ = 0.0;
      return;
    }

    const BookLevel best_bid = book.bids[0];
    const BookLevel best_ask = book.asks[0];
    if (best_bid.price <= 0 || best_ask.price <= 0 ||
        best_bid.qty <= 0 || best_ask.qty <= 0 ||
        best_bid.price >= best_ask.price) {
      last_imbalance_ = 0.0;
      return;
    }

    detail::Int128 bid_volume = 0;
    for (std::size_t i = 0; i < bid_levels; ++i) {
      const BookLevel& level = book.bids[i];
      if (level.price > 0 && level.qty > 0) {
        bid_volume += static_cast<detail::Int128>(level.qty);
      }
    }
    detail::Int128 ask_volume = 0;
    for (std::size_t i = 0; i < ask_levels; ++i) {
      const BookLevel& level = book.asks[i];
      if (level.price > 0 && level.qty > 0) {
        ask_volume += static_cast<detail::Int128>(level.qty);
      }
    }

    const detail::Int128 total = bid_volume + ask_volume;
    double imbalance = 0.0;
    if (total > 0) {
      imbalance = static_cast<double>(bid_volume - ask_volume) /
                  static_cast<double>(total);
    }
    last_imbalance_ = imbalance;

    if (pending_order_id_ != 0 || total == 0) {
      return;
    }

    if (imbalance >= config_.entry_threshold &&
        static_cast<detail::Int128>(net_position_) +
                static_cast<detail::Int128>(config_.order_qty) <=
            static_cast<detail::Int128>(config_.max_position)) {
      SubmitSignal(trading::Side::kBuy, best_ask.price, ctx);
      return;
    }
    if (imbalance <= config_.exit_threshold &&
        net_position_ >= config_.order_qty) {
      SubmitSignal(trading::Side::kSell, best_bid.price, ctx);
    }
  }

  void OnOrderUpdate(const OrderUpdateEvent& update,
                     IStrategyContext& /*ctx*/) override {
    if (pending_order_id_ == 0) {
      return;
    }
    if (update.client_order_id != pending_order_id_) {
      return;
    }
    if (update.status == OrderStatus::kFilled ||
        update.status == OrderStatus::kCancelled ||
        update.status == OrderStatus::kRejected) {
      pending_order_id_ = 0;
    }
  }

  void OnFill(const FillEvent& fill, IStrategyContext& /*ctx*/) override {
    if (fill.symbol != config_.symbol) {
      return;
    }
    if (fill.side == trading::Side::kBuy) {
      net_position_ += fill.fill_qty;
    } else if (fill.side == trading::Side::kSell) {
      net_position_ -= fill.fill_qty;
    }
  }

  double LastImbalance() const noexcept { return last_imbalance_; }
  std::size_t BuySignals() const noexcept { return buy_signals_; }
  std::size_t SellSignals() const noexcept { return sell_signals_; }
  trading::Qty NetPosition() const noexcept { return net_position_; }

 private:
  bool HasValidConfig() const noexcept {
    return std::isfinite(config_.entry_threshold) &&
           std::isfinite(config_.exit_threshold) &&
           config_.entry_threshold > config_.exit_threshold &&
           config_.order_qty > 0;
  }

  void SubmitSignal(trading::Side side, trading::Price price,
                    IStrategyContext& ctx) {
    OrderRequest req;
    req.symbol = config_.symbol;
    req.side = side;
    req.order_type = trading::OrderType::kLimit;
    req.price = price;
    req.qty = config_.order_qty;
    req.submit_ts_ns = ctx.NowNs();
    if (side == trading::Side::kBuy) {
      ++buy_signals_;
    } else {
      ++sell_signals_;
    }
    const trading::OrderId id = ctx.SubmitOrder(req);
    if (id != 0) {
      pending_order_id_ = id;
    }
  }

  L2ImbalanceConfig config_{};
  trading::Qty net_position_{0};
  trading::OrderId pending_order_id_{0};
  double last_imbalance_{0.0};
  std::size_t buy_signals_{0};
  std::size_t sell_signals_{0};
};

}  // namespace backtest::examples
