#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "backtest/report_exporter.h"
#include "trading_common/fixed_point.h"
#include "trading_common/types.h"

namespace {

using backtest::BacktestReport;
using backtest::DrawdownPoint;
using backtest::EquityPoint;
using backtest::FillEvent;
using backtest::PerformanceMetrics;
using backtest::ReportExporter;
using trading::Side;
using trading::ToFixedPrice;

struct JsonValue {
  enum class Type { kNull, kBool, kNumber, kString, kArray, kObject };
  Type type{Type::kNull};
  bool boolean{false};
  std::string number;
  std::string text;
  std::vector<JsonValue> array;
  std::map<std::string, JsonValue> object;
};

// Strict recursive-descent RFC 8259 parser used to validate generated JSON.
class StrictJsonParser {
 public:
  explicit StrictJsonParser(std::string_view input) : input_(input) {}

  JsonValue Parse() {
    SkipWhitespace();
    JsonValue value = ParseValue();
    SkipWhitespace();
    if (pos_ != input_.size()) {
      Fail("trailing content after root value");
    }
    return value;
  }

 private:
  [[noreturn]] void Fail(const std::string& message) const {
    throw std::runtime_error("JSON parse error at offset " +
                             std::to_string(pos_) + ": " + message);
  }

  char Peek() const {
    return pos_ < input_.size() ? input_[pos_] : '\0';
  }

  static bool IsDigit(char c) { return c >= '0' && c <= '9'; }

  void SkipWhitespace() {
    while (pos_ < input_.size()) {
      const char c = input_[pos_];
      if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
        ++pos_;
      } else {
        break;
      }
    }
  }

  void ExpectLiteral(std::string_view literal) {
    if (input_.substr(pos_, literal.size()) != literal) {
      Fail("invalid literal");
    }
    pos_ += literal.size();
  }

  JsonValue ParseValue() {
    if (pos_ >= input_.size()) {
      Fail("unexpected end of input");
    }
    const char c = input_[pos_];
    if (c == '{') return ParseObject();
    if (c == '[') return ParseArray();
    if (c == '"') {
      JsonValue value;
      value.type = JsonValue::Type::kString;
      value.text = ParseString();
      return value;
    }
    if (c == 't') {
      ExpectLiteral("true");
      JsonValue value;
      value.type = JsonValue::Type::kBool;
      value.boolean = true;
      return value;
    }
    if (c == 'f') {
      ExpectLiteral("false");
      JsonValue value;
      value.type = JsonValue::Type::kBool;
      value.boolean = false;
      return value;
    }
    if (c == 'n') {
      ExpectLiteral("null");
      JsonValue value;
      value.type = JsonValue::Type::kNull;
      return value;
    }
    if (c == '-' || IsDigit(c)) {
      return ParseNumber();
    }
    Fail("unexpected character");
  }

  JsonValue ParseNumber() {
    const std::size_t start = pos_;
    if (Peek() == '-') {
      ++pos_;
    }
    if (!IsDigit(Peek())) {
      Fail("invalid number");
    }
    if (Peek() == '0') {
      ++pos_;
      if (IsDigit(Peek())) {
        Fail("leading zero in number");
      }
    } else {
      while (IsDigit(Peek())) {
        ++pos_;
      }
    }
    if (Peek() == '.') {
      ++pos_;
      if (!IsDigit(Peek())) {
        Fail("missing digits after decimal point");
      }
      while (IsDigit(Peek())) {
        ++pos_;
      }
    }
    if (Peek() == 'e' || Peek() == 'E') {
      ++pos_;
      if (Peek() == '+' || Peek() == '-') {
        ++pos_;
      }
      if (!IsDigit(Peek())) {
        Fail("missing exponent digits");
      }
      while (IsDigit(Peek())) {
        ++pos_;
      }
    }
    JsonValue value;
    value.type = JsonValue::Type::kNumber;
    value.number = std::string(input_.substr(start, pos_ - start));
    return value;
  }

