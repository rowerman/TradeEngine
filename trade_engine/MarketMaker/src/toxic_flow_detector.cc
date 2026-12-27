#include "mm/toxic_flow_detector.h"

#include <algorithm>
#include <cmath>

namespace mm {
namespace {

ToxicFlowConfig SanitizeConfig(ToxicFlowConfig config) noexcept {
  const ToxicFlowConfig defaults;
  const auto sanitize_alpha = [](double value, double fallback) noexcept {
    if (!std::isfinite(value) || value <= 0.0) {
      return fallback;
    }
    return std::min(value, 1.0);
  };
  const auto sanitize_positive = [](double value, double fallback) noexcept {
    if (!std::isfinite(value) || value <= 0.0) {
      return fallback;
    }
    return value;
  };
  const auto sanitize_nonnegative = [](double value, double fallback) noexcept {
    if (!std::isfinite(value)) {
      return fallback;
    }
    return std::max(value, 0.0);
  };

  config.ofi_ema_alpha =
      sanitize_alpha(config.ofi_ema_alpha, defaults.ofi_ema_alpha);
  config.tfi_ema_alpha =
      sanitize_alpha(config.tfi_ema_alpha, defaults.tfi_ema_alpha);
  config.ofi_widen_threshold = sanitize_positive(
      config.ofi_widen_threshold, defaults.ofi_widen_threshold);
  config.ofi_pull_threshold = sanitize_positive(
      config.ofi_pull_threshold, defaults.ofi_pull_threshold);
  config.tfi_widen_threshold = sanitize_positive(
      config.tfi_widen_threshold, defaults.tfi_widen_threshold);
  config.tfi_pull_threshold = sanitize_positive(
      config.tfi_pull_threshold, defaults.tfi_pull_threshold);
  config.max_extra_spread_bps = sanitize_nonnegative(
      config.max_extra_spread_bps, defaults.max_extra_spread_bps);
  config.widen_bps_per_unit = sanitize_nonnegative(
      config.widen_bps_per_unit, defaults.widen_bps_per_unit);
  if (config.ofi_pull_threshold < config.ofi_widen_threshold) {
    config.ofi_pull_threshold = config.ofi_widen_threshold;
  }
  if (config.tfi_pull_threshold < config.tfi_widen_threshold) {
    config.tfi_pull_threshold = config.tfi_widen_threshold;
  }
  return config;
}

bool IsValidBook(const TopOfBook& top) noexcept {
  return top.best_bid.has_value() && top.best_ask.has_value() &&
         !top.IsCrossed() && top.best_bid->price > 0 &&
         top.best_ask->price > 0 && top.best_bid->qty >= 0 &&
         top.best_ask->qty >= 0;
}

bool IsValidTrade(const gateway::wire::TradeMessage& trade) noexcept {
  return trade.qty > 0 &&
         (trade.side == trading::Side::kBuy ||
          trade.side == trading::Side::kSell);
}

}  // namespace

ToxicFlowDetector::ToxicFlowDetector(ToxicFlowConfig config) noexcept
    : config_(SanitizeConfig(config)) {}

void ToxicFlowDetector::OnBookUpdate(const TopOfBook& top,
                                     std::uint64_t now_ns) noexcept {
  if (!IsValidBook(top)) {
    return;
  }

  const trading::Price curr_bid_price = top.best_bid->price;
  const trading::Qty curr_bid_qty = top.best_bid->qty;
  const trading::Price curr_ask_price = top.best_ask->price;
  const trading::Qty curr_ask_qty = top.best_ask->qty;

  if (!has_prev_book_) {
    prev_bid_price_ = curr_bid_price;
    prev_bid_qty_ = curr_bid_qty;
    prev_ask_price_ = curr_ask_price;
    prev_ask_qty_ = curr_ask_qty;
    last_ofi_ns_ = now_ns;
    has_prev_book_ = true;
    ofi_last_ = 0.0;
    return;
  }

  double bid_contrib = 0.0;
  if (curr_bid_price > prev_bid_price_) {
    bid_contrib = static_cast<double>(curr_bid_qty);
  } else if (curr_bid_price == prev_bid_price_) {
    bid_contrib = static_cast<double>(curr_bid_qty) -
                  static_cast<double>(prev_bid_qty_);
  } else {
    bid_contrib = -static_cast<double>(prev_bid_qty_);
  }

  double ask_contrib = 0.0;
  if (curr_ask_price < prev_ask_price_) {
    ask_contrib = -static_cast<double>(curr_ask_qty);
  } else if (curr_ask_price == prev_ask_price_) {
    ask_contrib = static_cast<double>(prev_ask_qty_) -
                  static_cast<double>(curr_ask_qty);
  } else {
    ask_contrib = static_cast<double>(prev_ask_qty_);
  }

  const double step_ofi = bid_contrib + ask_contrib;
  ofi_last_ = step_ofi;

  if (config_.decay_half_life_ns > 0 && now_ns > last_ofi_ns_) {
    const double dt_ns = static_cast<double>(now_ns - last_ofi_ns_);
    ofi_ema_ *= std::exp2(
        -dt_ns / static_cast<double>(config_.decay_half_life_ns));
    last_ofi_ns_ = now_ns;
  }

  ofi_ema_ = (1.0 - config_.ofi_ema_alpha) * ofi_ema_ +
             config_.ofi_ema_alpha * step_ofi;

  prev_bid_price_ = curr_bid_price;
  prev_bid_qty_ = curr_bid_qty;
  prev_ask_price_ = curr_ask_price;
  prev_ask_qty_ = curr_ask_qty;
}

void ToxicFlowDetector::OnTrade(
    const gateway::wire::TradeMessage& trade) noexcept {
  if (!IsValidTrade(trade)) {
    return;
  }

  const double signed_qty =
      trade.side == trading::Side::kBuy
          ? static_cast<double>(trade.qty)
          : -static_cast<double>(trade.qty);

  if (has_tfi_sample_ && config_.decay_half_life_ns > 0 &&
      trade.timestamp_ns > last_tfi_ns_) {
    const double dt_ns =
        static_cast<double>(trade.timestamp_ns - last_tfi_ns_);
    tfi_ema_ *= std::exp2(
        -dt_ns / static_cast<double>(config_.decay_half_life_ns));
  }
  if (!has_tfi_sample_ || trade.timestamp_ns > last_tfi_ns_) {
    last_tfi_ns_ = trade.timestamp_ns;
  }
  has_tfi_sample_ = true;

  tfi_last_ = signed_qty;
  tfi_ema_ = (1.0 - config_.tfi_ema_alpha) * tfi_ema_ +
             config_.tfi_ema_alpha * signed_qty;
}

void ToxicFlowDetector::Reset() noexcept {
  has_prev_book_ = false;
  prev_bid_price_ = 0;
  prev_bid_qty_ = 0;
  prev_ask_price_ = 0;
  prev_ask_qty_ = 0;
  has_tfi_sample_ = false;
  ofi_last_ = 0.0;
  ofi_ema_ = 0.0;
  tfi_last_ = 0.0;
  tfi_ema_ = 0.0;
  last_ofi_ns_ = 0;
  last_tfi_ns_ = 0;
}

ToxicFlowSignal ToxicFlowDetector::signal() const noexcept {
  ToxicFlowSignal out;
  out.ofi_last = ofi_last_;
  out.ofi_ema = ofi_ema_;
  out.tfi_last = tfi_last_;
  out.tfi_ema = tfi_ema_;

  const double ofi_abs = std::fabs(ofi_ema_);
  const double tfi_abs = std::fabs(tfi_ema_);

  const double ofi_widen_bps =
      ofi_abs > config_.ofi_widen_threshold
          ? (ofi_abs - config_.ofi_widen_threshold) *
                config_.widen_bps_per_unit
          : 0.0;
  const double tfi_widen_bps =
      tfi_abs > config_.tfi_widen_threshold
          ? (tfi_abs - config_.tfi_widen_threshold) *
                config_.widen_bps_per_unit
          : 0.0;

  // Use max, never sum, so one aggressive sweep observed through both the
  // book and trade channels cannot double-count its spread widening.
  const double combined_bps = std::max(ofi_widen_bps, tfi_widen_bps);
  out.extra_spread_bps =
      std::min(combined_bps, config_.max_extra_spread_bps);

  const bool ofi_pull_ask = ofi_ema_ >= config_.ofi_pull_threshold;
  const bool ofi_pull_bid = ofi_ema_ <= -config_.ofi_pull_threshold;
  const bool tfi_pull_ask = tfi_ema_ >= config_.tfi_pull_threshold;
  const bool tfi_pull_bid = tfi_ema_ <= -config_.tfi_pull_threshold;

  out.pull_ask = ofi_pull_ask || tfi_pull_ask;
  out.pull_bid = ofi_pull_bid || tfi_pull_bid;
  out.ofi_triggered = ofi_pull_ask || ofi_pull_bid ||
                      ofi_abs > config_.ofi_widen_threshold;
  out.tfi_triggered = tfi_pull_ask || tfi_pull_bid ||
                      tfi_abs > config_.tfi_widen_threshold;
  return out;
}

}  // namespace mm
