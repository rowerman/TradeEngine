#pragma once

#include <optional>

#include "backtest/events.h"
#include "backtest/fee_and_constraint.h"
#include "trading_common/types.h"

namespace backtest {

struct BarMatcherConfig {
  // In (0.0, 1.0]; cap bar fill qty = floor(bar.volume * max_participation).
  double max_participation{0.10};
};

struct BarMatchFill {
  trading::Price fill_price{0};
  trading::Qty fill_qty{0};
};

// Minimal order view consumed by BarMatcher.
struct BarMatcherOrder {
  trading::OrderId client_order_id{0};
  trading::SymbolId symbol{0};
  trading::Side side{trading::Side::kBuy};
  trading::OrderType order_type{trading::OrderType::kLimit};
  trading::Price limit_price{0};
  trading::Qty leaves_qty{0};
  TimestampNs submit_ts_ns{0};
  TimestampNs arrival_ts_ns{0};
};

class BarMatcher {
 public:
  explicit BarMatcher(BarMatcherConfig config = {}) noexcept
      : config_(config) {}

  const BarMatcherConfig& Config() const noexcept { return config_; }

  // floor(bar_volume * clamp(max_participation, [0, 1])); 0 for invalid input.
  static trading::Qty ComputeBarVolumeCap(
      trading::Qty bar_volume, double max_participation) noexcept;

  // Matches a single order against a subsequent bar (bar.ts_ns strictly
  // greater than order.submit_ts_ns and >= order.arrival_ts_ns). When
  // remaining_bar_cap is non-null it bounds this fill and is decremented by
  // the filled quantity. kIOC and kFOK are intentionally unsupported in Bar
  // mode and return std::nullopt because bar data cannot model intra-bar
  // taker/remaining-quantity semantics.
  std::optional<BarMatchFill> Match(const BarMatcherOrder& order,
                                    const BarEvent& bar,
                                    trading::Qty* remaining_bar_cap = nullptr)
      const noexcept;

 private:
  BarMatcherConfig config_{};
};

}  // namespace backtest
