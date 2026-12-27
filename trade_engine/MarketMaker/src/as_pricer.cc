#include "mm/as_pricer.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace mm {
namespace {

constexpr double kMaxSafePriceCap = 1e14;
constexpr double kMaxDeltaBpsCap = 5000.0;
constexpr double kMaxReservationExponentCap = 50.0;

__extension__ typedef __int128 WideInt;

AsPricerConfig SanitizeConfig(AsPricerConfig config) noexcept {
  const AsPricerConfig defaults;
  if (!std::isfinite(config.gamma) || config.gamma <= 0.0) {
    config.gamma = defaults.gamma;
  }
  if (!std::isfinite(config.kappa_rel) || config.kappa_rel <= 0.0) {
    config.kappa_rel = defaults.kappa_rel;
  }
  if (!std::isfinite(config.horizon_tau_sec) ||
      config.horizon_tau_sec <= 0.0) {
    config.horizon_tau_sec = defaults.horizon_tau_sec;
  }
  if (!std::isfinite(config.delta_min_bps)) {
    config.delta_min_bps = defaults.delta_min_bps;
  } else {
    config.delta_min_bps = std::clamp(config.delta_min_bps, 0.0, kMaxDeltaBpsCap);
  }
  if (!std::isfinite(config.delta_max_bps)) {
    config.delta_max_bps = defaults.delta_max_bps;
  } else {
    config.delta_max_bps = std::clamp(config.delta_max_bps, 0.0, kMaxDeltaBpsCap);
  }
  config.delta_min_bps = std::min(config.delta_min_bps, config.delta_max_bps);
  if (!std::isfinite(config.max_reservation_exponent) ||
      config.max_reservation_exponent <= 0.0) {
    config.max_reservation_exponent = defaults.max_reservation_exponent;
  } else if (config.max_reservation_exponent > kMaxReservationExponentCap) {
    config.max_reservation_exponent = kMaxReservationExponentCap;
  }
  if (config.max_abs_inventory < 0) {
    config.max_abs_inventory = 0;
  }
  if (config.base_quote_qty < 0) {
    config.base_quote_qty = 0;
  }
  if (config.soft_inventory_limit < 0) {
    config.soft_inventory_limit = 0;
  }
  if (config.soft_inventory_limit > config.max_abs_inventory) {
    config.soft_inventory_limit = config.max_abs_inventory;
  }
  if (config.min_quote_qty < 0) {
    config.min_quote_qty = 0;
  }
  config.min_quote_qty = std::min(config.min_quote_qty, config.base_quote_qty);
  if (config.tick_size <= 0) {
    config.tick_size = defaults.tick_size;
  }
  if (!std::isfinite(config.max_safe_price) || config.max_safe_price <= 0.0) {
    config.max_safe_price = defaults.max_safe_price;
  } else if (config.max_safe_price > kMaxSafePriceCap) {
    config.max_safe_price = kMaxSafePriceCap;
  }
  return config;
}

}  // namespace

trading::Price FloorPriceToTick(trading::Price price,
                                trading::Price tick) noexcept {
  if (price <= 0) {
    return 0;
  }
  if (tick <= 0) {
    return price;
  }
  return price - (price % tick);
}

trading::Price CeilPriceToTick(trading::Price price,
                               trading::Price tick) noexcept {
  if (price <= 0) {
    return 0;
  }
  if (tick <= 0) {
    return price;
  }
  const trading::Price remainder = price % tick;
  if (remainder == 0) {
    return price;
  }
  constexpr trading::Price kMax =
      std::numeric_limits<trading::Price>::max();
  const trading::Price delta = tick - remainder;
  if (price > kMax - delta) {
    return kMax - (kMax % tick);
  }
  return price + delta;
}

AvellanedaStoikovPricer::AvellanedaStoikovPricer(AsPricerConfig config) noexcept
    : config_(SanitizeConfig(config)) {}

