#pragma once

#include <cstdint>
#include <optional>

#include "trading_common/fixed_point.h"
#include "trading_common/types.h"

namespace backtest {

// Fixed-point currency unit reminder: trading::kPriceScale = 10'000 means
// 1 yuan = 10'000 units, 1 fen = 100 units, 5 yuan = 50'000 units. All
// currency quantities in this header (FeeBreakdown, OrderFeeState,
// FeeConfig::min_commission, FeeConfig::rounding_unit) use the same
// fixed-point scale as trading::Price. Notional is fill_price * fill_qty,
// which is also expressed in this scale.
inline constexpr std::int64_t kPpmScale = 1'000'000;
inline constexpr trading::Price kCurrencyFenUnit = 100;

static_assert(trading::kPriceScale == 10'000);
static_assert(kCurrencyFenUnit == 100);

struct FeeConfig {
  // 2.5 bps (0.025%) default A-share broker commission rate.
  std::int64_t commission_ppm{250};
  // 5.00 yuan minimum commission per ORDER (cumulative across all fills).
  trading::Price min_commission{50'000};
  // 5 bps (0.05%) stamp tax, charged on sell-side only.
  std::int64_t stamp_tax_ppm{500};
  // 0.1 bps (0.001%) transfer fee, charged on both sides (set 0 to disable).
  std::int64_t transfer_fee_ppm{10};
  // Currency fees are ceil-rounded to this unit (default 1 fen = 100).
  trading::Price rounding_unit{kCurrencyFenUnit};
};

struct FeeBreakdown {
  trading::Price notional{0};      // fill_price * fill_qty
  trading::Price commission{0};    // incremental commission for THIS fill
  trading::Price stamp_tax{0};     // incremental stamp tax (0 on buy)
  trading::Price transfer_fee{0};  // incremental transfer fee

  trading::Price TotalFee() const noexcept {
    return commission + stamp_tax + transfer_fee;
  }
};

// Tracks cumulative fills for ONE order so the minimum commission is charged
// at most once per order and rounding stays consistent across partial fills.
// `side` records the side of the first fill; once fill_count > 0, subsequent
// calls with a different side are rejected.
struct OrderFeeState {
  trading::Side side{trading::Side::kBuy};
  trading::Price cum_notional{0};
  trading::Price cum_commission_charged{0};
  trading::Price cum_stamp_tax_charged{0};
  trading::Price cum_transfer_fee_charged{0};
  std::uint64_t fill_count{0};
};

class FeeModel {
 public:
  explicit FeeModel(FeeConfig config = {}) noexcept : config_(config) {}

  const FeeConfig& Config() const noexcept { return config_; }

  // Computes fees for one fill against the cumulative state of its parent
  // order using 128-bit intermediate arithmetic. On success updates *state
  // and fills *out; returns false and leaves both untouched on invalid input
  // or overflow (including results that do not fit in trading::Price).
  bool ComputeIncrementalFee(trading::Side side, trading::Price fill_price,
                             trading::Qty fill_qty, OrderFeeState* state,
                             FeeBreakdown* out) const noexcept;

  // Estimates the total fee for a whole order filled at limit_price/qty
  // (useful for SimPortfolio cash freezing before fills arrive). Returns
  // std::nullopt on invalid input or overflow; a valid zero-fee config yields
  // std::optional{trading::Price{0}}.
  std::optional<trading::Price> EstimateOrderFee(
      trading::Side side, trading::Price limit_price,
      trading::Qty qty) const noexcept;

  std::optional<trading::Price> EstimateBuyFee(trading::Price limit_price,
                                               trading::Qty qty) const noexcept {
    return EstimateOrderFee(trading::Side::kBuy, limit_price, qty);
  }

 private:
  FeeConfig config_{};
};

enum class PriceLimitAction : std::uint8_t {
  kAllow = 0,             // Normal acceptance.
  kAllowQueueOnly = 1,    // Priced exactly at limit; may rest and queue.
  kRejectOutOfLimit = 2,  // Priced beyond limit_up/limit_down; reject.
};

// NOTE for F2.1 matchers: kAllowQueueOnly permits resting in the limit queue
// for day orders. kIOC/kFOK orders must NOT be rested when this action is
// returned; they must cancel (IOC) or reject (FOK) instead of queueing.

// A zero (or negative) limit means no constraint on that side, matching the
// BarEvent::limit_up / limit_down sentinel in backtest/events.h.
struct PriceLimitBounds {
  trading::Price limit_up{0};
  trading::Price limit_down{0};
};

// Excess-limit orders are rejected; orders priced exactly at the limit are
// allowed to rest and queue (A-share limit-up/limit-down queue rule). Market
// orders have no explicit limit price and return kAllow; their fills are
// still gated by CanOrderFillOnBar / CanFillAtLimit.
PriceLimitAction CheckOrderPriceLimit(
    trading::Side side, trading::OrderType order_type, trading::Price price,
    const PriceLimitBounds& bounds) noexcept;

// True when the whole bar traded at limit-up (low >= limit_up and
// high >= limit_up): a buy order queued at limit-up cannot fill while the
// board is sealed.
bool IsLimitUpSealed(trading::Price high, trading::Price low,
                     const PriceLimitBounds& bounds) noexcept;

// True when the whole bar traded at limit-down (high <= limit_down and
// low <= limit_down): a sell order queued at limit-down cannot fill while the
// board is sealed.
bool IsLimitDownSealed(trading::Price high, trading::Price low,
                       const PriceLimitBounds& bounds) noexcept;

// Bar-level fill gate used by F2.1 BarMatcher and L2QueueMatcher: buy fills
// are blocked only by a sealed limit-up bar (low >= limit_up); sell fills
// only by a sealed limit-down bar (high <= limit_down). An unsealed bar
// (low < limit_up for buy, high > limit_down for sell) opens the queued
// order for matching.
bool CanOrderFillOnBar(trading::Side side, trading::Price bar_high,
                       trading::Price bar_low,
                       const PriceLimitBounds& bounds) noexcept;

// True when exec_price lies inside valid price-limit bounds.
bool IsExecPriceWithinLimits(trading::Price exec_price,
                             const PriceLimitBounds& bounds) noexcept;

// Explicit fill-price gate: rejects execution prints outside the valid limit
// bounds and enforces price crossing when order_price > 0 (buy requires
// exec_price <= order_price; sell requires exec_price >= order_price; a
// non-positive order_price means market/unset and skips the crossing check).
bool CanFillAtLimit(trading::Side side, trading::Price order_price,
                    trading::Price exec_price,
                    const PriceLimitBounds& bounds) noexcept;

}  // namespace backtest
