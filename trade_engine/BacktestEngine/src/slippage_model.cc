#include "backtest/slippage_model.h"

#include <cmath>
#include <limits>

namespace backtest {
namespace {

constexpr double kDefaultMaxSlippageBps = 100.0;
constexpr double kBpsScale = 10'000.0;

// Maps NaN/negative to fallback; preserves +inf so it saturates at the cap.
double SanitizeMagnitude(double value, double fallback) noexcept {
  if (std::isnan(value) || value < 0.0) {
    return fallback;
  }
  return value;
}

double ClampFraction(double fraction, double max_fraction) noexcept {
  if (!(fraction > 0.0)) {
    return 0.0;
  }
  if (!std::isfinite(fraction)) {
    return max_fraction;
  }
  return fraction > max_fraction ? max_fraction : fraction;
}

// Absorbs binary floating-point drift so exact tick multiples (e.g. 10.25
// yuan at a 2.5% fraction) do not round an extra tick due to a 1-ulp error.
long double SnapNearInteger(long double value) noexcept {
  const long double nearest = std::round(value);
  const long double relative = 1e-12L * std::fabs(value);
  const long double tolerance = relative < 1e-6L ? relative : 1e-6L;
  return std::fabs(value - nearest) <= tolerance ? nearest : value;
}

}  // namespace

double SlippageModel::ComputeSlippageFraction(
    const SlippageContext& ctx) const noexcept {
  double max_bps = config_.max_slippage_bps;
  if (!std::isfinite(max_bps) || max_bps < 0.0) {
    max_bps = kDefaultMaxSlippageBps;
  }
  const double max_fraction = max_bps / kBpsScale;

  switch (config_.mode) {
    case SlippageMode::kZero:
      return 0.0;
    case SlippageMode::kFixedBps: {
      const double bps = SanitizeMagnitude(config_.fixed_bps, 0.0);
      return ClampFraction(bps / kBpsScale, max_fraction);
    }
    case SlippageMode::kSqrtImpact: {
      if (ctx.adv <= 0) {
        return max_fraction;
      }
      if (ctx.order_qty <= 0) {
        return 0.0;
      }
      const double k = SanitizeMagnitude(config_.impact_coeff_k, 0.0);
      const double sigma = SanitizeMagnitude(ctx.sigma_bar, 0.0);
      if (k == 0.0 || sigma == 0.0) {
        return 0.0;
      }
      const double ratio =
          static_cast<double>(ctx.order_qty) / static_cast<double>(ctx.adv);
      const double raw = k * sigma * std::sqrt(ratio);
      if (!std::isfinite(raw)) {
        return max_fraction;
      }
      return ClampFraction(raw, max_fraction);
    }
  }
  return 0.0;
}

std::optional<trading::Price> SlippageModel::ApplySlippage(
    trading::Side side, trading::Price base_price,
    const SlippageContext& ctx) const noexcept {
  const trading::Price tick = config_.tick_size;
  if (base_price <= 0 || tick <= 0) {
    return std::nullopt;
  }

  const double fraction = ComputeSlippageFraction(ctx);
  if (!(fraction > 0.0)) {
    return base_price;
  }

  constexpr long double kMaxPrice =
      static_cast<long double>(std::numeric_limits<trading::Price>::max());
  const long double base = static_cast<long double>(base_price);
  const long double frac = static_cast<long double>(fraction);

  if (side == trading::Side::kBuy) {
    long double raw = SnapNearInteger(base * (1.0L + frac));
    raw = std::ceil(raw);
    if (!std::isfinite(raw)) {
      raw = kMaxPrice;
    }
    // Guarantee any positive slippage moves the buy price strictly up.
    if (raw < base + 1.0L) {
      raw = base + 1.0L;
    }
    if (raw >= kMaxPrice) {
      return CeilPriceToTick(
          std::numeric_limits<trading::Price>::max(), tick);
    }
    return CeilPriceToTick(static_cast<trading::Price>(raw), tick);
  }

  long double raw = SnapNearInteger(base * (1.0L - frac));
  raw = std::floor(raw);
  if (!std::isfinite(raw)) {
    raw = 0.0L;
  }
  // Guarantee any positive slippage moves the sell price strictly down.
  if (raw > base - 1.0L) {
    raw = base - 1.0L;
  }
  trading::Price aligned = 0;
  if (raw > 0.0L) {
    if (raw >= kMaxPrice) {
      aligned = FloorPriceToTick(
          std::numeric_limits<trading::Price>::max(), tick);
    } else {
      aligned = FloorPriceToTick(static_cast<trading::Price>(raw), tick);
    }
  }
  const trading::Price min_price = (base_price >= tick) ? tick : 1;
  if (aligned < min_price) {
    aligned = min_price;
  }
  return aligned;
}

}  // namespace backtest