AsQuoteOutput AvellanedaStoikovPricer::ComputeQuote(
    double fair_value_price, double variance_per_sec, trading::Qty position,
    double extra_spread_bps, trading::Qty non_terminal_bid_qty,
    trading::Qty non_terminal_ask_qty) const noexcept {
  AsQuoteOutput out;
  if (!std::isfinite(fair_value_price) || fair_value_price <= 0.0 ||
      !std::isfinite(variance_per_sec) || variance_per_sec < 0.0) {
    out.valid = false;
    return out;
  }

  const double q_norm =
      config_.max_abs_inventory > 0
          ? std::clamp(static_cast<double>(position) /
                           static_cast<double>(config_.max_abs_inventory),
                       -1.0, 1.0)
          : 0.0;

  const double risk_var_tau =
      config_.gamma * variance_per_sec * config_.horizon_tau_sec;

  const double raw_exponent = -q_norm * risk_var_tau;
  double exponent = 0.0;
  if (!std::isnan(raw_exponent)) {
    exponent = std::clamp(raw_exponent, -config_.max_reservation_exponent,
                          config_.max_reservation_exponent);
  }
  const double reservation_price = fair_value_price * std::exp(exponent);

  const double delta_max_rel = std::clamp(config_.delta_max_bps * 1e-4, 0.0, 0.5);
  const double delta_min_rel = std::clamp(config_.delta_min_bps * 1e-4, 0.0, delta_max_rel);

  const double inv_gamma = 1.0 / config_.gamma;
  const double ratio = config_.gamma / config_.kappa_rel;
  const double intensity_term =
      (!std::isfinite(inv_gamma) || !std::isfinite(ratio) || ratio < 1e-12)
          ? (1.0 / config_.kappa_rel)
          : (inv_gamma * std::log1p(ratio));
  double delta_raw = 0.5 * risk_var_tau + intensity_term;
  if (std::isfinite(extra_spread_bps) && extra_spread_bps > 0.0) {
    delta_raw += extra_spread_bps * 1e-4;
  }
  if (std::isnan(delta_raw)) {
    delta_raw = delta_max_rel;
  }

  const double delta_rel = std::clamp(delta_raw, delta_min_rel, delta_max_rel);

  const double raw_bid = reservation_price * std::exp(-delta_rel);
  const double raw_ask = reservation_price * std::exp(delta_rel);

  if (!std::isfinite(reservation_price) || !std::isfinite(raw_bid) ||
      !std::isfinite(raw_ask) || raw_bid <= 0.0 || raw_ask <= 0.0 ||
      raw_bid >= config_.max_safe_price || raw_ask >= config_.max_safe_price) {
    out.valid = false;
    return out;
  }

  trading::Price bid_price =
      FloorPriceToTick(trading::ToFixedPrice(raw_bid), config_.tick_size);
  trading::Price ask_price =
      CeilPriceToTick(trading::ToFixedPrice(raw_ask), config_.tick_size);
  bid_price = std::max(bid_price, config_.tick_size);

  if (bid_price >= ask_price) {
    constexpr trading::Price kMax =
        std::numeric_limits<trading::Price>::max();
    if (bid_price > kMax - config_.tick_size) {
      out.valid = false;
      return out;
    }
    ask_price = bid_price + config_.tick_size;
  }
  if (bid_price <= 0 || ask_price <= bid_price) {
    out.valid = false;
    return out;
  }

  trading::Qty bid_qty = config_.base_quote_qty;
  trading::Qty ask_qty = config_.base_quote_qty;
  if (config_.max_abs_inventory > 0) {
    const WideInt max_inv = static_cast<WideInt>(config_.max_abs_inventory);
    const WideInt pos = static_cast<WideInt>(position);
    const WideInt nt_bid =
        static_cast<WideInt>(std::max<trading::Qty>(0, non_terminal_bid_qty));
    const WideInt nt_ask =
        static_cast<WideInt>(std::max<trading::Qty>(0, non_terminal_ask_qty));
    WideInt buy_headroom = max_inv - (pos + nt_bid);
    if (buy_headroom < 0) {
      buy_headroom = 0;
    }
    WideInt sell_headroom = max_inv - (-pos + nt_ask);
    if (sell_headroom < 0) {
      sell_headroom = 0;
    }

    const WideInt soft = static_cast<WideInt>(config_.soft_inventory_limit);
    const WideInt span = max_inv - soft;
    const auto taper = [&](WideInt abs_excess) -> trading::Qty {
      if (span <= 0) {
        return 0;
      }
      const WideInt excess = std::min(abs_excess, span);
      trading::Qty scaled = static_cast<trading::Qty>(
          (static_cast<WideInt>(config_.base_quote_qty) * (span - excess)) /
          span);
      if (excess < span && scaled > 0 && scaled < config_.min_quote_qty) {
        scaled = config_.min_quote_qty;
      }
      return scaled;
    };

    if (pos > soft) {
      bid_qty = taper(pos - soft);
    } else if (-pos > soft) {
      ask_qty = taper(-pos - soft);
    }

    if (static_cast<WideInt>(bid_qty) > buy_headroom) {
      bid_qty = static_cast<trading::Qty>(buy_headroom);
    }
    if (static_cast<WideInt>(ask_qty) > sell_headroom) {
      ask_qty = static_cast<trading::Qty>(sell_headroom);
    }
  } else {
    bid_qty = 0;
    ask_qty = 0;
  }

  out.reservation_price = reservation_price;
  out.half_spread_rel = delta_rel;
  out.half_spread_bps = delta_rel * 1e4;
  out.raw_bid = raw_bid;
  out.raw_ask = raw_ask;
  out.bid_price = bid_price;
  out.ask_price = ask_price;
  out.bid_qty = bid_qty;
  out.ask_qty = ask_qty;
  out.valid = true;
  return out;
}

}  // namespace mm
