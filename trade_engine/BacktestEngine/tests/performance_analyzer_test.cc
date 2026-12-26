#include <gtest/gtest.h>

#include <cmath>
#include <initializer_list>
#include <limits>
#include <vector>

#include "backtest/performance_analyzer.h"

namespace {

using backtest::EquityPoint;
using backtest::PerformanceAnalyzer;
using backtest::PerformanceConfig;
using backtest::PerformanceMetrics;
using backtest::kTradingDaysPerYear;
using trading::Price;
using trading::ToFixedPrice;

std::vector<EquityPoint> MakeCurve(
    std::initializer_list<double> equity_yuan) {
  std::vector<EquityPoint> curve;
  curve.reserve(equity_yuan.size());
  backtest::TimestampNs ts = 1'000'000'000;
  for (const double equity : equity_yuan) {
    curve.push_back(EquityPoint{ts, ToFixedPrice(equity)});
    ts += 86'400'000'000'000ULL;
  }
  return curve;
}

bool AllFinite(const PerformanceMetrics& metrics) {
  if (!std::isfinite(metrics.total_return) ||
      !std::isfinite(metrics.annual_return) ||
      !std::isfinite(metrics.annual_volatility) ||
      !std::isfinite(metrics.sharpe_ratio) ||
      !std::isfinite(metrics.sortino_ratio) ||
      !std::isfinite(metrics.max_drawdown) ||
      !std::isfinite(metrics.calmar_ratio) ||
      !std::isfinite(metrics.turnover) ||
      !std::isfinite(metrics.mean_equity) ||
      !std::isfinite(metrics.risk_free_rate_annual) ||
      !std::isfinite(metrics.annualization_factor)) {
    return false;
  }
  for (const auto& point : metrics.drawdown_series) {
    if (!std::isfinite(point.drawdown)) {
      return false;
    }
  }
  return true;
}

TEST(PerformanceAnalyzerTest, HandComputedTenDayReturns) {
  const auto curve = MakeCurve({
      1000.0, 1010.0, 989.8, 1004.647, 1005.0, 980.0,
      1000.0, 1012.0, 1000.0, 1018.0, 1013.0,
  });
  const Price two_sided_notional = ToFixedPrice(120'000.0);
  const PerformanceAnalyzer analyzer;
  const PerformanceMetrics m =
      analyzer.Analyze(curve, two_sided_notional);

  ASSERT_EQ(m.num_periods, 10U);
  ASSERT_EQ(m.drawdown_series.size(), curve.size());
  EXPECT_DOUBLE_EQ(m.annualization_factor, kTradingDaysPerYear);

  EXPECT_NEAR(m.total_return, 0.013, 1e-6);
  EXPECT_NEAR(m.annual_return, 0.38470743175806255, 1e-6);
  EXPECT_NEAR(m.annual_volatility, 0.25777927932800987, 1e-6);
  EXPECT_NEAR(m.sharpe_ratio, 1.379816739019104, 1e-6);
  EXPECT_NEAR(m.sortino_ratio, 2.0595878933198657, 1e-6);
  EXPECT_NEAR(m.max_drawdown, 0.0297029702970297, 1e-6);
  EXPECT_NEAR(m.calmar_ratio, 12.951816869188105, 1e-6);
  EXPECT_NEAR(m.mean_equity, 1002.9497272727273, 1e-6);
  EXPECT_NEAR(m.turnover, 59.823536881709011, 1e-6);

  const double expected_drawdowns[] = {
      0.0,
      0.0,
      0.020000000000000046,
      0.005299999999999952,
      0.0049504950495049506,
      0.0297029702970297,
      0.009900990099009901,
      0.0,
      0.011857707509881422,
      0.0,
      0.004911591355599214,
  };
  for (std::size_t i = 0; i < curve.size(); ++i) {
    EXPECT_EQ(m.drawdown_series[i].ts_ns, curve[i].ts_ns);
    EXPECT_NEAR(m.drawdown_series[i].drawdown, expected_drawdowns[i], 1e-6);
  }
}

TEST(PerformanceAnalyzerTest, RiskFreeRateShiftsSharpeAndSortino) {
  const auto curve = MakeCurve({
      1000.0, 1010.0, 989.8, 1004.647, 1005.0, 980.0,
      1000.0, 1012.0, 1000.0, 1018.0, 1013.0,
  });
  PerformanceConfig config;
  // rf_daily = 0.0252 / 252 = 0.0001.
  config.risk_free_rate_annual = 0.0252;
  const PerformanceAnalyzer analyzer(config);
  const PerformanceMetrics m = analyzer.Analyze(curve);

  EXPECT_DOUBLE_EQ(m.risk_free_rate_annual, 0.0252);
  EXPECT_NEAR(m.annual_volatility, 0.25777927932800987, 1e-6);
  EXPECT_NEAR(m.sharpe_ratio, 1.282058687768079, 1e-6);
  EXPECT_NEAR(m.sortino_ratio, 1.903746884001986, 1e-6);
  EXPECT_TRUE(AllFinite(m));
}

TEST(PerformanceAnalyzerTest, ZeroVolatilityFlatCurveHasZeroRatios) {
  const auto curve = MakeCurve({1000.0, 1000.0, 1000.0, 1000.0, 1000.0});
  const PerformanceAnalyzer analyzer;
  const PerformanceMetrics m = analyzer.Analyze(curve);

  EXPECT_TRUE(AllFinite(m));
  EXPECT_EQ(m.num_periods, 4U);
  EXPECT_DOUBLE_EQ(m.total_return, 0.0);
  EXPECT_DOUBLE_EQ(m.annual_return, 0.0);
  EXPECT_DOUBLE_EQ(m.annual_volatility, 0.0);
  EXPECT_DOUBLE_EQ(m.sharpe_ratio, 0.0);
  EXPECT_DOUBLE_EQ(m.sortino_ratio, 0.0);
  EXPECT_DOUBLE_EQ(m.max_drawdown, 0.0);
  EXPECT_DOUBLE_EQ(m.calmar_ratio, 0.0);
  EXPECT_DOUBLE_EQ(m.turnover, 0.0);
  EXPECT_DOUBLE_EQ(m.mean_equity, 1000.0);
  ASSERT_EQ(m.drawdown_series.size(), curve.size());
  for (const auto& point : m.drawdown_series) {
    EXPECT_DOUBLE_EQ(point.drawdown, 0.0);
  }
}

TEST(PerformanceAnalyzerTest, StrictlyIncreasingCurveHasZeroDrawdown) {
  const auto curve = MakeCurve({100.0, 101.0, 102.5, 104.0, 106.0});
  const PerformanceAnalyzer analyzer;
  const PerformanceMetrics m = analyzer.Analyze(curve);

  EXPECT_TRUE(AllFinite(m));
  EXPECT_DOUBLE_EQ(m.max_drawdown, 0.0);
  EXPECT_DOUBLE_EQ(m.calmar_ratio, 0.0);
  EXPECT_DOUBLE_EQ(m.sortino_ratio, 0.0);
  EXPECT_GT(m.sharpe_ratio, 0.0);
  EXPECT_GT(m.annual_volatility, 0.0);
  EXPECT_GT(m.total_return, 0.0);
  for (const auto& point : m.drawdown_series) {
    EXPECT_DOUBLE_EQ(point.drawdown, 0.0);
  }
}

TEST(PerformanceAnalyzerTest, EmptyAndSinglePointCurvesReturnSafeZeros) {
  const PerformanceAnalyzer analyzer;

  const std::vector<EquityPoint> empty;
  const PerformanceMetrics empty_metrics = analyzer.Analyze(empty);
  EXPECT_TRUE(AllFinite(empty_metrics));
  EXPECT_EQ(empty_metrics.num_periods, 0U);
  EXPECT_DOUBLE_EQ(empty_metrics.total_return, 0.0);
  EXPECT_DOUBLE_EQ(empty_metrics.annual_return, 0.0);
  EXPECT_DOUBLE_EQ(empty_metrics.annual_volatility, 0.0);
  EXPECT_DOUBLE_EQ(empty_metrics.sharpe_ratio, 0.0);
  EXPECT_DOUBLE_EQ(empty_metrics.sortino_ratio, 0.0);
  EXPECT_DOUBLE_EQ(empty_metrics.max_drawdown, 0.0);
  EXPECT_DOUBLE_EQ(empty_metrics.calmar_ratio, 0.0);
  EXPECT_DOUBLE_EQ(empty_metrics.turnover, 0.0);
  EXPECT_DOUBLE_EQ(empty_metrics.mean_equity, 0.0);
  EXPECT_TRUE(empty_metrics.drawdown_series.empty());

  const auto single = MakeCurve({1234.5});
  const PerformanceMetrics single_metrics = analyzer.Analyze(single);
  EXPECT_TRUE(AllFinite(single_metrics));
  EXPECT_EQ(single_metrics.num_periods, 0U);
  EXPECT_DOUBLE_EQ(single_metrics.total_return, 0.0);
  EXPECT_DOUBLE_EQ(single_metrics.annual_return, 0.0);
  EXPECT_DOUBLE_EQ(single_metrics.annual_volatility, 0.0);
  EXPECT_DOUBLE_EQ(single_metrics.sharpe_ratio, 0.0);
  EXPECT_DOUBLE_EQ(single_metrics.sortino_ratio, 0.0);
  EXPECT_DOUBLE_EQ(single_metrics.max_drawdown, 0.0);
  EXPECT_DOUBLE_EQ(single_metrics.calmar_ratio, 0.0);
  EXPECT_DOUBLE_EQ(single_metrics.turnover, 0.0);
  EXPECT_DOUBLE_EQ(single_metrics.mean_equity, 1234.5);
  ASSERT_EQ(single_metrics.drawdown_series.size(), 1U);
  EXPECT_DOUBLE_EQ(single_metrics.drawdown_series[0].drawdown, 0.0);
  EXPECT_EQ(single_metrics.drawdown_series[0].ts_ns, single[0].ts_ns);
}

TEST(PerformanceAnalyzerTest, TotalWipeoutIsFinite) {
  const auto curve = MakeCurve({1000.0, 500.0, 0.0, 0.0});
  const PerformanceAnalyzer analyzer;
  const PerformanceMetrics m = analyzer.Analyze(curve);

  EXPECT_TRUE(AllFinite(m));
  EXPECT_EQ(m.num_periods, 3U);
  EXPECT_NEAR(m.total_return, -1.0, 1e-12);
  EXPECT_DOUBLE_EQ(m.annual_return, 0.0);
  EXPECT_DOUBLE_EQ(m.max_drawdown, 1.0);
  EXPECT_DOUBLE_EQ(m.calmar_ratio, 0.0);
}

TEST(PerformanceAnalyzerTest, NonPositiveEquityBasesAreSafe) {
  const auto curve = MakeCurve({0.0, 10.0, 5.0});
  const PerformanceAnalyzer analyzer;
  const PerformanceMetrics m = analyzer.Analyze(curve);

  EXPECT_TRUE(AllFinite(m));
  EXPECT_DOUBLE_EQ(m.total_return, 0.0);
  EXPECT_DOUBLE_EQ(m.annual_return, 0.0);
  EXPECT_DOUBLE_EQ(m.max_drawdown, 0.5);
}

TEST(PerformanceAnalyzerTest, SortinoUsesTotalSampleCountDenominator) {
  const auto curve = MakeCurve({100.0, 110.0, 115.5, 113.0, 116.4});
  const PerformanceAnalyzer analyzer;
  const PerformanceMetrics m = analyzer.Analyze(curve);

  // mean excess > 0; full-N downside dev vs negative-only downside dev:
  constexpr double kExpectedFullN = 58.10140120283093;
  constexpr double kExpectedNegativeOnly = 29.050700601415464;
  EXPECT_NEAR(m.sortino_ratio, kExpectedFullN, 1e-6);
  EXPECT_GT(std::abs(m.sortino_ratio - kExpectedNegativeOnly), 1e-6);
}

TEST(PerformanceAnalyzerTest, InvalidConfigIsSanitized) {
  const auto curve = MakeCurve({100.0, 101.0, 102.0});
  PerformanceConfig bad;
  bad.risk_free_rate_annual = std::numeric_limits<double>::quiet_NaN();
  bad.annualization_factor = -10.0;
  const PerformanceAnalyzer analyzer(bad);
  const PerformanceMetrics m = analyzer.Analyze(curve);

  EXPECT_TRUE(AllFinite(m));
  EXPECT_DOUBLE_EQ(m.risk_free_rate_annual, 0.0);
  EXPECT_DOUBLE_EQ(m.annualization_factor, kTradingDaysPerYear);

  const PerformanceAnalyzer defaults;
  const PerformanceMetrics expected = defaults.Analyze(curve);
  EXPECT_DOUBLE_EQ(m.total_return, expected.total_return);
  EXPECT_DOUBLE_EQ(m.annual_return, expected.annual_return);
  EXPECT_DOUBLE_EQ(m.sharpe_ratio, expected.sharpe_ratio);
  EXPECT_DOUBLE_EQ(m.sortino_ratio, expected.sortino_ratio);
}

}  // namespace
