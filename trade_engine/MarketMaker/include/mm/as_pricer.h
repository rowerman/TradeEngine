#pragma once

#include "trading_common/fixed_point.h"
#include "trading_common/types.h"

namespace mm {

// Overflow-safe tick rounding for fixed-point prices. Non-positive prices
// clamp to 0; a non-positive tick leaves positive prices unchanged.
// CeilPriceToTick saturates instead of overflowing: when rounding up would
// exceed INT64_MAX it rounds down to kMax - (kMax % tick), which is the
// largest tick-aligned price <= INT64_MAX.
trading::Price FloorPriceToTick(
    trading::Price price,
    trading::Price tick = trading::kPriceTick) noexcept;
trading::Price CeilPriceToTick(
    trading::Price price,
    trading::Price tick = trading::kPriceTick) noexcept;

struct AsPricerConfig {
  double gamma{1.0};                     // frozen default normalized risk aversion
  double kappa_rel{1500.0};              // frozen default O(10^3) relative order arrival intensity (1/fraction)
  double horizon_tau_sec{1.0};           // time horizon tau (seconds)
  double delta_min_bps{1.0};             // minimum half-spread in bps
  double delta_max_bps{500.0};           // maximum half-spread in bps (clamped to <= 0.5 fraction = 5000 bps)
  double max_reservation_exponent{0.5};  // clamp |q_norm * gamma * sigma_ret^2 * tau| before exp()
  trading::Qty max_abs_inventory{1000};  // Q_max for q_norm = clamp(q / Q_max, -1, 1)
  trading::Qty base_quote_qty{100};      // default per-side quote qty
  // Linearly taper the inventory-increasing side once |position| exceeds this
  // soft limit; clamped to [0, max_abs_inventory].
  trading::Qty soft_inventory_limit{700};
  // Minimum non-zero lot when tapering inside the hard limit (0 disables).
  trading::Qty min_quote_qty{1};
  trading::Price tick_size{trading::kPriceTick}; // default 100 (0.01 yuan)
  double max_safe_price{1e12};           // well below INT64_MAX / kPriceScale (~9.22e14)
};

struct AsQuoteOutput {
  double reservation_price{0.0};  // continuous r (yuan)
  double half_spread_rel{0.0};    // clamped delta_rel (fraction)
  double half_spread_bps{0.0};    // delta_rel * 10000
  double raw_bid{0.0};            // r * exp(-delta_rel)
  double raw_ask{0.0};            // r * exp(+delta_rel)
  trading::Price bid_price{0};    // fixed-point, strictly >= tick_size
  trading::Price ask_price{0};    // fixed-point, strictly > bid_price
  trading::Qty bid_qty{0};
  trading::Qty ask_qty{0};
  bool valid{false};
};

// Single-threaded, deterministic Avellaneda-Stoikov pricer using relative
// (bps / fraction) price dimensioning. No heap allocations occur.
class AvellanedaStoikovPricer {
 public:
  explicit AvellanedaStoikovPricer(AsPricerConfig config = {}) noexcept;

  AsQuoteOutput ComputeQuote(double fair_value_price, double variance_per_sec,
                             trading::Qty position,
                             double extra_spread_bps = 0.0,
                             trading::Qty non_terminal_bid_qty = 0,
                             trading::Qty non_terminal_ask_qty = 0) const noexcept;

  [[nodiscard]] const AsPricerConfig& config() const noexcept {
    return config_;
  }

 private:
  AsPricerConfig config_;
};

}  // namespace mm
