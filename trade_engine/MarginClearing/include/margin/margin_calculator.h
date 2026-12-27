#pragma once

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "margin/position_ledger.h"
#include "margin/risk_tier.h"
#include "margin/types.h"

namespace margin {

enum class [[nodiscard]] MarginCalcStatus : std::uint8_t {
  kOk = 0,
  kInvalidPosition,
  kInvalidPrice,
  kInvalidMultiplier,
  kInvalidLeverage,
  kEmptyRiskTable,
  kInvalidTier,
  kOverflow,
};

struct MarginMetrics {
  MarginCalcStatus status{MarginCalcStatus::kOk};
  Int128 notional{0};              // 1e8 scaled |Q| * M * P_m / 1e8 (rounded up)
  Amount unrealized_pnl{0};        // 1e8 scaled, DivRoundDown (conservative)
  Amount initial_margin{0};        // 1e8 scaled, DivRoundUp
  Amount maint_margin{0};          // 1e8 scaled, floor(N * m / 1e4) - D (clamped >= 0)
  Amount close_fee{0};             // 1e8 scaled, DivRoundUp(N * f / 1e4)
  Amount equity{0};                // 1e8 scaled: W + uPnL
  Amount available_margin{0};      // 1e8 scaled: max(0, equity - MM - close_fee)
  Bps risk_ratio_bps{0};           // ceil((MM + close_fee) * 10000 / equity);
                                   // INT64_MAX if equity < 0, or equity == 0
                                   // with required > 0; >= 10000 means breach
  Price liquidation_price{0};      // 1e8 scaled, clamped >= 0
  Price bankruptcy_price{0};       // 1e8 scaled, clamped >= 0
  std::size_t tier_index{0};       // index of final tier used for P_liq
  std::uint8_t liq_iterations{0};  // iterations used (<= kMaxLiqIterations)
  bool liq_converged{false};
};

class MarginCalculator {
 public:
  static constexpr std::uint8_t kMaxLiqIterations = 8;

  struct PositionValuation {
    MarginCalcStatus status{MarginCalcStatus::kOk};
    Amount unrealized_pnl{0};
    Amount maint_margin{0};
    Amount close_fee{0};
  };

  // Lightweight mark-to-market valuation without liquidation/bankruptcy
  // price iteration.
  [[nodiscard]] static PositionValuation EvaluatePosition(
      const Position& position, Price mark_price, Amount contract_multiplier,
      const RiskTierTable& tier_table) noexcept;

  // Linear contract metrics. available_equity_w is the isolated margin for
  // isolated positions, or the cross available equity computed by
  // ComputeCrossAvailableEquity for cross positions. leverage == 0 selects
  // the current tier's max_leverage.
  [[nodiscard]] static MarginMetrics Calculate(
      const Position& position, Price mark_price, Amount contract_multiplier,
      Amount available_equity_w, const RiskTierTable& tier_table,
      std::int64_t leverage = 0) noexcept;

  // Computes W = wallet_balance + sum_{k != i} uPnL_k
  //                - sum_{k != i} (MM_k + close_fee_k) over cross positions
  // other than target_position. Isolated positions are strictly skipped so
  // they can never touch the cross wallet. Leaves available_equity_out
  // unchanged on failure.
  [[nodiscard]] static MarginCalcStatus ComputeCrossAvailableEquity(
      Amount wallet_balance, const Position& target_position,
      const std::vector<Position>& all_account_positions,
      const std::unordered_map<SymbolId, Price>& mark_prices,
      const std::unordered_map<SymbolId, Amount>& contract_multipliers,
      const std::unordered_map<SymbolId, RiskTierTable>& tier_tables,
      Amount& available_equity_out) noexcept;

  // Convenience wrapper requiring kIsolated and using only
  // position.isolated_margin as W (never wallet_balance).
  [[nodiscard]] static MarginMetrics CalculateIsolated(
      const Position& position, Price mark_price, Amount contract_multiplier,
      const RiskTierTable& tier_table,
      std::int64_t leverage = 0) noexcept;
};

}  // namespace margin
