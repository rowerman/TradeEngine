#include "backtest/performance_analyzer.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace backtest {
namespace {

bool IsFinite(double value) noexcept { return std::isfinite(value); }

PerformanceConfig SanitizeConfig(PerformanceConfig config) noexcept {
  if (!IsFinite(config.risk_free_rate_annual) ||
      config.risk_free_rate_annual < 0.0) {
    config.risk_free_rate_annual = 0.0;
  }
  if (!IsFinite(config.annualization_factor) ||
      config.annualization_factor <= 0.0) {
    config.annualization_factor = kTradingDaysPerYear;
  } else if (!IsFinite(config.risk_free_rate_annual /
                       config.annualization_factor)) {
    // Guard denormal annualization factors whose rf daily conversion
    // overflows.
    config.annualization_factor = kTradingDaysPerYear;
  }
  return config;
}

double FiniteOrZero(double value) noexcept {
  return IsFinite(value) ? value : 0.0;
}

double AnnualizeScale(double annualization_factor) noexcept {
  return std::sqrt(annualization_factor);
}

}  // namespace

PerformanceAnalyzer::PerformanceAnalyzer(PerformanceConfig config)
    : config_(SanitizeConfig(config)) {}

PerformanceMetrics PerformanceAnalyzer::Analyze(
    std::span<const EquityPoint> equity_curve,
    trading::Price total_two_sided_notional) const {
  PerformanceMetrics metrics;
  metrics.risk_free_rate_annual = config_.risk_free_rate_annual;
  metrics.annualization_factor = config_.annualization_factor;

  const std::size_t n = equity_curve.size();
  metrics.drawdown_series.resize(n);

  // Drawdown series and peak tracking always cover every equity point.
  double peak_fixed = 0.0;
  double max_drawdown = 0.0;
  double sum_equity_fixed = 0.0;
  for (std::size_t i = 0; i < n; ++i) {
    const double equity_fixed =
        static_cast<double>(equity_curve[i].equity);
    sum_equity_fixed += equity_fixed;

    if (i == 0 || equity_fixed > peak_fixed) {
      peak_fixed = equity_fixed;
    }
    double drawdown = 0.0;
    if (peak_fixed > 0.0) {
      drawdown = (peak_fixed - equity_fixed) / peak_fixed;
      if (drawdown < 0.0) {
        drawdown = 0.0;
      }
      drawdown = FiniteOrZero(drawdown);
    }
    metrics.drawdown_series[i].ts_ns = equity_curve[i].ts_ns;
    metrics.drawdown_series[i].drawdown = drawdown;
    if (drawdown > max_drawdown) {
      max_drawdown = drawdown;
    }
  }
  metrics.max_drawdown = FiniteOrZero(max_drawdown);

  if (n == 0) {
    return metrics;
  }

  const double mean_equity_fixed = sum_equity_fixed / static_cast<double>(n);
  metrics.mean_equity =
      IsFinite(mean_equity_fixed)
          ? mean_equity_fixed / static_cast<double>(trading::kPriceScale)
          : 0.0;
  if (!IsFinite(metrics.mean_equity)) {
    metrics.mean_equity = 0.0;
  }

  const double notional_fixed = static_cast<double>(total_two_sided_notional);
  if (IsFinite(notional_fixed) && notional_fixed > 0.0 &&
      mean_equity_fixed > 0.0) {
    // Both numerator and denominator are in fixed-point units, so the price
    // scale cancels.
    metrics.turnover =
        FiniteOrZero(notional_fixed / (2.0 * mean_equity_fixed));
  }

  if (n < 2) {
    return metrics;
  }

  const std::size_t num_periods = n - 1;
  metrics.num_periods = num_periods;

  const double start_equity =
      static_cast<double>(equity_curve.front().equity);
  const double end_equity = static_cast<double>(equity_curve.back().equity);

  if (start_equity > 0.0) {
    metrics.total_return =
        FiniteOrZero((end_equity - start_equity) / start_equity);
  }

  if (start_equity > 0.0 && metrics.total_return > -1.0 &&
      IsFinite(metrics.total_return)) {
    const double exponent =
        config_.annualization_factor / static_cast<double>(num_periods);
    const double annual_return =
        std::pow(1.0 + metrics.total_return, exponent) - 1.0;
    metrics.annual_return = FiniteOrZero(annual_return);
  }

  const double rf_daily =
      config_.risk_free_rate_annual / config_.annualization_factor;
  const double sqrt_periods = AnnualizeScale(config_.annualization_factor);

  // Daily returns use the previous equity as the base. Non-positive equity
  // bases yield a zero return for that period to avoid NaN/inf.
  std::vector<double> returns(num_periods, 0.0);
  double sum_returns = 0.0;
  double sum_excess = 0.0;
  double sum_downside_sq = 0.0;
  for (std::size_t i = 0; i < num_periods; ++i) {
    const double prev_fixed =
        static_cast<double>(equity_curve[i].equity);
    const double curr_fixed =
        static_cast<double>(equity_curve[i + 1].equity);
    double r = 0.0;
    if (prev_fixed > 0.0) {
      r = FiniteOrZero((curr_fixed - prev_fixed) / prev_fixed);
    }
    returns[i] = r;
    sum_returns += r;

    const double excess = r - rf_daily;
    sum_excess += excess;
    if (excess < 0.0) {
      sum_downside_sq += excess * excess;
    }
  }

  const double mean_return = sum_returns / static_cast<double>(num_periods);
  const double mean_excess = sum_excess / static_cast<double>(num_periods);

  double sample_std = 0.0;
  if (num_periods >= 2) {
    double sum_sq = 0.0;
    for (const double r : returns) {
      const double diff = r - mean_return;
      sum_sq += diff * diff;
    }
    sample_std =
        std::sqrt(sum_sq / static_cast<double>(num_periods - 1));
    sample_std = FiniteOrZero(sample_std);
  }

  metrics.annual_volatility = FiniteOrZero(sample_std * sqrt_periods);

  if (sample_std > 0.0) {
    metrics.sharpe_ratio =
        FiniteOrZero((mean_excess / sample_std) * sqrt_periods);
  }

  // Sortino downside deviation divides by the total sample count N.
  const double downside_dev = FiniteOrZero(
      std::sqrt(sum_downside_sq / static_cast<double>(num_periods)));
  if (downside_dev > 0.0) {
    metrics.sortino_ratio =
        FiniteOrZero((mean_excess / downside_dev) * sqrt_periods);
  }

  if (metrics.max_drawdown > 0.0) {
    metrics.calmar_ratio =
        FiniteOrZero(metrics.annual_return / metrics.max_drawdown);
  }

  return metrics;
}

}  // namespace backtest
