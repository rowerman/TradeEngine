#include "bar_matcher.h"

#include <algorithm>
#include <cmath>

namespace backtest {

trading::Qty BarMatcher::ComputeBarVolumeCap(
    trading::Qty bar_volume, double max_participation) noexcept {
  if (bar_volume <= 0) {
    return 0;
  }
  if (std::isnan(max_participation) || max_participation <= 0.0) {
    return 0;
  }
  double participation = max_participation;
  if (participation > 1.0) {
    participation = 1.0;
  }
  const double raw =
      static_cast<double>(bar_volume) * participation;
  if (!(raw > 0.0)) {
    return 0;
  }
  if (raw >= static_cast<double>(bar_volume)) {
    return bar_volume;
  }
  const double floored = std::floor(raw);
  if (floored < 1.0) {
    return 0;
  }
  if (floored >= static_cast<double>(bar_volume)) {
    return bar_volume;
  }
  return static_cast<trading::Qty>(floored);
}

std::optional<BarMatchFill> BarMatcher::Match(
    const BarMatcherOrder& order, const BarEvent& bar,
    trading::Qty* remaining_bar_cap) const noexcept {
  if (order.symbol != bar.symbol) {
    return std::nullopt;
  }
  if (order.leaves_qty <= 0) {
    return std::nullopt;
  }
  if (order.side != trading::Side::kBuy &&
      order.side != trading::Side::kSell) {
    return std::nullopt;
  }
  if (order.order_type != trading::OrderType::kLimit &&
      order.order_type != trading::OrderType::kMarket) {
    return std::nullopt;
  }
  if (order.order_type == trading::OrderType::kLimit &&
      order.limit_price <= 0) {
    return std::nullopt;
  }
  if (bar.volume <= 0 || bar.open <= 0 || bar.high <= 0 || bar.low <= 0 ||
      bar.close <= 0) {
    return std::nullopt;
  }
  if (bar.high < std::max(bar.open, bar.close)) {
    return std::nullopt;
  }
  if (bar.low > std::min(bar.open, bar.close)) {
    return std::nullopt;
  }

  // Strict anti-lookahead: only strictly later bars may match this order.
  if (bar.ts_ns <= order.submit_ts_ns) {
    return std::nullopt;
  }
  if (bar.ts_ns < order.arrival_ts_ns) {
    return std::nullopt;
  }

  const PriceLimitBounds bounds{bar.limit_up, bar.limit_down};
  if (!CanOrderFillOnBar(order.side, bar.high, bar.low, bounds)) {
    return std::nullopt;
  }

  trading::Price fill_price = 0;
  if (order.order_type == trading::OrderType::kMarket) {
    fill_price = bar.open;
  } else if (order.side == trading::Side::kBuy) {
    if (bar.open <= order.limit_price) {
      fill_price = bar.open;
    } else if (bar.low <= order.limit_price) {
      fill_price = order.limit_price;
    } else {
      return std::nullopt;
    }
  } else {
    if (bar.open >= order.limit_price) {
      fill_price = bar.open;
    } else if (bar.high >= order.limit_price) {
      fill_price = order.limit_price;
    } else {
      return std::nullopt;
    }
  }
  if (fill_price <= 0) {
    return std::nullopt;
  }
  if (!IsExecPriceWithinLimits(fill_price, bounds)) {
    return std::nullopt;
  }

  const trading::Qty cap =
      ComputeBarVolumeCap(bar.volume, config_.max_participation);
  trading::Qty fill_qty = std::min(order.leaves_qty, cap);
  if (remaining_bar_cap != nullptr) {
    if (*remaining_bar_cap <= 0) {
      return std::nullopt;
    }
    fill_qty = std::min(fill_qty, *remaining_bar_cap);
  }
  if (fill_qty <= 0) {
    return std::nullopt;
  }
  if (remaining_bar_cap != nullptr) {
    *remaining_bar_cap -= fill_qty;
  }

  BarMatchFill fill;
  fill.fill_price = fill_price;
  fill.fill_qty = fill_qty;
  return fill;
}

}  // namespace backtest
