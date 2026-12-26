#pragma once

#include <algorithm>
#include <cstddef>
#include <deque>

#include "backtest/events.h"
#include "backtest/strategy.h"
#include "trading_common/types.h"

namespace backtest::examples {

namespace detail {

__extension__ using Int128 = __int128;

}  // namespace detail

struct DualMaConfig {
  trading::SymbolId symbol{0};
  std::size_t short_window{3};
  std::size_t long_window{5};
  trading::Qty order_qty{100};
};

// Header-only dual moving-average example strategy driven by BarEvent.
//
// On each valid close for config_.symbol it maintains the trailing
// long_window closes and detects exact (cross-multiplied, no floating point)
// moving-average crossovers:
//   - golden cross: prev_short <= prev_long && curr_short > curr_long
//   - death cross:  prev_short >= prev_long && curr_short < curr_long
// It buys at the triggering bar close when flat and sells at the bar close
// when long, ignoring signals while an order is pending or the inventory
// condition is not met. Invalid configs (zero short window, long_window <=
// short_window, non-positive order_qty) turn the strategy into an inert no-op.
class DualMaStrategy final : public IStrategy {
 public:
  explicit DualMaStrategy(DualMaConfig config = {}) : config_(config) {}

  void OnBar(const BarEvent& bar, IStrategyContext& ctx) override {
    if (!HasValidConfig()) {
      return;
    }
    if (bar.symbol != config_.symbol) {
      return;
    }
    if (bar.close <= 0) {
      return;
    }

    const bool had_previous_window =
        closes_.size() >= config_.long_window;
    bool prev_short_le_long = false;
    bool prev_short_ge_long = false;
    if (had_previous_window) {
      const detail::Int128 prev_short_sum = SumLast(config_.short_window);
      const detail::Int128 prev_long_sum = SumLast(config_.long_window);
      const detail::Int128 lhs =
          prev_short_sum * static_cast<detail::Int128>(config_.long_window);
      const detail::Int128 rhs =
          prev_long_sum * static_cast<detail::Int128>(config_.short_window);
      prev_short_le_long = lhs <= rhs;
      prev_short_ge_long = lhs >= rhs;
    }

    closes_.push_back(bar.close);
    if (closes_.size() > config_.long_window) {
      closes_.pop_front();
    }
    if (!had_previous_window) {
      return;
    }

    const detail::Int128 curr_short_sum = SumLast(config_.short_window);
    const detail::Int128 curr_long_sum = SumLast(config_.long_window);
    const detail::Int128 curr_lhs =
        curr_short_sum * static_cast<detail::Int128>(config_.long_window);
    const detail::Int128 curr_rhs =
        curr_long_sum * static_cast<detail::Int128>(config_.short_window);

    if (prev_short_le_long && curr_lhs > curr_rhs) {
      ++golden_cross_count_;
      if (pending_order_id_ != 0 || net_position_ > 0) {
        return;
      }
      SubmitSignal(trading::Side::kBuy, bar.close, ctx);
    } else if (prev_short_ge_long && curr_lhs < curr_rhs) {
      ++death_cross_count_;
      if (pending_order_id_ != 0 || net_position_ <= 0) {
        return;
      }
      SubmitSignal(trading::Side::kSell, bar.close, ctx);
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

  std::size_t SignalsGenerated() const noexcept {
    return signals_generated_;
  }
  std::size_t GoldenCrossCount() const noexcept {
    return golden_cross_count_;
  }
  std::size_t DeathCrossCount() const noexcept {
    return death_cross_count_;
  }
  trading::Qty NetPosition() const noexcept { return net_position_; }

 private:
  bool HasValidConfig() const noexcept {
    return config_.short_window > 0 &&
           config_.long_window > config_.short_window &&
           config_.order_qty > 0;
  }

  // Sum of the trailing `count` closes, evaluated exactly in 128-bit.
  detail::Int128 SumLast(std::size_t count) const noexcept {
    detail::Int128 sum = 0;
    std::size_t taken = 0;
    for (auto it = closes_.rbegin();
         it != closes_.rend() && taken < count; ++it, ++taken) {
      sum += static_cast<detail::Int128>(*it);
    }
    return sum;
  }

  void SubmitSignal(trading::Side side, trading::Price price,
                    IStrategyContext& ctx) {
    OrderRequest req;
    req.symbol = config_.symbol;
    req.side = side;
    req.order_type = trading::OrderType::kLimit;
    req.price = price;
    req.qty = side == trading::Side::kSell
                  ? std::min(config_.order_qty, net_position_)
                  : config_.order_qty;
    req.submit_ts_ns = ctx.NowNs();
    ++signals_generated_;
    const trading::OrderId id = ctx.SubmitOrder(req);
    if (id != 0) {
      pending_order_id_ = id;
    }
  }

  DualMaConfig config_{};
  std::deque<trading::Price> closes_{};
  trading::Qty net_position_{0};
  trading::OrderId pending_order_id_{0};
  std::size_t signals_generated_{0};
  std::size_t golden_cross_count_{0};
  std::size_t death_cross_count_{0};
};

}  // namespace backtest::examples
