#include "algo/executors/iceberg_executor.h"

#include <cmath>
#include <random>

namespace algo {
namespace {

bool IsValidConfig(const IcebergConfig& config) noexcept {
  if (config.display_qty <= 0) {
    return false;
  }
  return std::isfinite(config.display_jitter_ratio) &&
         config.display_jitter_ratio >= 0.0 &&
         config.display_jitter_ratio < 1.0;
}

Qty FloorToLot(Qty qty, Qty lot) noexcept { return qty - (qty % lot); }

}  // namespace

bool IcebergExecutor::ValidateConfig(const IcebergConfig& config,
                                     std::string* error) {
  if (error != nullptr) {
    error->clear();
  }
  auto fail = [error](const char* message) {
    if (error != nullptr) {
      *error = message;
    }
    return false;
  };
  if (config.display_qty <= 0) {
    return fail("display_qty must be positive");
  }
  if (!std::isfinite(config.display_jitter_ratio) ||
      config.display_jitter_ratio < 0.0 ||
      config.display_jitter_ratio >= 1.0) {
    return fail("display_jitter_ratio must be finite and in [0, 1)");
  }
  return true;
}

IcebergExecutor::IcebergExecutor(IcebergConfig config)
    : config_(config), rng_(config_.seed), rounds_emitted_(0) {}

IcebergDecision IcebergExecutor::NextOrderQty(
    const ParentOrder& parent) noexcept {
  if (!IsValidConfig(config_)) {
    return {};
  }
  if (parent.state != ParentState::kActive) {
    return {};
  }
  if (!parent.CheckInvariant()) {
    return {};
  }
  if (parent.remaining_qty <= 0 || parent.lot_size <= 0) {
    return {};
  }
  if (config_.max_replenish_rounds > 0 &&
      rounds_emitted_ >= config_.max_replenish_rounds) {
    return {0, 0, true};
  }

  Qty remaining_cap = config_.display_qty;
  const Qty active_buckets[] = {parent.pending_new_leaves, parent.live_leaves,
                                parent.pending_cancel_leaves};
  for (const Qty leaves : active_buckets) {
    if (leaves >= remaining_cap) {
      return {};
    }
    remaining_cap -= leaves;
  }

  const Qty target_cap = remaining_cap < parent.remaining_qty
                             ? remaining_cap
                             : parent.remaining_qty;
  if (target_cap <= 0) {
    return {};
  }

  Qty jittered = target_cap;
  if (config_.display_jitter_ratio > 0.0) {
    std::uniform_real_distribution<double> dist(
        0.0, config_.display_jitter_ratio);
    const double reduction = dist(rng_);
    const double factor = 1.0 - reduction;
    const long double scaled =
        static_cast<long double>(target_cap) * static_cast<long double>(factor);
    if (!(scaled > 0.0L)) {
      jittered = 0;
    } else if (scaled >= static_cast<long double>(target_cap)) {
      jittered = target_cap;
    } else {
      jittered = static_cast<Qty>(std::floor(scaled));
    }
  }

  const Qty lot = parent.lot_size;
  Qty order_qty = 0;
  if (parent.side == Side::kBuy) {
    order_qty = FloorToLot(jittered, lot);
    if (order_qty == 0 && target_cap >= lot) {
      order_qty = FloorToLot(target_cap, lot);
    }
  } else if (parent.remaining_qty < lot) {
    order_qty =
        remaining_cap >= parent.remaining_qty ? parent.remaining_qty : 0;
  } else {
    order_qty = FloorToLot(jittered, lot);
    if (order_qty == 0 && target_cap >= lot) {
      order_qty = FloorToLot(target_cap, lot);
    }
  }

  if (order_qty <= 0) {
    return {};
  }
  ++rounds_emitted_;
  return {order_qty, rounds_emitted_, false};
}

void IcebergExecutor::RollbackRound() noexcept {
  if (rounds_emitted_ > 0) {
    --rounds_emitted_;
  }
}

void IcebergExecutor::Reset() noexcept {
  rounds_emitted_ = 0;
  rng_.seed(config_.seed);
}

}  // namespace algo
