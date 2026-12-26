#include "algo/executors/pov_executor.h"

#include <cmath>
#include <limits>

namespace algo {
namespace {

bool IsValidParticipationRate(double rate) noexcept {
  return std::isfinite(rate) && rate > 0.0 && rate < 1.0;
}

bool IsValidConfig(const PovConfig& config) noexcept {
  if (!IsValidParticipationRate(config.participation_rate)) {
    return false;
  }
  if (config.max_order_qty < 0 || config.min_order_qty < 0) {
    return false;
  }
  return !(config.max_order_qty > 0 &&
           config.min_order_qty > config.max_order_qty);
}

}  // namespace

bool PovExecutor::ValidateConfig(const PovConfig& config,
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
  if (!IsValidParticipationRate(config.participation_rate)) {
    return fail("participation_rate must be finite and strictly in (0, 1)");
  }
  if (config.max_order_qty < 0) {
    return fail("max_order_qty must be non-negative");
  }
  if (config.min_order_qty < 0) {
    return fail("min_order_qty must be non-negative");
  }
  if (config.max_order_qty > 0 &&
      config.min_order_qty > config.max_order_qty) {
    return fail("min_order_qty must not exceed max_order_qty");
  }
  return true;
}

Qty PovExecutor::ComputeTargetCumQty(double participation_rate,
                                     Qty cum_other_vol) noexcept {
  if (!IsValidParticipationRate(participation_rate) || cum_other_vol <= 0) {
    return 0;
  }
  const long double r = static_cast<long double>(participation_rate);
  const long double ratio = r / (1.0L - r);
  const long double target =
      std::floor(ratio * static_cast<long double>(cum_other_vol));
  if (!(target > 0.0L)) {
    return 0;
  }
  const long double cap =
      static_cast<long double>(std::numeric_limits<Qty>::max());
  if (target >= cap) {
    return std::numeric_limits<Qty>::max();
  }
  return static_cast<Qty>(target);
}

PovDecision PovExecutor::ComputeOrderQty(const ParentOrder& parent,
                                         const MarketSnapshot& snapshot,
                                         const PovConfig& config) noexcept {
  if (parent.state != ParentState::kActive) {
    return {};
  }
  if (!parent.CheckInvariant()) {
    return {};
  }
  if (parent.remaining_qty <= 0 || parent.lot_size <= 0) {
    return {};
  }
  if (!snapshot.valid || snapshot.cum_other_volume < 0) {
    return {};
  }
  if (!IsValidConfig(config)) {
    return {};
  }

  const Qty target_cum = ComputeTargetCumQty(config.participation_rate,
                                             snapshot.cum_other_volume);
  if (parent.filled_qty >= target_cum) {
    return {target_cum, 0};
  }

  Qty deficit = target_cum - parent.filled_qty;
  const Qty active_buckets[] = {parent.pending_new_leaves, parent.live_leaves,
                                parent.pending_cancel_leaves};
  for (const Qty leaves : active_buckets) {
    if (leaves >= deficit) {
      return {target_cum, 0};
    }
    deficit -= leaves;
  }

  Qty raw_qty =
      deficit < parent.remaining_qty ? deficit : parent.remaining_qty;
  if (config.max_order_qty > 0 && raw_qty > config.max_order_qty) {
    raw_qty = config.max_order_qty;
  }

  const Qty lot = parent.lot_size;
  Qty order_qty = 0;
  if (parent.side == Side::kBuy) {
    order_qty = raw_qty - (raw_qty % lot);
  } else if (parent.remaining_qty < lot) {
    order_qty = raw_qty == parent.remaining_qty ? parent.remaining_qty : 0;
  } else {
    order_qty = raw_qty - (raw_qty % lot);
  }

  if (config.min_order_qty > 0 && order_qty < config.min_order_qty) {
    const bool sell_odd_lot_tail =
        parent.side == Side::kSell && parent.remaining_qty < lot &&
        order_qty == parent.remaining_qty;
    if (!sell_odd_lot_tail) {
      order_qty = 0;
    }
  }

  return {target_cum, order_qty};
}

}  // namespace algo