  std::string ParseString() {
    if (Peek() != '"') {
      Fail("expected string");
    }
    ++pos_;
    std::string out;
    while (pos_ < input_.size()) {
      const unsigned char c =
          static_cast<unsigned char>(input_[pos_++]);
      if (c == '"') {
        return out;
      }
      if (c < 0x20) {
        Fail("unescaped control character in string");
      }
      if (c != '\\') {
        out.push_back(static_cast<char>(c));
        continue;
      }
      if (pos_ >= input_.size()) {
        Fail("unterminated escape sequence");
      }
      const char escape = input_[pos_++];
      switch (escape) {
        case '"':
          out.push_back('"');
          break;
        case '\\':
          out.push_back('\\');
          break;
        case '/':
          out.push_back('/');
          break;
        case 'b':
          out.push_back('\b');
          break;
        case 'f':
          out.push_back('\f');
          break;
        case 'n':
          out.push_back('\n');
          break;
        case 'r':
          out.push_back('\r');
          break;
        case 't':
          out.push_back('\t');
          break;
        case 'u':
          AppendUnicodeEscape(out);
          break;
        default:
          Fail("invalid escape sequence");
      }
    }
    Fail("unterminated string");
  }

  std::uint32_t ParseHex4() {
    if (pos_ + 4 > input_.size()) {
      Fail("truncated unicode escape");
    }
    std::uint32_t code = 0;
    for (int i = 0; i < 4; ++i) {
      const char c = input_[pos_++];
      std::uint32_t digit = 0;
      if (c >= '0' && c <= '9') {
        digit = static_cast<std::uint32_t>(c - '0');
      } else if (c >= 'a' && c <= 'f') {
        digit = static_cast<std::uint32_t>(c - 'a' + 10);
      } else if (c >= 'A' && c <= 'F') {
        digit = static_cast<std::uint32_t>(c - 'A' + 10);
      } else {
        Fail("invalid hex digit in unicode escape");
      }
      code = (code << 4) | digit;
    }
    return code;
  }

  void AppendUnicodeEscape(std::string& out) {
    std::uint32_t code = ParseHex4();
    if (code >= 0xDC00 && code <= 0xDFFF) {
      Fail("unexpected low surrogate");
    }
    if (code >= 0xD800 && code <= 0xDBFF) {
      if (pos_ + 2 > input_.size() || input_[pos_] != '\\' ||
          input_[pos_ + 1] != 'u') {
        Fail("missing low surrogate");
      }
      pos_ += 2;
      const std::uint32_t low = ParseHex4();
      if (low < 0xDC00 || low > 0xDFFF) {
        Fail("invalid low surrogate");
      }
      code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
    }
    AppendUtf8(out, code);
  }

  void AppendUtf8(std::string& out, std::uint32_t code) {
    if (code <= 0x7F) {
      out.push_back(static_cast<char>(code));
    } else if (code <= 0x7FF) {
      out.push_back(static_cast<char>(0xC0 | (code >> 6)));
      out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    } else if (code <= 0xFFFF) {
      out.push_back(static_cast<char>(0xE0 | (code >> 12)));
      out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    } else if (code <= 0x10FFFF) {
      out.push_back(static_cast<char>(0xF0 | (code >> 18)));
      out.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    } else {
      Fail("unicode code point out of range");
    }
  }

  JsonValue ParseObject() {
    ++pos_;  // '{'
    JsonValue value;
    value.type = JsonValue::Type::kObject;
    SkipWhitespace();
    if (Peek() == '}') {
      ++pos_;
      return value;
    }
    while (true) {
      SkipWhitespace();
      if (Peek() != '"') {
        Fail("expected string key in object");
      }
      std::string key = ParseString();
      SkipWhitespace();
      if (Peek() != ':') {
        Fail("expected ':' after object key");
      }
      ++pos_;
      SkipWhitespace();
      JsonValue element = ParseValue();
      if (value.object.find(key) != value.object.end()) {
        Fail("duplicate object key");
      }
      value.object.emplace(std::move(key), std::move(element));
      SkipWhitespace();
      const char next = Peek();
      if (next == ',') {
        ++pos_;
        continue;
      }
      if (next == '}') {
        ++pos_;
        return value;
      }
      Fail("expected ',' or '}' in object");
    }
  }

  JsonValue ParseArray() {
    ++pos_;  // '['
    JsonValue value;
    value.type = JsonValue::Type::kArray;
    SkipWhitespace();
    if (Peek() == ']') {
      ++pos_;
      return value;
    }
    while (true) {
      SkipWhitespace();
      if (Peek() == ']') {
        Fail("trailing comma in array");
      }
      value.array.push_back(ParseValue());
      SkipWhitespace();
      const char next = Peek();
      if (next == ',') {
        ++pos_;
        continue;
      }
      if (next == ']') {
        ++pos_;
        return value;
      }
      Fail("expected ',' or ']' in array");
    }
  }

