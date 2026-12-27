#include "mm/fair_value.h"

#include <algorithm>
#include <cmath>

#include "trading_common/fixed_point.h"

namespace mm {
namespace {

FairValueConfig SanitizeConfig(FairValueConfig config) noexcept {
  const FairValueConfig defaults;
  if (!std::isfinite(config.ema_alpha) || config.ema_alpha <= 0.0) {
    config.ema_alpha = defaults.ema_alpha;
  } else if (config.ema_alpha > 1.0) {
    config.ema_alpha = 1.0;
  }
  if (!std::isfinite(config.dt_min_sec) || config.dt_min_sec <= 0.0) {
    config.dt_min_sec = defaults.dt_min_sec;
  }
  if (!std::isfinite(config.dt_max_sec) || config.dt_max_sec <= 0.0) {
    config.dt_max_sec = defaults.dt_max_sec;
  }
  if (config.dt_max_sec < config.dt_min_sec) {
    config.dt_max_sec = config.dt_min_sec;
  }
  if (!std::isfinite(config.max_step_var) || config.max_step_var <= 0.0) {
    config.max_step_var = defaults.max_step_var;
  }
  return config;
}

}  // namespace

FairValueEstimator::FairValueEstimator(FairValueConfig config) noexcept
    : config_(SanitizeConfig(config)) {}

FairValueEstimate FairValueEstimator::Update(const TopOfBook& top,
                                             std::uint64_t now_ns) noexcept {
  if (!top.best_bid.has_value() || !top.best_ask.has_value() ||
      top.IsCrossed() || top.best_bid->price <= 0 ||
      top.best_ask->price <= 0 || top.best_bid->qty < 0 ||
      top.best_ask->qty < 0) {
    FairValueEstimate estimate;
    estimate.variance_per_sec = variance_per_sec_;
    estimate.sigma_per_sqrt_sec = sigma_per_sqrt_sec();
    estimate.sample_count = sample_count_;
    estimate.valid = false;
    estimate.warmed_up = IsWarmedUp();
    return estimate;
  }

  const double bid_price = trading::FromFixedPrice(top.best_bid->price);
  const double ask_price = trading::FromFixedPrice(top.best_ask->price);
  const double bid_qty = static_cast<double>(top.best_bid->qty);
  const double ask_qty = static_cast<double>(top.best_ask->qty);

  const double mid_price = bid_price + (ask_price - bid_price) * 0.5;
  const double total_qty = bid_qty + ask_qty;
  double micro_price = mid_price;
  if (total_qty > 0.0) {
    micro_price = std::clamp(
        bid_price + (ask_price - bid_price) * (bid_qty / total_qty),
        bid_price, ask_price);
  }

  const double fair_value =
      config_.use_micro_price ? micro_price : mid_price;

  if (!has_last_) {
    last_price_ = fair_value;
    last_ts_ns_ = now_ns;
    has_last_ = true;
  } else if (now_ns > last_ts_ns_) {
    const double raw_dt =
        static_cast<double>(now_ns - last_ts_ns_) * 1e-9;
    const double dt_sec =
        std::clamp(raw_dt, config_.dt_min_sec, config_.dt_max_sec);
    const double r = std::log(fair_value / last_price_);
    const double step_var =
        std::min((r * r) / dt_sec, config_.max_step_var);
    if (std::isfinite(step_var)) {
      if (sample_count_ == 0) {
        variance_per_sec_ = step_var;
      } else {
        variance_per_sec_ = (1.0 - config_.ema_alpha) * variance_per_sec_ +
                            config_.ema_alpha * step_var;
      }
      ++sample_count_;
      last_price_ = fair_value;
      last_ts_ns_ = now_ns;
    }
  }

  FairValueEstimate estimate;
  estimate.mid_price = mid_price;
  estimate.micro_price = micro_price;
  estimate.fair_value = fair_value;
  estimate.variance_per_sec = variance_per_sec_;
  estimate.sigma_per_sqrt_sec = sigma_per_sqrt_sec();
  estimate.sample_count = sample_count_;
  estimate.valid = true;
  estimate.warmed_up = IsWarmedUp();
  return estimate;
}

void FairValueEstimator::Reset() noexcept {
  has_last_ = false;
  last_price_ = 0.0;
  last_ts_ns_ = 0;
  variance_per_sec_ = 0.0;
  sample_count_ = 0;
}

double FairValueEstimator::sigma_per_sqrt_sec() const noexcept {
  return std::sqrt(variance_per_sec_);
}

}  // namespace mm
