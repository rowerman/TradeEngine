#pragma once

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

#include "backtest/events.h"
#include "backtest/performance_analyzer.h"

namespace backtest {

struct BacktestReport {
  std::string run_name{};
  std::vector<EquityPoint> equity_curve{};
  std::vector<FillEvent> fills{};
  PerformanceMetrics metrics{};
};

class ReportExporter {
 public:
  static std::string FormatEquityCurveCsv(
      std::span<const EquityPoint> equity_curve,
      std::span<const DrawdownPoint> drawdown_series = {});

  static std::string FormatFillsCsv(std::span<const FillEvent> fills);

  static std::string FormatSummaryJson(const BacktestReport& report);

  static std::string FormatFullReportJson(const BacktestReport& report);

  static bool ExportEquityCurveCsv(
      const std::filesystem::path& path,
      std::span<const EquityPoint> equity_curve,
      std::span<const DrawdownPoint> drawdown_series = {},
      std::string* error = nullptr);

  static bool ExportFillsCsv(const std::filesystem::path& path,
                             std::span<const FillEvent> fills,
                             std::string* error = nullptr);

  static bool ExportSummaryJson(const std::filesystem::path& path,
                                const BacktestReport& report,
                                std::string* error = nullptr);

  static bool ExportFullReportJson(const std::filesystem::path& path,
                                   const BacktestReport& report,
                                   std::string* error = nullptr);
};

}  // namespace backtest