  std::string_view input_;
  std::size_t pos_{0};
};

JsonValue ParseJson(const std::string& text) {
  StrictJsonParser parser(text);
  return parser.Parse();
}

const JsonValue& At(const JsonValue& object, std::string_view key) {
  if (object.type != JsonValue::Type::kObject) {
    throw std::runtime_error("JSON value is not an object");
  }
  const auto it = object.object.find(std::string(key));
  if (it == object.object.end()) {
    throw std::runtime_error("missing JSON key: " + std::string(key));
  }
  return it->second;
}

const std::string& StringOf(const JsonValue& value) {
  if (value.type != JsonValue::Type::kString) {
    throw std::runtime_error("JSON value is not a string");
  }
  return value.text;
}

const std::string& RawNumber(const JsonValue& value) {
  if (value.type != JsonValue::Type::kNumber) {
    throw std::runtime_error("JSON value is not a number");
  }
  return value.number;
}

double NumberDouble(const JsonValue& value) {
  return std::stod(RawNumber(value));
}

std::int64_t NumberInt64(const JsonValue& value) {
  return std::stoll(RawNumber(value));
}

std::uint64_t NumberUInt64(const JsonValue& value) {
  return std::stoull(RawNumber(value));
}

bool ContainsOnlyFiniteNumberTokens(const std::string& text) {
  std::string lowered;
  lowered.reserve(text.size());
  for (const char c : text) {
    lowered.push_back(static_cast<char>(
        c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c));
  }
  return lowered.find("nan") == std::string::npos &&
         lowered.find("inf") == std::string::npos;
}

std::filesystem::path MakeUniquePath(const std::string& suffix) {
  static std::atomic<std::uint64_t> counter{0};
  const auto now = std::chrono::steady_clock::now().time_since_epoch();
  const auto ticks =
      std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
  const std::uint64_t id =
      counter.fetch_add(1, std::memory_order_relaxed);
  return std::filesystem::temp_directory_path() /
         ("backtest_f32_" + std::to_string(ticks) + "_" +
          std::to_string(id) + suffix);
}

class TempFile {
 public:
  explicit TempFile(const std::string& suffix)
      : path_(MakeUniquePath(suffix)) {}

  ~TempFile() {
    std::error_code ec;
    (void)std::filesystem::remove(path_, ec);
  }

  TempFile(const TempFile&) = delete;
  TempFile& operator=(const TempFile&) = delete;

  const std::filesystem::path& path() const noexcept { return path_; }

 private:
  std::filesystem::path path_;
};

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input.is_open()) {
    throw std::runtime_error("cannot open file: " + path.string());
  }
  std::ostringstream buffer;
  buffer << input.rdbuf();
  if (input.bad()) {
    throw std::runtime_error("failed reading file: " + path.string());
  }
  return buffer.str();
}

std::vector<std::string> SplitLines(const std::string& text) {
  std::vector<std::string> lines;
  std::size_t start = 0;
  while (start < text.size()) {
    const std::size_t end = text.find('\n', start);
    if (end == std::string::npos) {
      lines.push_back(text.substr(start));
      break;
    }
    lines.push_back(text.substr(start, end - start));
    start = end + 1;
  }
  return lines;
}

std::vector<std::string> SplitCsv(const std::string& line) {
  std::vector<std::string> fields;
  std::size_t start = 0;
  while (true) {
    const std::size_t comma = line.find(',', start);
    if (comma == std::string::npos) {
      fields.push_back(line.substr(start));
      return fields;
    }
    fields.push_back(line.substr(start, comma - start));
    start = comma + 1;
  }
}

