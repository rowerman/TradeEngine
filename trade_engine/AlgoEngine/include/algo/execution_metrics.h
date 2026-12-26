#pragma once

#include "algo/types.h"

namespace algo {

// Real-time transaction cost analysis (TCA) snapshot.
//
// Sign convention (unified across every bps / notional field):
//   POSITIVE = adverse cost / slippage (worse than benchmark)
//   NEGATIVE = price improvement / gain (better than benchmark)
//
//   Buy:  slippage_bps = (avg_fill - benchmark) / benchmark * 10000
//   Sell: slippage_bps = (benchmark - avg_fill) / benchmark * 10000
//
// Implementation Shortfall (IS) decomposition relative to arrival_price:
//   side_sign            = +1.0 for kBuy, -1.0 for kSell
//   filled_fraction      = filled_qty / total_qty
//   unfilled_qty         = max(0, total_qty - filled_qty)
//   arrival_slippage_bps = side_sign * (avg_fill - arrival) / arrival * 1e4
//   is_execution_bps     = filled_fraction * arrival_slippage_bps
//   is_opportunity_bps   = (unfilled_qty / total_qty) * side_sign *
//                          (close_price - arrival) / arrival * 1e4
//                          (only when close_price > 0 && unfilled_qty > 0;
//                           otherwise 0.0)
//   is_total_bps         = is_execution_bps + is_opportunity_bps
//   is_cost_notional     = side_sign * (avg_fill - arrival) * filled_qty
//                        + side_sign * (close_price - arrival) * unfilled_qty
//                          (second term only when close_price > 0)
//
// Units:
//   - avg_fill_price / arrival_price / market_vwap are in fixed-point Price
//     units (same scale as scheduling inputs, kPriceScale = 10'000 tick units).
//   - is_cost_notional is a signed shortfall in fixed-point Price * Qty units
//     (same scale as exec_price * exec_qty); divide by kPriceScale to express
//     it in currency (RMB) units.
//
// With no close_price supplied, is_total_bps reduces to the weighted filled
// shortfall filled_fraction * arrival_slippage_bps (equal to
// arrival_slippage_bps on a full fill). All IS fields are 0.0 and
// has_implementation_shortfall is false unless filled_qty > 0, total_qty > 0
// and arrival_price > 0.
struct TcaSnapshot {
  Qty filled_qty{0};
  Qty total_qty{0};
  double fill_rate{0.0};  // total_qty > 0 ? filled_qty / total_qty : 0.0
  double avg_fill_price{0.0};   // fixed-point Price units; 0.0 if no fills
  double arrival_price{0.0};    // effective benchmark; 0.0 if unavailable
  double market_vwap{0.0};      // cumulative market VWAP; 0.0 if unavailable
  bool has_arrival_slippage{false};
  double arrival_slippage_bps{0.0};
  bool has_vwap_slippage{false};
  double vwap_slippage_bps{0.0};
  bool has_implementation_shortfall{false};
  double is_total_bps{0.0};
  double is_execution_bps{0.0};
  double is_opportunity_bps{0.0};
  double is_cost_notional{0.0};
};

// Accumulates fills and market trades for one parent order and produces TCA
// snapshots. All state transitions and Compute() are noexcept and do not
// allocate.
class ExecutionMetrics {
 public:
  explicit ExecutionMetrics(Side side, Qty total_qty = 0) noexcept;

  // Returns side_sign * (avg_fill_price - benchmark_price) / benchmark_price
  // * 10000, computed in long double. Returns 0.0 when either price is
  // non-positive or non-finite.
  static double ComputeSlippageBps(Side side, double avg_fill_price,
                                   double benchmark_price) noexcept;

  // Freezes the arrival benchmark at the first valid call (idempotent once
  // set). Resolution order:
  //   1. valid two-sided book (0 < best_bid <= best_ask):
  //        mid = best_bid + (best_ask - best_bid) / 2
  //   2. reference_price > 0 (prev close / auction reference; works even
  //      when the snapshot is invalid or the book is one-sided)
  //   3. valid one-sided book with best_bid > 0 && best_ask <= 0
  //   4. valid one-sided book with best_ask > 0 && best_bid <= 0
  // Crossed books, invalid snapshots with reference_price <= 0, and
  // all-missing snapshots leave the arrival price unset.
  void SetArrivalPrice(const MarketSnapshot& snapshot) noexcept;
  void SetArrivalPrice(Price arrival_price) noexcept;

  // Non-positive inputs are ignored. Quantity accumulation saturates instead
  // of overflowing; notional is accumulated in long double.
  void RecordFill(Price exec_price, Qty exec_qty) noexcept;
  void RecordMarketTrade(Price price, Qty volume) noexcept;
  void SetClosePrice(Price close_price) noexcept;

  TcaSnapshot Compute() const noexcept;

  Side GetSide() const noexcept { return side_; }
  Qty TotalQty() const noexcept { return total_qty_; }
  Qty FilledQty() const noexcept { return filled_qty_; }
  double ArrivalPrice() const noexcept;
  double MarketVwap() const noexcept;
  double AvgFillPrice() const noexcept;

  // Clears fills, market trades, arrival and close prices; preserves side and
  // total_qty.
  void Reset() noexcept;

 private:
  Side side_;
  Qty total_qty_;
  Qty filled_qty_{0};
  long double fill_notional_{0.0L};
  Qty market_volume_{0};
  long double market_notional_{0.0L};
  long double arrival_price_{0.0L};
  Price close_price_{0};
};

}  // namespace algo
