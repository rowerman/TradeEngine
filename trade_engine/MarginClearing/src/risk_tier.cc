#include "margin/risk_tier.h"

#include <utility>

#include "margin/fixed_math.h"

namespace margin {
namespace {

[[nodiscard]] bool CheckedAdd128(Int128 a, Int128 b, Int128& out) noexcept {
  if (b > 0 && a > kInt128Max - b) {
    return false;
  }
  if (b < 0 && a < kInt128Min - b) {
    return false;
  }
  out = a + b;
  return true;
}

[[nodiscard]] RiskTierValidationResult MakeResult(RiskTierStatus status,
                                                  std::size_t tier_index) noexcept {
  RiskTierValidationResult result;
  result.status = status;
  result.tier_index = tier_index;
  return result;
}

[[nodiscard]] bool ValidMarginBps(Bps bps) noexcept {
  return bps > 0 && bps < kBpsScale;
}

}  // namespace

RiskTierValidationResult RiskTierTable::Validate(
    const std::vector<RiskTier>& tiers) noexcept {
  if (tiers.empty()) {
    return MakeResult(RiskTierStatus::kEmpty, 0);
  }

  for (std::size_t i = 0; i < tiers.size(); ++i) {
    const RiskTier& tier = tiers[i];

    if (tier.max_notional <= 0 ||
        (i > 0 && tier.max_notional <= tiers[i - 1].max_notional)) {
      return MakeResult(RiskTierStatus::kInvalidNotionalOrder, i);
    }
    if (tier.max_leverage <= 0) {
      return MakeResult(RiskTierStatus::kInvalidLeverage, i);
    }
    if (!ValidMarginBps(tier.maint_margin_bps) || tier.close_fee_bps < 0) {
      return MakeResult(RiskTierStatus::kInvalidMarginOrFee, i);
    }

    const Int128 margin_plus_fee =
        static_cast<Int128>(tier.maint_margin_bps) +
        static_cast<Int128>(tier.close_fee_bps);
    if (margin_plus_fee >= static_cast<Int128>(kBpsScale)) {
      return MakeResult(RiskTierStatus::kInvalidMarginOrFee, i);
    }

    Int128 leverage_margin = 0;
    if (!CheckedMul128(margin_plus_fee,
                       static_cast<Int128>(tier.max_leverage),
                       leverage_margin)) {
      return MakeResult(RiskTierStatus::kOverflow, i);
    }
    // Enforces IM > MM + close_fee at the tier's leverage so a position cannot
    // be liquidatable the instant it is opened.
    if (leverage_margin >= static_cast<Int128>(kBpsScale)) {
      return MakeResult(RiskTierStatus::kImNotGreaterThanMm, i);
    }

    if (i == 0) {
      if (tier.maint_amount != 0) {
        return MakeResult(RiskTierStatus::kInvalidMaintAmount, i);
      }
    } else if (tier.maint_amount < 0) {
      return MakeResult(RiskTierStatus::kInvalidMaintAmount, i);
    }

    if (i > 0) {
      const RiskTier& prev = tiers[i - 1];
      const Int128 boundary = static_cast<Int128>(prev.max_notional);
      Int128 prev_product = 0;
      Int128 curr_product = 0;
      if (!CheckedMul128(boundary,
                         static_cast<Int128>(prev.maint_margin_bps),
                         prev_product) ||
          !CheckedMul128(boundary,
                         static_cast<Int128>(tier.maint_margin_bps),
                         curr_product)) {
        return MakeResult(RiskTierStatus::kOverflow, i);
      }
      const Int128 prev_mm =
          DivRoundDown(prev_product, static_cast<Int128>(kBpsScale)) -
          static_cast<Int128>(prev.maint_amount);
      const Int128 curr_mm =
          DivRoundDown(curr_product, static_cast<Int128>(kBpsScale)) -
          static_cast<Int128>(tier.maint_amount);
      if (curr_mm < 0 || prev_mm < 0) {
        return MakeResult(RiskTierStatus::kInvalidMaintAmount, i);
      }
      const Int128 diff = curr_mm - prev_mm;
      if (diff < -1 || diff > 1) {
        return MakeResult(RiskTierStatus::kDiscontinuousBoundary, i);
      }
    }
  }

  return MakeResult(RiskTierStatus::kOk, 0);
}

RiskTierValidationResult RiskTierTable::Load(std::vector<RiskTier> tiers) {
  const RiskTierValidationResult result = Validate(tiers);
  if (result.status != RiskTierStatus::kOk) {
    return result;
  }
  tiers_ = std::move(tiers);
  return result;
}

const RiskTier* RiskTierTable::FindTier(Int128 notional_1e8) const noexcept {
  if (tiers_.empty()) {
    return nullptr;
  }
  for (const RiskTier& tier : tiers_) {
    if (notional_1e8 <= static_cast<Int128>(tier.max_notional)) {
      return &tier;
    }
  }
  return &tiers_.back();
}

RiskTierStatus RiskTierTable::ComputeNextMaintAmount(
    const RiskTier& prev_tier, Bps next_maint_margin_bps,
    Amount& maint_amount_out) noexcept {
  if (prev_tier.max_notional <= 0) {
    return RiskTierStatus::kInvalidNotionalOrder;
  }
  if (!ValidMarginBps(prev_tier.maint_margin_bps) ||
      !ValidMarginBps(next_maint_margin_bps)) {
    return RiskTierStatus::kInvalidMarginOrFee;
  }
  if (prev_tier.maint_amount < 0) {
    return RiskTierStatus::kInvalidMaintAmount;
  }

  const Int128 delta_bps =
      static_cast<Int128>(next_maint_margin_bps) -
      static_cast<Int128>(prev_tier.maint_margin_bps);
  Int128 product = 0;
  if (!CheckedMul128(static_cast<Int128>(prev_tier.max_notional), delta_bps,
                     product)) {
    return RiskTierStatus::kOverflow;
  }
  const Int128 delta = DivRoundDown(product, static_cast<Int128>(kBpsScale));
  Int128 total = 0;
  if (!CheckedAdd128(static_cast<Int128>(prev_tier.maint_amount), delta,
                     total)) {
    return RiskTierStatus::kOverflow;
  }
  if (total < 0) {
    return RiskTierStatus::kInvalidMaintAmount;
  }
  Amount result = 0;
  if (!CheckedNarrowToInt64(total, result)) {
    return RiskTierStatus::kOverflow;
  }
  maint_amount_out = result;
  return RiskTierStatus::kOk;
}

}  // namespace margin
