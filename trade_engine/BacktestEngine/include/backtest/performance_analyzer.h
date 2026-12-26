#pragma once

#include <cstddef>
#include <span>
#include <vector>

#include "backtest/events.h"
#include "trading_common/fixed_point.h"
#include "trading_common/types.h"

namespace backtest {

// v1 assumes adjusted / corporate-action-free price and equity data. Dynamic
// dividend and split adjustment is explicitly a non-goal of F3.1.
inline constexpr double kTradingDaysPerYear = 252.0;

struct EquityPoint {
  TimestampNs ts_ns{0};
  // Fixed-point currency at trading::kPriceScale = 10'000.
  trading::Price equity{0};
};

struct PerformanceConfig {
  // Annual risk-free rate (e.g. 0.02 = 2%). Non-finite or negative values
  // are sanitized to 0.0.
  double risk_free_rate_annual{0.0};
  // Frozen annualization factor of 252 trading days. Non-finite or
  // non-positive values are sanitized back to kTradingDaysPerYear.
  double annualization_factor{kTradingDaysPerYear};
};

// Non-negative fractional drawdown in [0, 1+].
struct DrawdownPoint {
  TimestampNs ts_ns{0};
  double drawdown{0.0};
};

struct PerformanceMetrics {
  // N = number of daily return samples (equity_curve.size() - 1 when >= 2).
  std::size_t num_periods{0};
  // (E_end - E_start) / E_start.
  double total_return{0.0};
  // (1 + total_return)^(annualization_factor / N) - 1.
  double annual_return{0.0};
  // Sample std(r_d) * sqrt(annualization_factor).
  double annual_volatility{0.0};
  // (mean(r_d - rf_d) / std(r_d)) * sqrt(annualization_factor).
  double sharpe_ratio{0.0};
  // (mean(r_d - rf_d) / sqrt(sum(min(0, r_d - rf_d)^2) / N)) *
  // sqrt(annualization_factor). The downside deviation denominator is the
  // TOTAL sample count N, not only the count of negative-return days.
  double sortino_ratio{0.0};
  // max((peak - equity) / peak), always >= 0.0.
  double max_drawdown{0.0};
  // annual_return / max_drawdown, 0.0 when max_drawdown == 0.0.
  double calmar_ratio{0.0};
  // One-way equivalent turnover:
  // total_two_sided_traded_notional / (2.0 * mean_equity), 0.0 when
  // mean_equity <= 0.
  double turnover{0.0};
  // Mean equity in yuan for reporting clarity.
  double mean_equity{0.0};
  double risk_free_rate_annual{0.0};
  double annualization_factor{kTradingDaysPerYear};
  // Same length as the input equity curve.
  std::vector<DrawdownPoint> drawdown_series{};
};

class PerformanceAnalyzer {
 public:
  explicit PerformanceAnalyzer(PerformanceConfig config = {});

  // Daily risk-free conversion uses the linear convention
  // rf_d = risk_free_rate_annual / annualization_factor.
  // Sample variance uses divisor N - 1; Sortino downside deviation uses
  // divisor N (total sample count). All edge cases return finite values.
  PerformanceMetrics Analyze(
      std::span<const EquityPoint> equity_curve,
      trading::Price total_two_sided_notional = 0) const;

 private:
  PerformanceConfig config_{};
};

}  // namespace backtest
