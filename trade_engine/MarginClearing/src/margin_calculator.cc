#include "margin/margin_calculator.h"

#include <limits>

#include "margin/fixed_math.h"

namespace margin {
namespace {

constexpr Int128 kScale = static_cast<Int128>(kClearingScale);
constexpr Int128 kBps = static_cast<Int128>(kBpsScale);
constexpr Int128 kInt64Max = static_cast<Int128>(std::numeric_limits<Amount>::max());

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

[[nodiscard]] bool CheckedSub128(Int128 a, Int128 b, Int128& out) noexcept {
  if (b > 0 && a < kInt128Min + b) {
    return false;
  }
  if (b < 0 && a > kInt128Max + b) {
    return false;
  }
  out = a - b;
  return true;
}

// Denominator must be strictly positive; never throws.
[[nodiscard]] bool SafeDivRoundDown(Int128 numerator, Int128 denominator,
                                    Int128& out) noexcept {
  if (denominator <= 0) {
    return false;
  }
  Int128 quotient = numerator / denominator;
  const Int128 remainder = numerator % denominator;
  if (remainder < 0) {
    quotient -= 1;
  }
  out = quotient;
  return true;
}

// Denominator must be strictly positive; never throws.
[[nodiscard]] bool SafeDivRoundUp(Int128 numerator, Int128 denominator,
                                  Int128& out) noexcept {
  if (denominator <= 0) {
    return false;
  }
  Int128 quotient = numerator / denominator;
  const Int128 remainder = numerator % denominator;
  if (remainder > 0) {
    quotient += 1;
  }
  out = quotient;
  return true;
}

[[nodiscard]] MarginMetrics MakeError(MarginCalcStatus status) noexcept {
  MarginMetrics metrics;
  metrics.status = status;
  return metrics;
}

[[nodiscard]] bool TierFeeBoundsValid(const RiskTier& tier) noexcept {
  if (tier.maint_margin_bps < 0 || tier.close_fee_bps < 0 ||
      tier.maint_margin_bps >= kBpsScale || tier.close_fee_bps >= kBpsScale) {
    return false;
  }
  return static_cast<Int128>(tier.maint_margin_bps) +
             static_cast<Int128>(tier.close_fee_bps) <
         kBps;
}

[[nodiscard]] bool SafeNarrow(Int128 value, Amount& out) noexcept {
  return CheckedNarrowToInt64(value, out);
}

[[nodiscard]] MarginCalcStatus ComputePositionValuation(
    const Position& position, Price mark_price, Amount contract_multiplier,
    const RiskTierTable& tier_table, Amount& upnl_out, Amount& mm_out,
    Amount& close_fee_out) noexcept {
  upnl_out = 0;
  mm_out = 0;
  close_fee_out = 0;

  if (position.signed_qty == 0 || position.entry_price <= 0) {
    return MarginCalcStatus::kInvalidPosition;
  }
  if (mark_price <= 0) {
    return MarginCalcStatus::kInvalidPrice;
  }
  if (contract_multiplier <= 0) {
    return MarginCalcStatus::kInvalidMultiplier;
  }
  if (tier_table.empty()) {
    return MarginCalcStatus::kEmptyRiskTable;
  }

  const bool is_long = position.signed_qty > 0;
  const Int128 abs_qty =
      is_long ? static_cast<Int128>(position.signed_qty)
              : -static_cast<Int128>(position.signed_qty);
  Int128 qm = 0;
  if (!CheckedMul128(abs_qty, static_cast<Int128>(contract_multiplier), qm) ||
      qm <= 0) {
    return MarginCalcStatus::kOverflow;
  }

  Int128 notional = 0;
  {
    Int128 product = 0;
    if (!CheckedMul128(qm, static_cast<Int128>(mark_price), product) ||
        !SafeDivRoundUp(product, kScale, notional)) {
      return MarginCalcStatus::kOverflow;
    }
  }
  const RiskTier* tier = tier_table.FindTier(notional);
  if (tier == nullptr) {
    return MarginCalcStatus::kEmptyRiskTable;
  }
  if (!TierFeeBoundsValid(*tier)) {
    return MarginCalcStatus::kInvalidTier;
  }

  // Unrealized PnL: DivRoundDown(Q * M * (P_m - E), kClearingScale).
  {
    Int128 q_times_m = 0;
    const Int128 price_diff =
        static_cast<Int128>(mark_price) -
        static_cast<Int128>(position.entry_price);
    Int128 product = 0;
    Int128 upnl = 0;
    if (!CheckedMul128(static_cast<Int128>(position.signed_qty),
                       static_cast<Int128>(contract_multiplier), q_times_m) ||
        !CheckedMul128(q_times_m, price_diff, product) ||
        !SafeDivRoundDown(product, kScale, upnl) ||
        !SafeNarrow(upnl, upnl_out)) {
      return MarginCalcStatus::kOverflow;
    }
  }

  // Maintenance margin: max(0, floor(notional * m / 1e4) - D).
  {
    Int128 product = 0;
    Int128 per_bps = 0;
    if (!CheckedMul128(notional,
                       static_cast<Int128>(tier->maint_margin_bps),
                       product) ||
        !SafeDivRoundDown(product, kBps, per_bps)) {
      return MarginCalcStatus::kOverflow;
    }
    Int128 mm = 0;
    if (!CheckedSub128(per_bps,
                       static_cast<Int128>(tier->maint_amount), mm)) {
      return MarginCalcStatus::kOverflow;
    }
    if (mm < 0) {
      mm = 0;
    }
    if (!SafeNarrow(mm, mm_out)) {
      return MarginCalcStatus::kOverflow;
    }
  }

  // Close fee: ceil(notional * f / 1e4).
  {
    Int128 product = 0;
    Int128 fee = 0;
    if (!CheckedMul128(notional,
                       static_cast<Int128>(tier->close_fee_bps), product) ||
        !SafeDivRoundUp(product, kBps, fee) ||
        !SafeNarrow(fee, close_fee_out)) {
      return MarginCalcStatus::kOverflow;
    }
  }

  return MarginCalcStatus::kOk;
}

}  // namespace

MarginCalculator::PositionValuation MarginCalculator::EvaluatePosition(
    const Position& position, Price mark_price, Amount contract_multiplier,
    const RiskTierTable& tier_table) noexcept {
  PositionValuation valuation;
  Amount upnl = 0;
  Amount mm = 0;
  Amount close_fee = 0;
  valuation.status = ComputePositionValuation(
      position, mark_price, contract_multiplier, tier_table, upnl, mm,
      close_fee);
  if (valuation.status == MarginCalcStatus::kOk) {
    valuation.unrealized_pnl = upnl;
    valuation.maint_margin = mm;
    valuation.close_fee = close_fee;
  }
  return valuation;
}

MarginMetrics MarginCalculator::Calculate(
    const Position& position, Price mark_price, Amount contract_multiplier,
    Amount available_equity_w, const RiskTierTable& tier_table,
    std::int64_t leverage) noexcept {
  Amount upnl = 0;
  Amount mm = 0;
  Amount close_fee = 0;
  const MarginCalcStatus valuation_status = ComputePositionValuation(
      position, mark_price, contract_multiplier, tier_table, upnl, mm,
      close_fee);
  if (valuation_status != MarginCalcStatus::kOk) {
    return MakeError(valuation_status);
  }

  const bool is_long = position.signed_qty > 0;
  const Int128 abs_qty =
      is_long ? static_cast<Int128>(position.signed_qty)
              : -static_cast<Int128>(position.signed_qty);

  Int128 qm = 0;
  if (!CheckedMul128(abs_qty, static_cast<Int128>(contract_multiplier), qm) ||
      qm <= 0) {
    return MakeError(MarginCalcStatus::kOverflow);
  }

  MarginMetrics metrics;
  metrics.unrealized_pnl = upnl;
  metrics.maint_margin = mm;
  metrics.close_fee = close_fee;

  Int128 notional = 0;
  {
    Int128 product = 0;
    if (!CheckedMul128(qm, static_cast<Int128>(mark_price), product) ||
        !SafeDivRoundUp(product, kScale, notional)) {
      return MakeError(MarginCalcStatus::kOverflow);
    }
  }
  metrics.notional = notional;

  const std::vector<RiskTier>& tiers = tier_table.tiers();
  const RiskTier* initial_tier = tier_table.FindTier(notional);
  if (initial_tier == nullptr) {
    return MakeError(MarginCalcStatus::kEmptyRiskTable);
  }
  const std::size_t initial_index =
      static_cast<std::size_t>(initial_tier - tiers.data());

  if (initial_tier->max_leverage <= 0) {
    return MakeError(MarginCalcStatus::kInvalidLeverage);
  }
  std::int64_t leverage_used = leverage;
  if (leverage_used == 0) {
    leverage_used = initial_tier->max_leverage;
  }
  if (leverage_used < 1 || leverage_used > initial_tier->max_leverage) {
    return MakeError(MarginCalcStatus::kInvalidLeverage);
  }

  // Initial margin: ceil(notional / leverage).
  {
    Int128 im = 0;
    if (!SafeDivRoundUp(notional, static_cast<Int128>(leverage_used), im) ||
        !SafeNarrow(im, metrics.initial_margin)) {
      return MakeError(MarginCalcStatus::kOverflow);
    }
  }

  Int128 equity = 0;
  if (!CheckedAdd128(static_cast<Int128>(available_equity_w),
                     static_cast<Int128>(metrics.unrealized_pnl), equity) ||
      !SafeNarrow(equity, metrics.equity)) {
    return MakeError(MarginCalcStatus::kOverflow);
  }

  const Int128 required =
      static_cast<Int128>(metrics.maint_margin) +
      static_cast<Int128>(metrics.close_fee);

  // Risk ratio in bps, rounded up and clamped at INT64_MAX.
  if (equity < 0) {
    metrics.risk_ratio_bps = std::numeric_limits<Bps>::max();
  } else if (equity == 0) {
    metrics.risk_ratio_bps =
        required > 0 ? std::numeric_limits<Bps>::max() : 0;
  } else {
    Int128 product = 0;
    Int128 ratio = 0;
    if (!CheckedMul128(required, kBps, product) ||
        !SafeDivRoundUp(product, equity, ratio)) {
      return MakeError(MarginCalcStatus::kOverflow);
    }
    if (ratio >= kInt64Max) {
      metrics.risk_ratio_bps = std::numeric_limits<Bps>::max();
    } else {
      metrics.risk_ratio_bps = static_cast<Bps>(ratio);
    }
  }

  {
    Int128 available = equity - required;
    if (available < 0) {
      available = 0;
    }
    if (!SafeNarrow(available, metrics.available_margin)) {
      return MakeError(MarginCalcStatus::kOverflow);
    }
  }

  Int128 qm_entry = 0;
  Int128 w_scale = 0;
  if (!CheckedMul128(qm, static_cast<Int128>(position.entry_price),
                     qm_entry) ||
      !CheckedMul128(static_cast<Int128>(available_equity_w), kScale,
                     w_scale)) {
    return MakeError(MarginCalcStatus::kOverflow);
  }

  // P_liq fixed-point iteration over risk tiers.
  std::size_t current_index = initial_index;
  std::size_t final_index = initial_index;
  Int128 p_liq = 0;
  std::uint8_t iterations = 0;
  bool converged = false;
  Int128 best_p_liq = 0;
  std::size_t best_tier_index = initial_index;
  bool has_best = false;
  std::size_t visited_tiers[kMaxLiqIterations] = {};
  std::uint8_t visited_count = 0;

  for (std::uint8_t iter = 0; iter < kMaxLiqIterations; ++iter) {
    iterations = static_cast<std::uint8_t>(iter + 1);
    visited_tiers[visited_count] = current_index;
    ++visited_count;
    const RiskTier& tier = tiers[current_index];
    if (!TierFeeBoundsValid(tier)) {
      return MakeError(MarginCalcStatus::kInvalidTier);
    }

    Int128 w_plus_d = 0;
    if (!CheckedAdd128(static_cast<Int128>(available_equity_w),
                       static_cast<Int128>(tier.maint_amount), w_plus_d) ||
        !CheckedMul128(w_plus_d, kScale, w_plus_d)) {
      return MakeError(MarginCalcStatus::kOverflow);
    }

    Int128 base = 0;
    if (is_long) {
      if (!CheckedSub128(qm_entry, w_plus_d, base)) {
        return MakeError(MarginCalcStatus::kOverflow);
      }
    } else {
      if (!CheckedAdd128(qm_entry, w_plus_d, base)) {
        return MakeError(MarginCalcStatus::kOverflow);
      }
    }

    Int128 numerator = 0;
    if (!CheckedMul128(base, kBps, numerator)) {
      return MakeError(MarginCalcStatus::kOverflow);
    }

    const Int128 sum_bps = static_cast<Int128>(tier.maint_margin_bps) +
                           static_cast<Int128>(tier.close_fee_bps);
    Int128 denominator = 0;
    if (is_long) {
      if (!CheckedMul128(qm, kBps - sum_bps, denominator)) {
        return MakeError(MarginCalcStatus::kOverflow);
      }
    } else {
      if (!CheckedMul128(qm, kBps + sum_bps, denominator)) {
        return MakeError(MarginCalcStatus::kOverflow);
      }
    }

    if (numerator <= 0) {
      p_liq = 0;
    } else if (is_long) {
      if (!SafeDivRoundUp(numerator, denominator, p_liq)) {
        return MakeError(MarginCalcStatus::kOverflow);
      }
    } else {
      if (!SafeDivRoundDown(numerator, denominator, p_liq)) {
        return MakeError(MarginCalcStatus::kOverflow);
      }
    }

    if (!has_best || (is_long ? p_liq > best_p_liq : p_liq < best_p_liq)) {
      best_p_liq = p_liq;
      best_tier_index = current_index;
      has_best = true;
    }

    Int128 notional_at_liq = 0;
    {
      Int128 product = 0;
      if (!CheckedMul128(qm, p_liq, product) ||
          !SafeDivRoundUp(product, kScale, notional_at_liq)) {
        return MakeError(MarginCalcStatus::kOverflow);
      }
    }
    const RiskTier* next_tier = tier_table.FindTier(notional_at_liq);
    if (next_tier == nullptr) {
      return MakeError(MarginCalcStatus::kEmptyRiskTable);
    }
    const std::size_t next_index =
        static_cast<std::size_t>(next_tier - tiers.data());
    if (next_index == current_index) {
      converged = true;
      final_index = current_index;
      break;
    }
    bool next_visited = false;
    for (std::uint8_t v = 0; v < visited_count; ++v) {
      if (visited_tiers[v] == next_index) {
        next_visited = true;
        break;
      }
    }
    if (next_visited) {
      break;
    }
    current_index = next_index;
  }

  if (!converged) {
    p_liq = best_p_liq;
    final_index = best_tier_index;
  }

  if (!SafeNarrow(p_liq, metrics.liquidation_price)) {
    return MakeError(MarginCalcStatus::kOverflow);
  }
  metrics.tier_index = final_index;
  metrics.liq_iterations = iterations;
  metrics.liq_converged = converged;

  // Bankruptcy price with m = 0, D = 0 fixed-point over close-fee tiers.
  {
    Int128 base = 0;
    if (is_long) {
      if (!CheckedSub128(qm_entry, w_scale, base)) {
        return MakeError(MarginCalcStatus::kOverflow);
      }
    } else {
      if (!CheckedAdd128(qm_entry, w_scale, base)) {
        return MakeError(MarginCalcStatus::kOverflow);
      }
    }
    Int128 numerator = 0;
    if (!CheckedMul128(base, kBps, numerator)) {
      return MakeError(MarginCalcStatus::kOverflow);
    }

    std::size_t bk_index = final_index;
    Int128 p_bk = 0;
    Int128 best_p_bk = 0;
    bool has_best_bk = false;
    bool converged_bk = false;
    std::size_t bk_visited[kMaxLiqIterations] = {};
    std::uint8_t bk_visited_count = 0;

    for (std::uint8_t iter = 0; iter < kMaxLiqIterations; ++iter) {
      bk_visited[bk_visited_count] = bk_index;
      ++bk_visited_count;
      const RiskTier& tier = tiers[bk_index];
      if (!TierFeeBoundsValid(tier)) {
        return MakeError(MarginCalcStatus::kInvalidTier);
      }
      Int128 denominator = 0;
      const Int128 fee_bps = static_cast<Int128>(tier.close_fee_bps);
      if (is_long) {
        if (!CheckedMul128(qm, kBps - fee_bps, denominator)) {
          return MakeError(MarginCalcStatus::kOverflow);
        }
      } else {
        if (!CheckedMul128(qm, kBps + fee_bps, denominator)) {
          return MakeError(MarginCalcStatus::kOverflow);
        }
      }
      if (numerator <= 0) {
        p_bk = 0;
      } else if (is_long) {
        if (!SafeDivRoundUp(numerator, denominator, p_bk)) {
          return MakeError(MarginCalcStatus::kOverflow);
        }
      } else {
        if (!SafeDivRoundDown(numerator, denominator, p_bk)) {
          return MakeError(MarginCalcStatus::kOverflow);
        }
      }

      if (!has_best_bk ||
          (is_long ? p_bk > best_p_bk : p_bk < best_p_bk)) {
        best_p_bk = p_bk;
        has_best_bk = true;
      }

      Int128 notional_at_bk = 0;
      {
        Int128 product = 0;
        if (!CheckedMul128(qm, p_bk, product) ||
            !SafeDivRoundUp(product, kScale, notional_at_bk)) {
          return MakeError(MarginCalcStatus::kOverflow);
        }
      }
      const RiskTier* next_tier = tier_table.FindTier(notional_at_bk);
      if (next_tier == nullptr) {
        return MakeError(MarginCalcStatus::kEmptyRiskTable);
      }
      const std::size_t next_index =
          static_cast<std::size_t>(next_tier - tiers.data());
      if (next_index == bk_index) {
        converged_bk = true;
        break;
      }
      bool next_visited = false;
      for (std::uint8_t v = 0; v < bk_visited_count; ++v) {
        if (bk_visited[v] == next_index) {
          next_visited = true;
          break;
        }
      }
      if (next_visited) {
        break;
      }
      bk_index = next_index;
    }

    if (!converged_bk) {
      p_bk = best_p_bk;
    }

    if (!SafeNarrow(p_bk, metrics.bankruptcy_price)) {
      return MakeError(MarginCalcStatus::kOverflow);
    }
  }

  metrics.status = MarginCalcStatus::kOk;
  return metrics;
}

MarginCalcStatus MarginCalculator::ComputeCrossAvailableEquity(
    Amount wallet_balance, const Position& target_position,
    const std::vector<Position>& all_account_positions,
    const std::unordered_map<SymbolId, Price>& mark_prices,
    const std::unordered_map<SymbolId, Amount>& contract_multipliers,
    const std::unordered_map<SymbolId, RiskTierTable>& tier_tables,
    Amount& available_equity_out) noexcept {
  Int128 total = static_cast<Int128>(wallet_balance);

  for (const Position& pos : all_account_positions) {
    if (pos.account_id != target_position.account_id) {
      continue;
    }
    if (pos.symbol_id == target_position.symbol_id) {
      continue;
    }
    if (pos.margin_mode != MarginMode::kCross || pos.signed_qty == 0) {
      continue;
    }

    const auto mark_it = mark_prices.find(pos.symbol_id);
    if (mark_it == mark_prices.end()) {
      return MarginCalcStatus::kInvalidPrice;
    }
    const auto mult_it = contract_multipliers.find(pos.symbol_id);
    if (mult_it == contract_multipliers.end()) {
      return MarginCalcStatus::kInvalidMultiplier;
    }
    const auto tier_it = tier_tables.find(pos.symbol_id);
    if (tier_it == tier_tables.end()) {
      return MarginCalcStatus::kEmptyRiskTable;
    }

    Amount upnl = 0;
    Amount mm = 0;
    Amount close_fee = 0;
    const MarginCalcStatus status = ComputePositionValuation(
        pos, mark_it->second, mult_it->second, tier_it->second, upnl, mm,
        close_fee);
    if (status != MarginCalcStatus::kOk) {
      return status;
    }

    if (!CheckedAdd128(total, static_cast<Int128>(upnl), total) ||
        !CheckedSub128(total, static_cast<Int128>(mm), total) ||
        !CheckedSub128(total, static_cast<Int128>(close_fee), total)) {
      return MarginCalcStatus::kOverflow;
    }
  }

  Amount result = 0;
  if (!CheckedNarrowToInt64(total, result)) {
    return MarginCalcStatus::kOverflow;
  }
  available_equity_out = result;
  return MarginCalcStatus::kOk;
}

MarginMetrics MarginCalculator::CalculateIsolated(
    const Position& position, Price mark_price, Amount contract_multiplier,
    const RiskTierTable& tier_table, std::int64_t leverage) noexcept {
  if (position.margin_mode != MarginMode::kIsolated ||
      position.isolated_margin < 0) {
    return MakeError(MarginCalcStatus::kInvalidPosition);
  }
  return Calculate(position, mark_price, contract_multiplier,
                   position.isolated_margin, tier_table, leverage);
}

}  // namespace margin
