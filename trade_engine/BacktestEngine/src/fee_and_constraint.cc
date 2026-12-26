#include "backtest/fee_and_constraint.h"

#include <limits>

namespace backtest {
namespace {

__extension__ using UInt128 = unsigned __int128;

static_assert(sizeof(UInt128) == 16);

constexpr UInt128 kUInt128Max = ~static_cast<UInt128>(0);
constexpr UInt128 kMaxPrice =
    static_cast<UInt128>(std::numeric_limits<trading::Price>::max());

bool FitsPrice(UInt128 value) noexcept { return value <= kMaxPrice; }

bool CheckedMul(UInt128 a, UInt128 b, UInt128* out) noexcept {
  if (a != 0 && b > kUInt128Max / a) {
    return false;
  }
  *out = a * b;
  return true;
}

// Returns ceil(notional * ppm / kPpmScale) ceil-rounded to a multiple of
// rounding_unit, all in fixed-point currency units.
bool CeilFee(UInt128 notional, std::int64_t ppm, UInt128 rounding_unit,
             UInt128* out_fee) noexcept {
  if (ppm < 0 || rounding_unit == 0) {
    return false;
  }
  UInt128 numerator = 0;
  if (!CheckedMul(notional, static_cast<UInt128>(ppm), &numerator)) {
    return false;
  }
  UInt128 denominator = 0;
  if (!CheckedMul(static_cast<UInt128>(kPpmScale), rounding_unit,
                  &denominator) ||
      denominator == 0) {
    return false;
  }
  UInt128 units = numerator / denominator;
  if (numerator % denominator != 0) {
    if (units == kUInt128Max) {
      return false;
    }
    ++units;
  }
  UInt128 fee = 0;
  if (!CheckedMul(units, rounding_unit, &fee)) {
    return false;
  }
  *out_fee = fee;
  return true;
}

}  // namespace

bool FeeModel::ComputeIncrementalFee(trading::Side side,
                                     trading::Price fill_price,
                                     trading::Qty fill_qty,
                                     OrderFeeState* state,
                                     FeeBreakdown* out) const noexcept {
  if (state == nullptr || out == nullptr) {
    return false;
  }
  if (fill_price <= 0 || fill_qty <= 0) {
    return false;
  }
  if (side != trading::Side::kBuy && side != trading::Side::kSell) {
    return false;
  }
  if (config_.commission_ppm < 0 || config_.min_commission < 0 ||
      config_.stamp_tax_ppm < 0 || config_.transfer_fee_ppm < 0 ||
      config_.rounding_unit <= 0) {
    return false;
  }
  if (state->cum_notional < 0 || state->cum_commission_charged < 0 ||
      state->cum_stamp_tax_charged < 0 ||
      state->cum_transfer_fee_charged < 0) {
    return false;
  }
  if (state->fill_count > 0 && state->side != side) {
    return false;
  }

  const UInt128 price = static_cast<UInt128>(fill_price);
  const UInt128 qty = static_cast<UInt128>(fill_qty);
  UInt128 fill_notional = 0;
  if (!CheckedMul(price, qty, &fill_notional)) {
    return false;
  }
  if (!FitsPrice(fill_notional)) {
    return false;
  }

  const UInt128 new_cum_notional =
      static_cast<UInt128>(state->cum_notional) + fill_notional;
  if (!FitsPrice(new_cum_notional)) {
    return false;
  }

  const UInt128 rounding_unit = static_cast<UInt128>(config_.rounding_unit);

  // Commission: cumulative target rate rounded up to rounding_unit, then
  // floored by the per-order minimum. Incremental charge is the delta from
  // what this order has already paid, which is always >= 0 because the
  // cumulative target is non-decreasing.
  UInt128 raw_target_commission = 0;
  if (!CeilFee(new_cum_notional, config_.commission_ppm, rounding_unit,
               &raw_target_commission)) {
    return false;
  }
  UInt128 target_commission = raw_target_commission;
  UInt128 min_commission = static_cast<UInt128>(config_.min_commission);
  if (min_commission % rounding_unit != 0) {
    if (!CheckedMul(min_commission / rounding_unit + 1, rounding_unit,
                    &min_commission) ||
        !FitsPrice(min_commission)) {
      return false;
    }
  }
  if (min_commission > target_commission) {
    target_commission = min_commission;
  }
  if (!FitsPrice(target_commission)) {
    return false;
  }
  const UInt128 charged_commission =
      static_cast<UInt128>(state->cum_commission_charged);
  if (target_commission < charged_commission) {
    return false;
  }
  const UInt128 incremental_commission =
      target_commission - charged_commission;
  if (!FitsPrice(incremental_commission)) {
    return false;
  }

  // Stamp tax: sell side only, same cumulative ceil approach.
  const UInt128 charged_stamp_tax =
      static_cast<UInt128>(state->cum_stamp_tax_charged);
  UInt128 target_stamp_tax = charged_stamp_tax;
  UInt128 incremental_stamp_tax = 0;
  if (side == trading::Side::kSell) {
    if (!CeilFee(new_cum_notional, config_.stamp_tax_ppm, rounding_unit,
                 &target_stamp_tax)) {
      return false;
    }
    if (!FitsPrice(target_stamp_tax)) {
      return false;
    }
    if (target_stamp_tax < charged_stamp_tax) {
      return false;
    }
    incremental_stamp_tax = target_stamp_tax - charged_stamp_tax;
    if (!FitsPrice(incremental_stamp_tax)) {
      return false;
    }
  }

  // Transfer fee: charged on both sides, same cumulative ceil approach.
  UInt128 target_transfer_fee = 0;
  if (!CeilFee(new_cum_notional, config_.transfer_fee_ppm, rounding_unit,
               &target_transfer_fee)) {
    return false;
  }
  if (!FitsPrice(target_transfer_fee)) {
    return false;
  }
  const UInt128 charged_transfer_fee =
      static_cast<UInt128>(state->cum_transfer_fee_charged);
  if (target_transfer_fee < charged_transfer_fee) {
    return false;
  }
  const UInt128 incremental_transfer_fee =
      target_transfer_fee - charged_transfer_fee;
  if (!FitsPrice(incremental_transfer_fee)) {
    return false;
  }

  if (!FitsPrice(incremental_commission + incremental_stamp_tax +
                 incremental_transfer_fee)) {
    return false;
  }

  state->side = side;
  state->cum_notional = static_cast<trading::Price>(new_cum_notional);
  state->cum_commission_charged =
      static_cast<trading::Price>(target_commission);
  state->cum_stamp_tax_charged = static_cast<trading::Price>(target_stamp_tax);
  state->cum_transfer_fee_charged =
      static_cast<trading::Price>(target_transfer_fee);
  ++state->fill_count;

  out->notional = static_cast<trading::Price>(fill_notional);
  out->commission = static_cast<trading::Price>(incremental_commission);
  out->stamp_tax = static_cast<trading::Price>(incremental_stamp_tax);
  out->transfer_fee = static_cast<trading::Price>(incremental_transfer_fee);
  return true;
}

std::optional<trading::Price> FeeModel::EstimateOrderFee(
    trading::Side side, trading::Price limit_price,
    trading::Qty qty) const noexcept {
  OrderFeeState state{};
  FeeBreakdown breakdown{};
  if (!ComputeIncrementalFee(side, limit_price, qty, &state, &breakdown)) {
    return std::nullopt;
  }
  const UInt128 total = static_cast<UInt128>(breakdown.commission) +
                        static_cast<UInt128>(breakdown.stamp_tax) +
                        static_cast<UInt128>(breakdown.transfer_fee);
  if (!FitsPrice(total)) {
    return std::nullopt;
  }
  return static_cast<trading::Price>(total);
}

PriceLimitAction CheckOrderPriceLimit(
    trading::Side side, trading::OrderType order_type, trading::Price price,
    const PriceLimitBounds& bounds) noexcept {
  if (order_type == trading::OrderType::kMarket) {
    return PriceLimitAction::kAllow;
  }
  if (bounds.limit_up > 0 && price > bounds.limit_up) {
    return PriceLimitAction::kRejectOutOfLimit;
  }
  if (bounds.limit_down > 0 && price < bounds.limit_down) {
    return PriceLimitAction::kRejectOutOfLimit;
  }
  if (side == trading::Side::kBuy && bounds.limit_up > 0 &&
      price == bounds.limit_up) {
    return PriceLimitAction::kAllowQueueOnly;
  }
  if (side == trading::Side::kSell && bounds.limit_down > 0 &&
      price == bounds.limit_down) {
    return PriceLimitAction::kAllowQueueOnly;
  }
  return PriceLimitAction::kAllow;
}

bool IsLimitUpSealed(trading::Price high, trading::Price low,
                     const PriceLimitBounds& bounds) noexcept {
  return bounds.limit_up > 0 && low >= bounds.limit_up &&
         high >= bounds.limit_up;
}

bool IsLimitDownSealed(trading::Price high, trading::Price low,
                       const PriceLimitBounds& bounds) noexcept {
  return bounds.limit_down > 0 && high <= bounds.limit_down &&
         low <= bounds.limit_down;
}

bool CanOrderFillOnBar(trading::Side side, trading::Price bar_high,
                       trading::Price bar_low,
                       const PriceLimitBounds& bounds) noexcept {
  if (bar_high < bar_low) {
    return false;
  }
  if (side == trading::Side::kBuy) {
    return !IsLimitUpSealed(bar_high, bar_low, bounds);
  }
  if (side == trading::Side::kSell) {
    return !IsLimitDownSealed(bar_high, bar_low, bounds);
  }
  return false;
}

bool IsExecPriceWithinLimits(trading::Price exec_price,
                             const PriceLimitBounds& bounds) noexcept {
  if (bounds.limit_up > 0 && exec_price > bounds.limit_up) {
    return false;
  }
  if (bounds.limit_down > 0 && exec_price < bounds.limit_down) {
    return false;
  }
  return true;
}

bool CanFillAtLimit(trading::Side side, trading::Price order_price,
                    trading::Price exec_price,
                    const PriceLimitBounds& bounds) noexcept {
  if (exec_price <= 0) {
    return false;
  }
  if (!IsExecPriceWithinLimits(exec_price, bounds)) {
    return false;
  }
  if (order_price <= 0) {
    return true;
  }
  if (side == trading::Side::kBuy) {
    return exec_price <= order_price;
  }
  if (side == trading::Side::kSell) {
    return exec_price >= order_price;
  }
  return false;
}

}  // namespace backtest
