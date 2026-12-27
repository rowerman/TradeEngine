#include "surveillance/config.h"

#include <cmath>
#include <utility>

namespace surveillance {
namespace {

void SanitizeDouble(double& value, double fallback) noexcept {
  if (!std::isfinite(value) || value < 0.0) {
    value = fallback;
  }
}

void SanitizeDoubleRange(double& value, double max_value,
                         double fallback) noexcept {
  if (!std::isfinite(value) || value < 0.0 || value > max_value) {
    value = fallback;
  }
}

void SanitizeQty(trading::Qty& value, trading::Qty fallback) noexcept {
  if (value < 0) {
    value = fallback;
  }
}

bool CheckDouble(const char* name, double value, std::string* error) {
  if (!std::isfinite(value) || value < 0.0) {
    if (error != nullptr) {
      *error = std::string(name) + " must be finite and non-negative";
    }
    return false;
  }
  return true;
}

bool CheckDoubleRange(const char* name, double value, double max_value,
                      std::string* error) {
  if (!std::isfinite(value) || value < 0.0 || value > max_value) {
    if (error != nullptr) {
      *error = std::string(name) + " must be finite and within [0, " +
               std::to_string(max_value) + "]";
    }
    return false;
  }
  return true;
}

bool CheckQty(const char* name, trading::Qty value, std::string* error) {
  if (value < 0) {
    if (error != nullptr) {
      *error = std::string(name) + " must be non-negative";
    }
    return false;
  }
  return true;
}

SurveillanceConfigSnapshot NormalizeInitial(
    SurveillanceConfigSnapshot snapshot) {
  snapshot = SurveillanceConfigStore::Sanitize(std::move(snapshot));
  if (snapshot.version == 0) {
    snapshot.version = 1;
  }
  return snapshot;
}

}  // namespace

bool SurveillanceConfigSnapshot::IsRuleEnabled(RuleKind rule) const noexcept {
  switch (rule) {
    case RuleKind::kSpoofing:
      return enable_spoofing;
    case RuleKind::kWashTrade:
      return enable_wash_trade;
    case RuleKind::kLayering:
      return enable_layering;
    case RuleKind::kMomentumIgnition:
      return enable_momentum_ignition;
    case RuleKind::kAbnormalCancelRatio:
      return enable_cancel_ratio;
    case RuleKind::kAuctionManipulation:
      return enable_auction;
    case RuleKind::kSurveillanceGap:
      return true;
  }
  return false;
}

bool ValidateConfig(const SurveillanceConfigSnapshot& snapshot,
                    std::string* error) {
  if (error != nullptr) {
    error->clear();
  }

  if (!CheckDouble("spoofing.large_order_qty_multiplier",
                   snapshot.spoofing.large_order_qty_multiplier, error)) {
    return false;
  }
  if (!CheckQty("spoofing.min_large_order_qty",
                snapshot.spoofing.min_large_order_qty, error)) {
    return false;
  }

  if (!CheckQty("wash_trade.min_mutual_qty",
                snapshot.wash_trade.min_mutual_qty, error)) {
    return false;
  }
  if (!CheckDoubleRange("wash_trade.min_bidirectionality_ratio",
                        snapshot.wash_trade.min_bidirectionality_ratio, 0.5,
                        error)) {
    return false;
  }
  if (!CheckDoubleRange("wash_trade.min_volume_share",
                        snapshot.wash_trade.min_volume_share, 1.0, error)) {
    return false;
  }

  if (!CheckQty("layering.min_layer_order_qty",
                snapshot.layering.min_layer_order_qty, error)) {
    return false;
  }
  if (!CheckQty("layering.min_total_layer_qty",
                snapshot.layering.min_total_layer_qty, error)) {
    return false;
  }

  if (!CheckDouble("momentum_ignition.min_price_move_bps",
                   snapshot.momentum_ignition.min_price_move_bps, error)) {
    return false;
  }
  if (!CheckQty("momentum_ignition.min_ignition_qty",
                snapshot.momentum_ignition.min_ignition_qty, error)) {
    return false;
  }
  if (!CheckDouble("momentum_ignition.min_reversal_ratio",
                   snapshot.momentum_ignition.min_reversal_ratio, error)) {
    return false;
  }

  if (!CheckDouble("cancel_ratio.max_cancel_ratio",
                   snapshot.cancel_ratio.max_cancel_ratio, error)) {
    return false;
  }
  if (!CheckDoubleRange("cancel_ratio.min_flash_cancel_ratio",
                        snapshot.cancel_ratio.min_flash_cancel_ratio, 1.0,
                        error)) {
    return false;
  }

  if (!CheckDouble("auction.min_ref_price_drop_bps",
                   snapshot.auction.min_ref_price_drop_bps, error)) {
    return false;
  }
  if (!CheckQty("auction.min_inducing_order_qty",
                snapshot.auction.min_inducing_order_qty, error)) {
    return false;
  }
  if (!CheckDouble("auction.limit_price_band_bps",
                   snapshot.auction.limit_price_band_bps, error)) {
    return false;
  }

  return true;
}

SurveillanceConfigSnapshot SurveillanceConfigStore::Sanitize(
    SurveillanceConfigSnapshot snapshot) {
  const SpoofingConfig spoofing_defaults{};
  SanitizeDouble(snapshot.spoofing.large_order_qty_multiplier,
                 spoofing_defaults.large_order_qty_multiplier);
  SanitizeQty(snapshot.spoofing.min_large_order_qty,
              spoofing_defaults.min_large_order_qty);

  const WashTradeConfig wash_defaults{};
  SanitizeQty(snapshot.wash_trade.min_mutual_qty,
              wash_defaults.min_mutual_qty);
  SanitizeDoubleRange(snapshot.wash_trade.min_bidirectionality_ratio, 0.5,
                      wash_defaults.min_bidirectionality_ratio);
  SanitizeDoubleRange(snapshot.wash_trade.min_volume_share, 1.0,
                      wash_defaults.min_volume_share);

  const LayeringConfig layering_defaults{};
  SanitizeQty(snapshot.layering.min_layer_order_qty,
              layering_defaults.min_layer_order_qty);
  SanitizeQty(snapshot.layering.min_total_layer_qty,
              layering_defaults.min_total_layer_qty);

  const MomentumIgnitionConfig momentum_defaults{};
  SanitizeDouble(snapshot.momentum_ignition.min_price_move_bps,
                 momentum_defaults.min_price_move_bps);
  SanitizeQty(snapshot.momentum_ignition.min_ignition_qty,
              momentum_defaults.min_ignition_qty);
  SanitizeDouble(snapshot.momentum_ignition.min_reversal_ratio,
                 momentum_defaults.min_reversal_ratio);

  const CancelRatioConfig cancel_defaults{};
  SanitizeDouble(snapshot.cancel_ratio.max_cancel_ratio,
                 cancel_defaults.max_cancel_ratio);
  SanitizeDoubleRange(snapshot.cancel_ratio.min_flash_cancel_ratio, 1.0,
                      cancel_defaults.min_flash_cancel_ratio);

  const AuctionConfig auction_defaults{};
  SanitizeDouble(snapshot.auction.min_ref_price_drop_bps,
                 auction_defaults.min_ref_price_drop_bps);
  SanitizeQty(snapshot.auction.min_inducing_order_qty,
              auction_defaults.min_inducing_order_qty);
  SanitizeDouble(snapshot.auction.limit_price_band_bps,
                 auction_defaults.limit_price_band_bps);

  return snapshot;
}

SurveillanceConfigStore::SurveillanceConfigStore(
    SurveillanceConfigSnapshot initial)
    : buffer_(NormalizeInitial(std::move(initial))) {
  const auto guard = buffer_.AcquireRead();
  version_ = guard->version;
  published_version_.store(version_, std::memory_order_release);
}

std::uint64_t SurveillanceConfigStore::Update(SurveillanceConfigSnapshot next) {
  SurveillanceConfigSnapshot sanitized = Sanitize(std::move(next));
  std::lock_guard<std::mutex> lock(write_mutex_);
  const std::uint64_t new_version = version_ + 1;
  sanitized.version = new_version;
  buffer_.Update(sanitized);
  version_ = new_version;
  published_version_.store(new_version, std::memory_order_release);
  return new_version;
}

}  // namespace surveillance
