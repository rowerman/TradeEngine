#include "algo/chase_policy.h"

#include <exception>
#include <limits>
#include <stdexcept>

#include "algo/price_utils.h"

namespace algo {
namespace {

bool IsValidConfig(const ChaseConfig& config) noexcept {
  return config.mid_delay_ms >= 0 &&
         config.cross_delay_ms >= config.mid_delay_ms &&
         config.cross_offset_ticks >= 0;
}

}  // namespace

bool ChasePolicy::ValidateConfig(const ChaseConfig& config, std::string* error) {
  if (error != nullptr) {
    error->clear();
  }
  auto fail = [error](const char* message) {
    if (error != nullptr) {
      *error = message;
    }
    return false;
  };
  if (config.mid_delay_ms < 0) {
    return fail("mid_delay_ms must be non-negative");
  }
  if (config.cross_delay_ms < config.mid_delay_ms) {
    return fail("cross_delay_ms must not be less than mid_delay_ms");
  }
  if (config.cross_offset_ticks < 0) {
    return fail("cross_offset_ticks must be non-negative");
  }
  return true;
}

ChaseStage ChasePolicy::ResolveStage(TimestampMs elapsed_ms,
                                     const ChaseConfig& config) noexcept {
  if (elapsed_ms < 0 || config.mid_delay_ms < 0 ||
      config.cross_delay_ms < config.mid_delay_ms ||
      elapsed_ms < config.mid_delay_ms) {
    return ChaseStage::kPassive;
  }
  if (elapsed_ms < config.cross_delay_ms) {
    return ChaseStage::kMid;
  }
  return ChaseStage::kCross;
}

ChaseDecision ChasePolicy::ComputePrice(Side side, ChaseStage stage,
                                        const MarketSnapshot& snapshot,
                                        Price limit_price, Price tick_size,
                                        const ChaseConfig& config) noexcept {
  if (!IsValidConfig(config)) {
    return {};
  }
  if (!snapshot.valid) {
    return {};
  }
  if (tick_size <= 0 || limit_price < 0) {
    return {};
  }
  if (snapshot.best_bid <= 0 || snapshot.best_ask <= 0) {
    return {};
  }
  if (snapshot.best_bid > snapshot.best_ask) {
    return {};
  }

  Price raw_price = 0;
  switch (stage) {
    case ChaseStage::kPassive:
      raw_price = (side == Side::kBuy) ? snapshot.best_bid : snapshot.best_ask;
      break;
    case ChaseStage::kMid: {
      const Price spread = snapshot.best_ask - snapshot.best_bid;
      const Price half_floor = spread / 2;
      if (side == Side::kBuy) {
        raw_price = snapshot.best_bid + half_floor;
      } else {
        raw_price = snapshot.best_bid + half_floor + (spread % 2);
      }
      break;
    }
    case ChaseStage::kCross: {
      constexpr Price kMax = std::numeric_limits<Price>::max();
      const Price offset_ticks = config.cross_offset_ticks;
      if (offset_ticks > 0 && offset_ticks > kMax / tick_size) {
        return {};
      }
      const Price offset = offset_ticks * tick_size;
      if (side == Side::kBuy) {
        if (offset > kMax - snapshot.best_ask) {
          return {};
        }
        raw_price = snapshot.best_ask + offset;
      } else {
        if (offset >= snapshot.best_bid) {
          return {};
        }
        raw_price = snapshot.best_bid - offset;
      }
      break;
    }
    default:
      return {};
  }
  if (raw_price <= 0) {
    return {};
  }

  Price aligned_price = 0;
  try {
    aligned_price = ClampPriceToBounds(raw_price, side, limit_price,
                                       snapshot.limit_up_price,
                                       snapshot.limit_down_price, tick_size);
  } catch (const std::exception&) {
    return {};
  }
  if (aligned_price <= 0) {
    return {};
  }

  bool capped = false;
  if (side == Side::kBuy) {
    try {
      const Price aligned_uncapped = FloorPriceToTick(raw_price, tick_size);
      capped = aligned_uncapped > aligned_price;
    } catch (const std::exception&) {
      return {};
    }
  } else {
    try {
      const Price aligned_uncapped = CeilPriceToTick(raw_price, tick_size);
      capped = aligned_uncapped < aligned_price;
    } catch (const std::overflow_error&) {
      // Uncapped target exceeds Price::max() >= aligned_price, so the clamp
      // was not responsible for the final price.
      capped = false;
    } catch (const std::exception&) {
      return {};
    }
  }
  return ChaseDecision{true, stage, aligned_price, capped};
}

}  // namespace algo
