#include "algo/executors/sniper_executor.h"

#include <exception>

#include "algo/price_utils.h"

namespace algo {
namespace {

bool IsValidConfig(const SniperConfig& config) noexcept {
  if (config.min_trigger_qty < 0 || config.max_order_qty < 0 ||
      config.min_order_qty < 0) {
    return false;
  }
  return !(config.max_order_qty > 0 &&
           config.min_order_qty > config.max_order_qty);
}

Qty FloorToLot(Qty qty, Qty lot) noexcept { return qty - (qty % lot); }

}  // namespace

bool SniperExecutor::ValidateConfig(const SniperConfig& config,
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
  if (config.min_trigger_qty < 0) {
    return fail("min_trigger_qty must be non-negative");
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

SniperDecision SniperExecutor::ComputeOrder(const ParentOrder& parent,
                                            const MarketSnapshot& snapshot,
                                            const SniperConfig& config) noexcept {
  if (!IsValidConfig(config)) {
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
  if (!snapshot.valid || parent.tick_size <= 0) {
    return {};
  }

  Price top_price = 0;
  Qty available_qty = 0;
  if (parent.side == Side::kBuy) {
    top_price = snapshot.best_ask;
    available_qty = snapshot.ask_qty;
    if (top_price <= 0 || available_qty <= 0) {
      return {};
    }
    if (parent.limit_price > 0 && top_price > parent.limit_price) {
      return {};
    }
    if (snapshot.limit_up_price > 0 &&
        top_price > snapshot.limit_up_price) {
      return {};
    }
    if (snapshot.limit_down_price > 0 &&
        top_price < snapshot.limit_down_price) {
      return {};
    }
  } else {
    top_price = snapshot.best_bid;
    available_qty = snapshot.bid_qty;
    if (top_price <= 0 || available_qty <= 0) {
      return {};
    }
    if (parent.limit_price > 0 && top_price < parent.limit_price) {
      return {};
    }
    if (snapshot.limit_down_price > 0 &&
        top_price < snapshot.limit_down_price) {
      return {};
    }
    if (snapshot.limit_up_price > 0 &&
        top_price > snapshot.limit_up_price) {
      return {};
    }
  }
  if (available_qty < config.min_trigger_qty) {
    return {};
  }

  Price price = 0;
  try {
    price = ClampPriceToBounds(top_price, parent.side, parent.limit_price,
                               snapshot.limit_up_price,
                               snapshot.limit_down_price, parent.tick_size);
  } catch (const std::exception&) {
    return {};
  }
  if (price <= 0 || price != top_price) {
    return {};
  }

  Qty raw_qty = available_qty < parent.remaining_qty
                    ? available_qty
                    : parent.remaining_qty;
  if (config.max_order_qty > 0 && raw_qty > config.max_order_qty) {
    raw_qty = config.max_order_qty;
  }

  const Qty lot = parent.lot_size;
  Qty order_qty = 0;
  bool sell_odd_lot_tail = false;
  if (parent.side == Side::kBuy) {
    order_qty = FloorToLot(raw_qty, lot);
  } else if (parent.remaining_qty < lot) {
    if (raw_qty == parent.remaining_qty) {
      order_qty = parent.remaining_qty;
      sell_odd_lot_tail = true;
    }
  } else {
    order_qty = FloorToLot(raw_qty, lot);
  }

  if (config.min_order_qty > 0 && order_qty < config.min_order_qty &&
      !sell_odd_lot_tail) {
    order_qty = 0;
  }
  if (order_qty <= 0) {
    return {};
  }
  return {order_qty, price, OrderType::kIOC};
}

}  // namespace algo
