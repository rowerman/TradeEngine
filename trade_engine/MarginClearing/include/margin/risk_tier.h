#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "margin/types.h"

namespace margin {

struct RiskTier {
  Amount max_notional{0};        // 1e8 scaled upper bound (inclusive)
  std::int64_t max_leverage{0};  // integer leverage multiplier, > 0
  Bps maint_margin_bps{0};       // (0, kBpsScale)
  Bps close_fee_bps{0};          // [0, kBpsScale)
  Amount maint_amount{0};        // 1e8 scaled cumulative quick-deduction D
};

enum class [[nodiscard]] RiskTierStatus : std::uint8_t {
  kOk = 0,
  kEmpty,
  kInvalidNotionalOrder,
  kInvalidLeverage,
  kInvalidMarginOrFee,
  kImNotGreaterThanMm,
  kInvalidMaintAmount,
  kDiscontinuousBoundary,
  kOverflow,
};

struct [[nodiscard]] RiskTierValidationResult {
  RiskTierStatus status{RiskTierStatus::kOk};
  std::size_t tier_index{0};
};

class RiskTierTable {
 public:
  // Validates first and only commits on success, so a failed Load leaves any
  // previously loaded table untouched.
  [[nodiscard]] RiskTierValidationResult Load(std::vector<RiskTier> tiers);

  // Checks tier ordering, leverage/margin/fee bounds, IM > MM + close_fee, and
  // boundary continuity. Continuity uses DivRoundDown so it matches
  // ComputeNextMaintAmount, and requires curr_mm (and prev_mm) >= 0 at every
  // boundary so cumulative -1 tolerance drift cannot yield negative MM.
  [[nodiscard]] static RiskTierValidationResult Validate(
      const std::vector<RiskTier>& tiers) noexcept;

  [[nodiscard]] bool empty() const noexcept { return tiers_.empty(); }
  [[nodiscard]] std::size_t size() const noexcept { return tiers_.size(); }
  [[nodiscard]] const std::vector<RiskTier>& tiers() const noexcept {
    return tiers_;
  }

  // max_notional bounds are inclusive (<=). notional_1e8 <= 0 returns tier 0;
  // notional_1e8 > back().max_notional clamps to the highest tier; returns
  // nullptr only when the table is empty.
  [[nodiscard]] const RiskTier* FindTier(Int128 notional_1e8) const noexcept;

  // D_i = D_{i-1} + floor(B * (m_i - m_{i-1}) / kBpsScale) at
  // B = prev_tier.max_notional.
  [[nodiscard]] static RiskTierStatus ComputeNextMaintAmount(
      const RiskTier& prev_tier, Bps next_maint_margin_bps,
      Amount& maint_amount_out) noexcept;

 private:
  std::vector<RiskTier> tiers_;
};

}  // namespace margin
