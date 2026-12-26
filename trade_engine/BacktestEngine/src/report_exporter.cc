#include "backtest/report_exporter.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
#include <string_view>

#include "trading_common/fixed_point.h"
#include "trading_common/types.h"

namespace backtest {
namespace {

static_assert(trading::kPriceScale == 10'000,
              "fixed-point reporting assumes four decimal places");

constexpr std::uint64_t kPriceScaleU64 =
    static_cast<std::uint64_t>(trading::kPriceScale);

std::string FormatFixedAsDecimal(trading::Price fixed) {
  const bool negative = fixed < 0;
  const std::uint64_t magnitude =
      negative ? static_cast<std::uint64_t>(-(fixed + 1)) + 1U
               : static_cast<std::uint64_t>(fixed);
  const std::uint64_t whole = magnitude / kPriceScaleU64;
  const std::uint64_t fraction = magnitude % kPriceScaleU64;
  std::string fraction_text = std::to_string(fraction);
  fraction_text.insert(0, 4 - fraction_text.size(), '0');

  std::string text;
  if (negative) {
    text.push_back('-');
  }
  text += std::to_string(whole);
  text.push_back('.');
  text += fraction_text;
  return text;
}

std::string FormatFiniteNumber(double value) {
  if (!std::isfinite(value) || value == 0.0) {
    return "0.0";
  }
  std::ostringstream out;
  out.imbue(std::locale::classic());
  out << std::setprecision(std::numeric_limits<double>::max_digits10)
      << value;
  return out.str();
}

std::string EscapeJsonString(std::string_view input) {
  static constexpr char kHexDigits[] = "0123456789abcdef";
  std::string escaped;
  escaped.reserve(input.size() + 2);
  escaped.push_back('"');
  for (const char raw : input) {
    const unsigned char c = static_cast<unsigned char>(raw);
    switch (c) {
      case '"':
        escaped += "\\\"";
        break;
      case '\\':
        escaped += "\\\\";
        break;
      case '\b':
        escaped += "\\b";
        break;
      case '\f':
        escaped += "\\f";
        break;
      case '\n':
        escaped += "\\n";
        break;
      case '\r':
        escaped += "\\r";
        break;
      case '\t':
        escaped += "\\t";
        break;
      default:
        if (c < 0x20) {
          escaped += "\\u00";
          escaped.push_back(kHexDigits[(c >> 4) & 0x0F]);
          escaped.push_back(kHexDigits[c & 0x0F]);
        } else {
          escaped.push_back(static_cast<char>(c));
        }
        break;
    }
  }
  escaped.push_back('"');
  return escaped;
}

std::string_view SideLabel(trading::Side side) {
  return side == trading::Side::kBuy ? "BUY" : "SELL";
}

double DrawdownAt(std::span<const DrawdownPoint> drawdown_series,
                  std::size_t index) {
  if (index < drawdown_series.size()) {
    return drawdown_series[index].drawdown;
  }
  return 0.0;
}

void WriteSummaryFields(std::ostringstream& out,
                        const BacktestReport& report) {
  const PerformanceMetrics& metrics = report.metrics;
  const trading::Price final_equity =
      report.equity_curve.empty() ? 0 : report.equity_curve.back().equity;

  out << "\"run_name\":" << EscapeJsonString(report.run_name) << ',';
  out << "\"num_periods\":" << metrics.num_periods << ',';
  out << "\"total_return\":" << FormatFiniteNumber(metrics.total_return) << ',';
  out << "\"annual_return\":" << FormatFiniteNumber(metrics.annual_return)
      << ',';
  out << "\"annual_volatility\":"
      << FormatFiniteNumber(metrics.annual_volatility) << ',';
  out << "\"sharpe_ratio\":" << FormatFiniteNumber(metrics.sharpe_ratio) << ',';
  out << "\"sortino_ratio\":" << FormatFiniteNumber(metrics.sortino_ratio)
      << ',';
  out << "\"max_drawdown\":" << FormatFiniteNumber(metrics.max_drawdown) << ',';
  out << "\"calmar_ratio\":" << FormatFiniteNumber(metrics.calmar_ratio) << ',';
  out << "\"turnover\":" << FormatFiniteNumber(metrics.turnover) << ',';
  out << "\"mean_equity\":" << FormatFiniteNumber(metrics.mean_equity) << ',';
  out << "\"risk_free_rate_annual\":"
      << FormatFiniteNumber(metrics.risk_free_rate_annual) << ',';
  out << "\"annualization_factor\":"
      << FormatFiniteNumber(metrics.annualization_factor) << ',';
  out << "\"turnover_convention\":"
      << EscapeJsonString("two_sided_notional / (2 * mean_equity)") << ',';
  out << "\"sortino_convention\":"
      << EscapeJsonString("downside_dev_denominator = total_N") << ',';
  out << "\"equity_curve_count\":" << report.equity_curve.size() << ',';
  out << "\"fills_count\":" << report.fills.size() << ',';
  out << "\"final_equity_fixed\":" << final_equity << ',';
  out << "\"final_equity_yuan\":" << FormatFixedAsDecimal(final_equity);
}

bool WriteContentToFile(const std::filesystem::path& path,
                        const std::string& content, std::string* error) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out.is_open()) {
    if (error != nullptr) {
      *error = "unable to open file for writing: " + path.string();
    }
    return false;
  }
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
  out.flush();
  if (!out.good()) {
    if (error != nullptr) {
      *error = "failed while writing file: " + path.string();
    }
    return false;
  }
  out.close();
  if (out.fail()) {
    if (error != nullptr) {
      *error = "failed while closing file: " + path.string();
    }
    return false;
  }
  return true;
}

