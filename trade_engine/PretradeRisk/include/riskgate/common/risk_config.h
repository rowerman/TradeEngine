#pragma once

#include <cstdint>
#include <limits>
#include <unordered_map>

#include "trading_common/fixed_point.h"
#include "trading_common/types.h"

namespace riskgate {

// 单个标的的基准价、涨跌停价和最小变动价位。
struct SymbolLimitConfig {
  trading::Price prev_close_price{0};
  trading::Price upper_limit_price{0};
  trading::Price lower_limit_price{0};
  trading::Price tick_size{trading::kPriceTick};

  bool operator==(const SymbolLimitConfig&) const = default;
};

// 风控全局配置；所有价格、数量和费率均使用整数。
struct RiskConfig {
  std::uint64_t version{0};
  trading::Qty max_order_qty{std::numeric_limits<trading::Qty>::max()};
  trading::Price max_order_notional{
      std::numeric_limits<trading::Price>::max()};
  std::uint32_t max_orders_per_sec{1000};
  std::uint32_t max_cancels_per_sec{1000};
  std::uint32_t max_cancel_ratio_bps{8000};
  std::uint32_t min_cancel_ratio_samples{10};
  std::uint32_t price_cage_ratio_bps{200};
  std::unordered_map<trading::SymbolId, SymbolLimitConfig> symbol_limits;

  bool operator==(const RiskConfig&) const = default;

  bool IsValid() const noexcept {
    if (max_order_qty <= 0 || max_order_notional <= 0 ||
        max_orders_per_sec == 0 || max_cancels_per_sec == 0 ||
        max_cancel_ratio_bps > 10'000 || min_cancel_ratio_samples == 0 ||
        price_cage_ratio_bps > 10'000) {
      return false;
    }

    for (const auto& [symbol_id, limit] : symbol_limits) {
      static_cast<void>(symbol_id);
      if (limit.prev_close_price <= 0 || limit.lower_limit_price <= 0 ||
          limit.upper_limit_price < limit.prev_close_price ||
          limit.lower_limit_price > limit.prev_close_price ||
          limit.tick_size <= 0) {
        return false;
      }
    }
    return true;
  }
};

}  // namespace riskgate
