#include "algo/execution_metrics.h"

#include <cmath>
#include <limits>

namespace algo {
namespace {

constexpr long double kBpsScale = 10000.0L;

long double SideSign(Side side) noexcept {
  return side == Side::kBuy ? 1.0L : -1.0L;
}

}  // namespace

ExecutionMetrics::ExecutionMetrics(Side side, Qty total_qty) noexcept
    : side_(side), total_qty_(total_qty) {}

double ExecutionMetrics::ComputeSlippageBps(Side side, double avg_fill_price,
                                            double benchmark_price) noexcept {
  if (!std::isfinite(avg_fill_price) || !std::isfinite(benchmark_price) ||
      avg_fill_price <= 0.0 || benchmark_price <= 0.0) {
    return 0.0;
  }
  const long double avg = static_cast<long double>(avg_fill_price);
  const long double benchmark = static_cast<long double>(benchmark_price);
  const long double bps =
      SideSign(side) * (avg - benchmark) / benchmark * kBpsScale;
  return std::isfinite(bps) ? static_cast<double>(bps) : 0.0;
}

void ExecutionMetrics::SetArrivalPrice(const MarketSnapshot& snapshot) noexcept {
  if (arrival_price_ > 0.0L) {
    return;
  }
  if (snapshot.valid && snapshot.best_bid > 0 && snapshot.best_ask > 0 &&
      snapshot.best_bid <= snapshot.best_ask) {
    const long double bid = static_cast<long double>(snapshot.best_bid);
    const long double ask = static_cast<long double>(snapshot.best_ask);
    arrival_price_ = bid + (ask - bid) / 2.0L;
    return;
  }
  if (snapshot.reference_price > 0) {
    arrival_price_ = static_cast<long double>(snapshot.reference_price);
    return;
  }
  if (snapshot.valid && snapshot.best_bid > 0 && snapshot.best_ask <= 0) {
    arrival_price_ = static_cast<long double>(snapshot.best_bid);
    return;
  }
  if (snapshot.valid && snapshot.best_ask > 0 && snapshot.best_bid <= 0) {
    arrival_price_ = static_cast<long double>(snapshot.best_ask);
  }
}

void ExecutionMetrics::SetArrivalPrice(Price arrival_price) noexcept {
  if (arrival_price_ <= 0.0L && arrival_price > 0) {
    arrival_price_ = static_cast<long double>(arrival_price);
  }
}

void ExecutionMetrics::RecordFill(Price exec_price, Qty exec_qty) noexcept {
  if (exec_price <= 0 || exec_qty <= 0) {
    return;
  }
  constexpr Qty kMax = std::numeric_limits<Qty>::max();
  const Qty accepted =
      (exec_qty > kMax - filled_qty_) ? (kMax - filled_qty_) : exec_qty;
  if (accepted <= 0) {
    return;
  }
  filled_qty_ += accepted;
  fill_notional_ += static_cast<long double>(exec_price) *
                    static_cast<long double>(accepted);
}

void ExecutionMetrics::RecordMarketTrade(Price price, Qty volume) noexcept {
  if (price <= 0 || volume <= 0) {
    return;
  }
  constexpr Qty kMax = std::numeric_limits<Qty>::max();
  const Qty accepted =
      (volume > kMax - market_volume_) ? (kMax - market_volume_) : volume;
  if (accepted <= 0) {
    return;
  }
  market_volume_ += accepted;
  market_notional_ +=
      static_cast<long double>(price) * static_cast<long double>(accepted);
}

void ExecutionMetrics::SetClosePrice(Price close_price) noexcept {
  if (close_price > 0) {
    close_price_ = close_price;
  }
}

void ExecutionMetrics::Reset() noexcept {
  filled_qty_ = 0;
  fill_notional_ = 0.0L;
  market_volume_ = 0;
  market_notional_ = 0.0L;
  arrival_price_ = 0.0L;
  close_price_ = 0;
}

double ExecutionMetrics::ArrivalPrice() const noexcept {
  return arrival_price_ > 0.0L ? static_cast<double>(arrival_price_) : 0.0;
}

double ExecutionMetrics::MarketVwap() const noexcept {
  if (market_volume_ <= 0) {
    return 0.0;
  }
  return static_cast<double>(market_notional_ /
                             static_cast<long double>(market_volume_));
}

double ExecutionMetrics::AvgFillPrice() const noexcept {
  if (filled_qty_ <= 0) {
    return 0.0;
  }
  return static_cast<double>(fill_notional_ /
                             static_cast<long double>(filled_qty_));
}

TcaSnapshot ExecutionMetrics::Compute() const noexcept {
  TcaSnapshot out;
  out.filled_qty = filled_qty_;
  out.total_qty = total_qty_;

  const long double total_qty_ld = static_cast<long double>(total_qty_);
  const long double filled_qty_ld = static_cast<long double>(filled_qty_);

  if (total_qty_ > 0) {
    out.fill_rate = static_cast<double>(filled_qty_ld / total_qty_ld);
  }
  if (filled_qty_ > 0) {
    out.avg_fill_price =
        static_cast<double>(fill_notional_ / filled_qty_ld);
  }
  if (arrival_price_ > 0.0L) {
    out.arrival_price = static_cast<double>(arrival_price_);
  }
  if (market_volume_ > 0) {
    out.market_vwap = static_cast<double>(
        market_notional_ / static_cast<long double>(market_volume_));
  }

  const long double sign = SideSign(side_);
  const long double avg_fill_ld =
      filled_qty_ > 0 ? fill_notional_ / filled_qty_ld : 0.0L;

  long double arrival_slippage_ld = 0.0L;
  if (filled_qty_ > 0 && arrival_price_ > 0.0L) {
    arrival_slippage_ld = sign * (avg_fill_ld - arrival_price_) /
                          arrival_price_ * kBpsScale;
    out.has_arrival_slippage = true;
    out.arrival_slippage_bps = static_cast<double>(arrival_slippage_ld);
  }

  if (filled_qty_ > 0 && market_volume_ > 0) {
    const long double market_vwap_ld =
        market_notional_ / static_cast<long double>(market_volume_);
    if (market_vwap_ld > 0.0L) {
      out.has_vwap_slippage = true;
      out.vwap_slippage_bps = static_cast<double>(
          sign * (avg_fill_ld - market_vwap_ld) / market_vwap_ld * kBpsScale);
    }
  }

  if (filled_qty_ > 0 && arrival_price_ > 0.0L && total_qty_ > 0) {
    out.has_implementation_shortfall = true;
    const long double filled_fraction = filled_qty_ld / total_qty_ld;
    const long double exec_bps = filled_fraction * arrival_slippage_ld;

    const Qty unfilled_qty =
        total_qty_ > filled_qty_ ? total_qty_ - filled_qty_ : 0;
    long double opp_bps = 0.0L;
    long double opp_notional = 0.0L;
    if (unfilled_qty > 0 && close_price_ > 0) {
      const long double close_ld = static_cast<long double>(close_price_);
      const long double unfilled_ld = static_cast<long double>(unfilled_qty);
      opp_bps = (unfilled_ld / total_qty_ld) * sign *
                (close_ld - arrival_price_) / arrival_price_ * kBpsScale;
      opp_notional = sign * (close_ld - arrival_price_) * unfilled_ld;
    }

    const long double exec_notional =
        sign * (fill_notional_ - arrival_price_ * filled_qty_ld);

    out.is_execution_bps = static_cast<double>(exec_bps);
    out.is_opportunity_bps = static_cast<double>(opp_bps);
    out.is_total_bps = static_cast<double>(exec_bps + opp_bps);
    out.is_cost_notional = static_cast<double>(exec_notional + opp_notional);
  }

  return out;
}

}  // namespace algo