template <typename FormatFn>
bool ExportContent(const std::filesystem::path& path, FormatFn&& format,
                   std::string* error) {
  if (error != nullptr) {
    error->clear();
  }
  try {
    const std::string content = format();
    return WriteContentToFile(path, content, error);
  } catch (const std::exception& ex) {
    if (error != nullptr) {
      *error = std::string("report export failed: ") + ex.what();
    }
    return false;
  } catch (...) {
    if (error != nullptr) {
      *error = "report export failed with unknown error";
    }
    return false;
  }
}

}  // namespace

std::string ReportExporter::FormatEquityCurveCsv(
    std::span<const EquityPoint> equity_curve,
    std::span<const DrawdownPoint> drawdown_series) {
  std::ostringstream out;
  out.imbue(std::locale::classic());
  out << "ts_ns,equity_fixed,equity_yuan,drawdown\n";
  for (std::size_t i = 0; i < equity_curve.size(); ++i) {
    const EquityPoint& point = equity_curve[i];
    out << point.ts_ns << ',' << point.equity << ','
        << FormatFixedAsDecimal(point.equity) << ','
        << FormatFiniteNumber(DrawdownAt(drawdown_series, i)) << '\n';
  }
  return out.str();
}

std::string ReportExporter::FormatFillsCsv(std::span<const FillEvent> fills) {
  std::ostringstream out;
  out.imbue(std::locale::classic());
  out << "ts_ns,client_order_id,trade_id,symbol,side,fill_price_fixed,"
         "fill_price_yuan,fill_qty,fee_fixed,fee_yuan,stamp_tax_fixed,"
         "stamp_tax_yuan\n";
  for (const FillEvent& fill : fills) {
    out << fill.ts_ns << ',' << fill.client_order_id << ',' << fill.trade_id
        << ',' << fill.symbol << ',' << SideLabel(fill.side) << ','
        << fill.fill_price << ',' << FormatFixedAsDecimal(fill.fill_price)
        << ',' << fill.fill_qty << ',' << fill.fee << ','
        << FormatFixedAsDecimal(fill.fee) << ',' << fill.stamp_tax << ','
        << FormatFixedAsDecimal(fill.stamp_tax) << '\n';
  }
  return out.str();
}

std::string ReportExporter::FormatSummaryJson(const BacktestReport& report) {
  std::ostringstream out;
  out.imbue(std::locale::classic());
  out << '{';
  WriteSummaryFields(out, report);
  out << '}';
  return out.str();
}

std::string ReportExporter::FormatFullReportJson(
    const BacktestReport& report) {
  std::ostringstream out;
  out.imbue(std::locale::classic());
  out << '{';
  WriteSummaryFields(out, report);

  out << ",\"equity_curve\":[";
  for (std::size_t i = 0; i < report.equity_curve.size(); ++i) {
    if (i > 0) {
      out << ',';
    }
    const EquityPoint& point = report.equity_curve[i];
    out << "{\"ts_ns\":" << point.ts_ns
        << ",\"equity_fixed\":" << point.equity
        << ",\"equity_yuan\":" << FormatFixedAsDecimal(point.equity)
        << ",\"drawdown\":"
        << FormatFiniteNumber(
               DrawdownAt(report.metrics.drawdown_series, i))
        << '}';
  }
  out << "],\"fills\":[";
  for (std::size_t i = 0; i < report.fills.size(); ++i) {
    if (i > 0) {
      out << ',';
    }
    const FillEvent& fill = report.fills[i];
    out << "{\"ts_ns\":" << fill.ts_ns
        << ",\"client_order_id\":" << fill.client_order_id
        << ",\"trade_id\":" << fill.trade_id << ",\"symbol\":" << fill.symbol
        << ",\"side\":" << EscapeJsonString(SideLabel(fill.side))
        << ",\"fill_price_fixed\":" << fill.fill_price
        << ",\"fill_price_yuan\":" << FormatFixedAsDecimal(fill.fill_price)
        << ",\"fill_qty\":" << fill.fill_qty << ",\"fee_fixed\":" << fill.fee
        << ",\"fee_yuan\":" << FormatFixedAsDecimal(fill.fee)
        << ",\"stamp_tax_fixed\":" << fill.stamp_tax
        << ",\"stamp_tax_yuan\":" << FormatFixedAsDecimal(fill.stamp_tax)
        << '}';
  }
  out << "]}";
  return out.str();
}

bool ReportExporter::ExportEquityCurveCsv(
    const std::filesystem::path& path,
    std::span<const EquityPoint> equity_curve,
    std::span<const DrawdownPoint> drawdown_series, std::string* error) {
  return ExportContent(
      path,
      [&] {
        return FormatEquityCurveCsv(equity_curve, drawdown_series);
      },
      error);
}

bool ReportExporter::ExportFillsCsv(const std::filesystem::path& path,
                                    std::span<const FillEvent> fills,
                                    std::string* error) {
  return ExportContent(path, [&] { return FormatFillsCsv(fills); }, error);
}

bool ReportExporter::ExportSummaryJson(const std::filesystem::path& path,
                                       const BacktestReport& report,
                                       std::string* error) {
  return ExportContent(path, [&] { return FormatSummaryJson(report); }, error);
}

bool ReportExporter::ExportFullReportJson(const std::filesystem::path& path,
                                          const BacktestReport& report,
                                          std::string* error) {
  return ExportContent(path, [&] { return FormatFullReportJson(report); },
                       error);
}

}  // namespace backtest