BacktestReport MakeSampleReport() {
  BacktestReport report;
  report.run_name = std::string("sample \"quoted\"\\path\n\t") + '\x01' +
                    " control\r\b\f end";
  report.equity_curve = {
      EquityPoint{1'000'000'000ULL, ToFixedPrice(1000.0)},
      EquityPoint{86'401'000'000'000ULL, ToFixedPrice(1005.5)},
      EquityPoint{172'801'000'000'000ULL, ToFixedPrice(1234.5678)},
  };
  report.fills = {
      FillEvent{11, 101, 600000, Side::kBuy, ToFixedPrice(10.25), 200,
                ToFixedPrice(5.0), ToFixedPrice(0.5), 42'000'000'000ULL},
      FillEvent{12, 102, 600000, Side::kSell, ToFixedPrice(10.5), 100,
                ToFixedPrice(5.0), ToFixedPrice(1.0), 43'000'000'000ULL},
  };
  PerformanceMetrics& metrics = report.metrics;
  metrics.num_periods = 2;
  metrics.total_return = 0.2345678;
  metrics.annual_return = 0.5;
  metrics.annual_volatility = 0.1;
  metrics.sharpe_ratio = 1.25;
  metrics.sortino_ratio = 1.75;
  metrics.max_drawdown = 0.02;
  metrics.calmar_ratio = 25.0;
  metrics.turnover = 3.5;
  metrics.mean_equity = 1080.0;
  metrics.risk_free_rate_annual = 0.02;
  metrics.annualization_factor = 252.0;
  metrics.drawdown_series = {
      DrawdownPoint{report.equity_curve[0].ts_ns, 0.0},
      DrawdownPoint{report.equity_curve[1].ts_ns, 0.0123},
      DrawdownPoint{report.equity_curve[2].ts_ns, 0.0},
  };
  return report;
}

const std::vector<std::string>& RequiredSummaryKeys() {
  static const std::vector<std::string> keys = {
      "run_name",
      "num_periods",
      "total_return",
      "annual_return",
      "annual_volatility",
      "sharpe_ratio",
      "sortino_ratio",
      "max_drawdown",
      "calmar_ratio",
      "turnover",
      "mean_equity",
      "risk_free_rate_annual",
      "annualization_factor",
      "turnover_convention",
      "sortino_convention",
      "equity_curve_count",
      "fills_count",
      "final_equity_fixed",
      "final_equity_yuan",
  };
  return keys;
}

TEST(ReportExporterTest, CsvExportsRoundTripExactly) {
  const BacktestReport report = MakeSampleReport();
  TempFile equity_file(".csv");
  TempFile fills_file(".csv");
  std::string error;

  ASSERT_TRUE(ReportExporter::ExportEquityCurveCsv(
      equity_file.path(), report.equity_curve, report.metrics.drawdown_series,
      &error))
      << error;
  EXPECT_TRUE(error.empty());

  ASSERT_TRUE(ReportExporter::ExportFillsCsv(
      fills_file.path(), report.fills, &error))
      << error;
  EXPECT_TRUE(error.empty());

  const std::vector<std::string> equity_lines =
      SplitLines(ReadFile(equity_file.path()));
  ASSERT_EQ(equity_lines.size(), report.equity_curve.size() + 1U);
  EXPECT_EQ(equity_lines[0], "ts_ns,equity_fixed,equity_yuan,drawdown");

  for (std::size_t i = 0; i < report.equity_curve.size(); ++i) {
    const EquityPoint& point = report.equity_curve[i];
    const std::vector<std::string> fields = SplitCsv(equity_lines[i + 1]);
    ASSERT_EQ(fields.size(), 4U);
    EXPECT_EQ(fields[0], std::to_string(point.ts_ns));
    EXPECT_EQ(fields[1], std::to_string(point.equity));
    EXPECT_EQ(std::stoll(fields[1]), point.equity);
    EXPECT_DOUBLE_EQ(std::stod(fields[2]),
                     trading::FromFixedPrice(point.equity));
    EXPECT_DOUBLE_EQ(std::stod(fields[3]),
                     report.metrics.drawdown_series[i].drawdown);
  }
  const std::vector<std::string> final_fields =
      SplitCsv(equity_lines.back());
  ASSERT_EQ(final_fields.size(), 4U);
  EXPECT_EQ(final_fields[1],
            std::to_string(report.equity_curve.back().equity));
  EXPECT_EQ(final_fields[2], "1234.5678");

  const std::vector<std::string> fill_lines =
      SplitLines(ReadFile(fills_file.path()));
  ASSERT_EQ(fill_lines.size(), report.fills.size() + 1U);
  EXPECT_EQ(
      fill_lines[0],
      "ts_ns,client_order_id,trade_id,symbol,side,fill_price_fixed,"
      "fill_price_yuan,fill_qty,fee_fixed,fee_yuan,stamp_tax_fixed,"
      "stamp_tax_yuan");

  for (std::size_t i = 0; i < report.fills.size(); ++i) {
    const FillEvent& fill = report.fills[i];
    const std::vector<std::string> fields = SplitCsv(fill_lines[i + 1]);
    ASSERT_EQ(fields.size(), 12U);
    EXPECT_EQ(fields[0], std::to_string(fill.ts_ns));
    EXPECT_EQ(fields[1], std::to_string(fill.client_order_id));
    EXPECT_EQ(fields[2], std::to_string(fill.trade_id));
    EXPECT_EQ(fields[3], std::to_string(fill.symbol));
    EXPECT_EQ(fields[4], fill.side == Side::kBuy ? "BUY" : "SELL");
    EXPECT_EQ(fields[5], std::to_string(fill.fill_price));
    EXPECT_EQ(std::stoll(fields[5]), fill.fill_price);
    EXPECT_DOUBLE_EQ(std::stod(fields[6]),
                     trading::FromFixedPrice(fill.fill_price));
    EXPECT_EQ(fields[7], std::to_string(fill.fill_qty));
    EXPECT_EQ(fields[8], std::to_string(fill.fee));
    EXPECT_DOUBLE_EQ(std::stod(fields[9]), trading::FromFixedPrice(fill.fee));
    EXPECT_EQ(fields[10], std::to_string(fill.stamp_tax));
    EXPECT_DOUBLE_EQ(std::stod(fields[11]),
                     trading::FromFixedPrice(fill.stamp_tax));
  }
  EXPECT_EQ(SplitCsv(fill_lines[1])[4], "BUY");
  EXPECT_EQ(SplitCsv(fill_lines[2])[4], "SELL");

  const std::string shorter_drawdown_csv = ReportExporter::FormatEquityCurveCsv(
      report.equity_curve,
      std::span<const DrawdownPoint>(report.metrics.drawdown_series.data(), 1));
  const std::vector<std::string> shorter_lines =
      SplitLines(shorter_drawdown_csv);
  ASSERT_EQ(shorter_lines.size(), report.equity_curve.size() + 1U);
  EXPECT_EQ(SplitCsv(shorter_lines[1])[3], "0.0");
  EXPECT_EQ(SplitCsv(shorter_lines[2])[3], "0.0");
}

TEST(ReportExporterTest, JsonExportsValidAndMatchCsvExactly) {
  const BacktestReport report = MakeSampleReport();
  TempFile summary_file(".json");
  TempFile full_file(".json");
  std::string error;

  ASSERT_TRUE(ReportExporter::ExportSummaryJson(
      summary_file.path(), report, &error))
      << error;
  EXPECT_TRUE(error.empty());
  ASSERT_TRUE(ReportExporter::ExportFullReportJson(
      full_file.path(), report, &error))
      << error;
  EXPECT_TRUE(error.empty());

  const std::string summary_text = ReadFile(summary_file.path());
  const JsonValue summary = ParseJson(summary_text);
  ASSERT_EQ(summary.type, JsonValue::Type::kObject);
  for (const std::string& key : RequiredSummaryKeys()) {
    EXPECT_NE(summary.object.find(key), summary.object.end()) << key;
  }

  EXPECT_EQ(StringOf(At(summary, "run_name")), report.run_name);
  EXPECT_EQ(NumberUInt64(At(summary, "num_periods")), 2U);
  EXPECT_DOUBLE_EQ(NumberDouble(At(summary, "total_return")), 0.2345678);
  EXPECT_DOUBLE_EQ(NumberDouble(At(summary, "annual_return")), 0.5);
  EXPECT_DOUBLE_EQ(NumberDouble(At(summary, "annual_volatility")), 0.1);
  EXPECT_DOUBLE_EQ(NumberDouble(At(summary, "sharpe_ratio")), 1.25);
  EXPECT_DOUBLE_EQ(NumberDouble(At(summary, "sortino_ratio")), 1.75);
  EXPECT_DOUBLE_EQ(NumberDouble(At(summary, "max_drawdown")), 0.02);
  EXPECT_DOUBLE_EQ(NumberDouble(At(summary, "calmar_ratio")), 25.0);
  EXPECT_DOUBLE_EQ(NumberDouble(At(summary, "turnover")), 3.5);
  EXPECT_DOUBLE_EQ(NumberDouble(At(summary, "mean_equity")), 1080.0);
  EXPECT_DOUBLE_EQ(NumberDouble(At(summary, "risk_free_rate_annual")), 0.02);
  EXPECT_DOUBLE_EQ(NumberDouble(At(summary, "annualization_factor")), 252.0);
  EXPECT_EQ(StringOf(At(summary, "turnover_convention")),
            "two_sided_notional / (2 * mean_equity)");
  EXPECT_EQ(StringOf(At(summary, "sortino_convention")),
            "downside_dev_denominator = total_N");
  EXPECT_EQ(NumberUInt64(At(summary, "equity_curve_count")), 3U);
  EXPECT_EQ(NumberUInt64(At(summary, "fills_count")), 2U);

  const trading::Price expected_final = report.equity_curve.back().equity;
  EXPECT_EQ(RawNumber(At(summary, "final_equity_fixed")),
            std::to_string(expected_final));
  EXPECT_EQ(NumberInt64(At(summary, "final_equity_fixed")), expected_final);
  EXPECT_EQ(RawNumber(At(summary, "final_equity_yuan")), "1234.5678");
  EXPECT_DOUBLE_EQ(NumberDouble(At(summary, "final_equity_yuan")),
                   trading::FromFixedPrice(expected_final));

  const std::string equity_csv = ReportExporter::FormatEquityCurveCsv(
      report.equity_curve, report.metrics.drawdown_series);
  const std::vector<std::string> csv_lines = SplitLines(equity_csv);
  const std::vector<std::string> final_csv_fields =
      SplitCsv(csv_lines.back());
  EXPECT_EQ(final_csv_fields[1],
            RawNumber(At(summary, "final_equity_fixed")));
  EXPECT_EQ(final_csv_fields[2], RawNumber(At(summary, "final_equity_yuan")));
  EXPECT_EQ(std::stoll(final_csv_fields[1]), expected_final);

  const JsonValue full = ParseJson(ReadFile(full_file.path()));
  ASSERT_EQ(full.type, JsonValue::Type::kObject);
  for (const std::string& key : RequiredSummaryKeys()) {
    EXPECT_NE(full.object.find(key), full.object.end()) << key;
  }
  EXPECT_EQ(StringOf(At(full, "run_name")), report.run_name);
  EXPECT_EQ(NumberInt64(At(full, "final_equity_fixed")), expected_final);

  const JsonValue& curve = At(full, "equity_curve");
  ASSERT_EQ(curve.type, JsonValue::Type::kArray);
  ASSERT_EQ(curve.array.size(), report.equity_curve.size());
  for (std::size_t i = 0; i < report.equity_curve.size(); ++i) {
    const EquityPoint& point = report.equity_curve[i];
    const JsonValue& entry = curve.array[i];
    EXPECT_EQ(NumberUInt64(At(entry, "ts_ns")), point.ts_ns);
    EXPECT_EQ(NumberInt64(At(entry, "equity_fixed")), point.equity);
    EXPECT_DOUBLE_EQ(NumberDouble(At(entry, "equity_yuan")),
                     trading::FromFixedPrice(point.equity));
    EXPECT_DOUBLE_EQ(NumberDouble(At(entry, "drawdown")),
                     report.metrics.drawdown_series[i].drawdown);
  }
  EXPECT_EQ(
      RawNumber(At(curve.array.back(), "equity_yuan")),
      RawNumber(At(summary, "final_equity_yuan")));
  EXPECT_EQ(RawNumber(At(curve.array.back(), "equity_fixed")),
            RawNumber(At(summary, "final_equity_fixed")));

  const JsonValue& fills = At(full, "fills");
  ASSERT_EQ(fills.type, JsonValue::Type::kArray);
  ASSERT_EQ(fills.array.size(), report.fills.size());
  for (std::size_t i = 0; i < report.fills.size(); ++i) {
    const FillEvent& fill = report.fills[i];
    const JsonValue& entry = fills.array[i];
    EXPECT_EQ(NumberUInt64(At(entry, "ts_ns")), fill.ts_ns);
    EXPECT_EQ(NumberUInt64(At(entry, "client_order_id")),
              fill.client_order_id);
    EXPECT_EQ(NumberUInt64(At(entry, "trade_id")), fill.trade_id);
    EXPECT_EQ(NumberUInt64(At(entry, "symbol")), fill.symbol);
    EXPECT_EQ(StringOf(At(entry, "side")),
              fill.side == Side::kBuy ? "BUY" : "SELL");
    EXPECT_EQ(NumberInt64(At(entry, "fill_price_fixed")), fill.fill_price);
    EXPECT_DOUBLE_EQ(NumberDouble(At(entry, "fill_price_yuan")),
                     trading::FromFixedPrice(fill.fill_price));
    EXPECT_EQ(NumberInt64(At(entry, "fill_qty")), fill.fill_qty);
    EXPECT_EQ(NumberInt64(At(entry, "fee_fixed")), fill.fee);
    EXPECT_DOUBLE_EQ(NumberDouble(At(entry, "fee_yuan")),
                     trading::FromFixedPrice(fill.fee));
    EXPECT_EQ(NumberInt64(At(entry, "stamp_tax_fixed")), fill.stamp_tax);
    EXPECT_DOUBLE_EQ(NumberDouble(At(entry, "stamp_tax_yuan")),
                     trading::FromFixedPrice(fill.stamp_tax));
  }
}

TEST(ReportExporterTest, NonFiniteMetricsAreSanitized) {
  BacktestReport report = MakeSampleReport();
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double inf = std::numeric_limits<double>::infinity();
  report.metrics.total_return = nan;
  report.metrics.annual_return = inf;
  report.metrics.annual_volatility = -inf;
  report.metrics.sharpe_ratio = nan;
  report.metrics.sortino_ratio = inf;
  report.metrics.max_drawdown = -inf;
  report.metrics.calmar_ratio = nan;
  report.metrics.turnover = inf;
  report.metrics.mean_equity = nan;
  report.metrics.risk_free_rate_annual = inf;
  report.metrics.annualization_factor = -inf;
  report.metrics.drawdown_series[1].drawdown = nan;

  const std::string summary_text =
      ReportExporter::FormatSummaryJson(report);
  EXPECT_TRUE(ContainsOnlyFiniteNumberTokens(summary_text)) << summary_text;
  const JsonValue summary = ParseJson(summary_text);
  for (const char* key :
       {"total_return", "annual_return", "annual_volatility", "sharpe_ratio",
        "sortino_ratio", "max_drawdown", "calmar_ratio", "turnover",
        "mean_equity", "risk_free_rate_annual", "annualization_factor"}) {
    EXPECT_DOUBLE_EQ(NumberDouble(At(summary, key)), 0.0) << key;
  }

  const std::string full_text =
      ReportExporter::FormatFullReportJson(report);
  EXPECT_TRUE(ContainsOnlyFiniteNumberTokens(full_text)) << full_text;
  const JsonValue full = ParseJson(full_text);
  const JsonValue& curve = At(full, "equity_curve");
  ASSERT_EQ(curve.array.size(), report.equity_curve.size());
  EXPECT_DOUBLE_EQ(NumberDouble(At(curve.array[1], "drawdown")), 0.0);

  const std::string equity_csv = ReportExporter::FormatEquityCurveCsv(
      report.equity_curve, report.metrics.drawdown_series);
  EXPECT_TRUE(ContainsOnlyFiniteNumberTokens(equity_csv)) << equity_csv;
  const std::vector<std::string> lines = SplitLines(equity_csv);
  ASSERT_EQ(lines.size(), report.equity_curve.size() + 1U);
  EXPECT_EQ(SplitCsv(lines[2])[3], "0.0");
}

TEST(ReportExporterTest, EmptyReportExportsValidHeadersAndZeroTotals) {
  BacktestReport report;
  report.run_name = "empty";
  report.metrics = PerformanceMetrics{};
  report.metrics.annualization_factor = 0.0;

  TempFile equity_file(".csv");
  TempFile fills_file(".csv");
  TempFile summary_file(".json");
  TempFile full_file(".json");
  std::string error;

  ASSERT_TRUE(ReportExporter::ExportEquityCurveCsv(
      equity_file.path(), report.equity_curve, {}, &error))
      << error;
  EXPECT_TRUE(error.empty());
  ASSERT_TRUE(ReportExporter::ExportFillsCsv(
      fills_file.path(), report.fills, &error))
      << error;
  EXPECT_TRUE(error.empty());
  ASSERT_TRUE(ReportExporter::ExportSummaryJson(
      summary_file.path(), report, &error))
      << error;
  EXPECT_TRUE(error.empty());
  ASSERT_TRUE(ReportExporter::ExportFullReportJson(
      full_file.path(), report, &error))
      << error;
  EXPECT_TRUE(error.empty());

  EXPECT_EQ(ReadFile(equity_file.path()),
            "ts_ns,equity_fixed,equity_yuan,drawdown\n");
  EXPECT_EQ(
      ReadFile(fills_file.path()),
      "ts_ns,client_order_id,trade_id,symbol,side,fill_price_fixed,"
      "fill_price_yuan,fill_qty,fee_fixed,fee_yuan,stamp_tax_fixed,"
      "stamp_tax_yuan\n");

  const JsonValue summary = ParseJson(ReadFile(summary_file.path()));
  EXPECT_EQ(StringOf(At(summary, "run_name")), "empty");
  EXPECT_EQ(NumberUInt64(At(summary, "num_periods")), 0U);
  EXPECT_EQ(NumberUInt64(At(summary, "equity_curve_count")), 0U);
  EXPECT_EQ(NumberUInt64(At(summary, "fills_count")), 0U);
  EXPECT_EQ(NumberInt64(At(summary, "final_equity_fixed")), 0);
  EXPECT_DOUBLE_EQ(NumberDouble(At(summary, "final_equity_yuan")), 0.0);
  for (const char* key :
       {"total_return", "annual_return", "annual_volatility", "sharpe_ratio",
        "sortino_ratio", "max_drawdown", "calmar_ratio", "turnover",
        "mean_equity", "risk_free_rate_annual", "annualization_factor"}) {
    EXPECT_DOUBLE_EQ(NumberDouble(At(summary, key)), 0.0) << key;
  }

  const JsonValue full = ParseJson(ReadFile(full_file.path()));
  EXPECT_EQ(At(full, "equity_curve").type, JsonValue::Type::kArray);
  EXPECT_TRUE(At(full, "equity_curve").array.empty());
  EXPECT_EQ(At(full, "fills").type, JsonValue::Type::kArray);
  EXPECT_TRUE(At(full, "fills").array.empty());
  EXPECT_EQ(NumberInt64(At(full, "final_equity_fixed")), 0);
}

TEST(ReportExporterTest, SuccessfulExportClearsPreexistingError) {
  const BacktestReport report = MakeSampleReport();
  TempFile equity_file(".csv");
  TempFile fills_file(".csv");
  TempFile summary_file(".json");
  TempFile full_file(".json");
  const std::string stale_error = "stale error from previous call";

  std::string error = stale_error;
  ASSERT_TRUE(ReportExporter::ExportEquityCurveCsv(
      equity_file.path(), report.equity_curve, report.metrics.drawdown_series,
      &error));
  EXPECT_TRUE(error.empty());

  error = stale_error;
  ASSERT_TRUE(ReportExporter::ExportFillsCsv(
      fills_file.path(), report.fills, &error));
  EXPECT_TRUE(error.empty());

  error = stale_error;
  ASSERT_TRUE(ReportExporter::ExportSummaryJson(
      summary_file.path(), report, &error));
  EXPECT_TRUE(error.empty());

  error = stale_error;
  ASSERT_TRUE(ReportExporter::ExportFullReportJson(
      full_file.path(), report, &error));
  EXPECT_TRUE(error.empty());
}

TEST(ReportExporterTest, UnwritablePathReturnsFalseAndSetsError) {
  const BacktestReport report = MakeSampleReport();
  const std::filesystem::path missing_dir =
      MakeUniquePath("_nonexistent_dir");
  ASSERT_FALSE(std::filesystem::exists(missing_dir));
  const std::filesystem::path bad_path = missing_dir / "report.out";
  std::string error;

  EXPECT_FALSE(ReportExporter::ExportEquityCurveCsv(
      bad_path, report.equity_curve, report.metrics.drawdown_series, &error));
  EXPECT_FALSE(error.empty());
  error.clear();

  EXPECT_FALSE(
      ReportExporter::ExportFillsCsv(bad_path, report.fills, &error));
  EXPECT_FALSE(error.empty());
  error.clear();

  EXPECT_FALSE(
      ReportExporter::ExportSummaryJson(bad_path, report, &error));
  EXPECT_FALSE(error.empty());
  error.clear();

  EXPECT_FALSE(
      ReportExporter::ExportFullReportJson(bad_path, report, &error));
  EXPECT_FALSE(error.empty());
  EXPECT_FALSE(std::filesystem::exists(bad_path));
}

}  // namespace
