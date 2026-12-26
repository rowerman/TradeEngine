#include "backtest/data_feed.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <exception>
#include <system_error>
#include <utility>

#include "trading_common/fixed_point.h"

namespace backtest {
namespace {

bool IsBlankLine(std::string_view line) {
  for (const char c : line) {
    if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
      return false;
    }
  }
  return true;
}

std::string_view Trim(std::string_view field) {
  std::size_t begin = 0;
  while (begin < field.size() &&
         (field[begin] == ' ' || field[begin] == '\t' || field[begin] == '\r')) {
    ++begin;
  }
  std::size_t end = field.size();
  while (end > begin &&
         (field[end - 1] == ' ' || field[end - 1] == '\t' ||
          field[end - 1] == '\r')) {
    --end;
  }
  return field.substr(begin, end - begin);
}

template <typename T>
bool ParseInteger(std::string_view field, T* out) {
  if (field.empty()) {
    return false;
  }
  T value{};
  const char* begin = field.data();
  const char* end = begin + field.size();
  const auto [ptr, ec] = std::from_chars(begin, end, value);
  if (ec != std::errc{} || ptr != end) {
    return false;
  }
  *out = value;
  return true;
}

bool ParsePrice(std::string_view field, CsvPriceFormat format,
                trading::Price* out) {
  if (field.empty()) {
    return false;
  }
  if (format == CsvPriceFormat::kFixedPoint) {
    return ParseInteger(field, out);
  }
  double yuan = 0.0;
  const char* begin = field.data();
  const char* end = begin + field.size();
  const auto [ptr, ec] = std::from_chars(begin, end, yuan);
  if (ec != std::errc{} || ptr != end || !std::isfinite(yuan)) {
    return false;
  }
  try {
    *out = trading::ToFixedPrice(yuan);
  } catch (const std::exception&) {
    return false;
  }
  return true;
}

struct SplitLine {
  std::array<std::string_view, 10> fields{};
  std::size_t count{0};
  bool overflow{false};
};

SplitLine SplitFields(std::string_view line) {
  SplitLine result;
  std::size_t start = 0;
  while (true) {
    const std::size_t comma = line.find(',', start);
    const std::string_view raw =
        comma == std::string_view::npos
            ? line.substr(start)
            : line.substr(start, comma - start);
    if (result.count >= result.fields.size()) {
      result.overflow = true;
      break;
    }
    result.fields[result.count++] = Trim(raw);
    if (comma == std::string_view::npos) {
      break;
    }
    start = comma + 1;
  }
  return result;
}

bool ParseBarLine(std::string_view line, CsvPriceFormat format, Event* out) {
  const SplitLine split = SplitFields(line);
  if (split.overflow || (split.count != 8 && split.count != 10)) {
    return false;
  }
  const auto& fields = split.fields;

  std::uint32_t symbol = 0;
  std::uint64_t ts_ns = 0;
  trading::Price open = 0;
  trading::Price high = 0;
  trading::Price low = 0;
  trading::Price close = 0;
  trading::Qty volume = 0;
  trading::Price vwap = 0;
  trading::Price limit_up = 0;
  trading::Price limit_down = 0;

  if (!ParseInteger(fields[0], &symbol) || !ParseInteger(fields[1], &ts_ns) ||
      !ParsePrice(fields[2], format, &open) ||
      !ParsePrice(fields[3], format, &high) ||
      !ParsePrice(fields[4], format, &low) ||
      !ParsePrice(fields[5], format, &close) ||
      !ParseInteger(fields[6], &volume) ||
      !ParsePrice(fields[7], format, &vwap)) {
    return false;
  }
  if (split.count == 10) {
    if (!ParsePrice(fields[8], format, &limit_up) ||
        !ParsePrice(fields[9], format, &limit_down)) {
      return false;
    }
  }

  if (open <= 0 || high <= 0 || low <= 0 || close <= 0 || high < low ||
      high < std::max(open, close) || low > std::min(open, close)) {
    return false;
  }
  if (volume < 0 || vwap < 0 || limit_up < 0 || limit_down < 0) {
    return false;
  }
  if (limit_up > 0 && limit_down > 0 && limit_up < limit_down) {
    return false;
  }

  BarEvent bar;
  bar.symbol = symbol;
  bar.ts_ns = ts_ns;
  bar.open = open;
  bar.high = high;
  bar.low = low;
  bar.close = close;
  bar.volume = volume;
  bar.vwap = vwap;
  bar.limit_up = limit_up;
  bar.limit_down = limit_down;

  Event event;
  event.ts_ns = ts_ns;
  event.priority = EventPriority::kMarketTick;
  event.seq = 0;
  event.payload = bar;
  *out = event;
  return true;
}

}  // namespace

CsvBarFeed::CsvBarFeed(std::string path, CsvBarFeedOptions options)
    : path_(std::move(path)), options_(options) {
  Open();
}

void CsvBarFeed::Open() {
  stream_.close();
  stream_.clear();
  skipped_ = 0;
  last_error_.clear();
  header_pending_ = options_.skip_header;
  stream_.open(path_, std::ios::in);
  if (!stream_.is_open()) {
    last_error_ = "failed to open CSV bar file: " + path_;
  }
}

void CsvBarFeed::Reset() { Open(); }

bool CsvBarFeed::Next(Event* out) {
  if (out == nullptr) {
    return false;
  }
  if (!last_error_.empty() || !stream_.is_open()) {
    return false;
  }

  while (std::getline(stream_, line_buf_)) {
    if (!line_buf_.empty() && line_buf_.back() == '\r') {
      line_buf_.pop_back();
    }
    if (IsBlankLine(line_buf_)) {
      continue;
    }
    if (header_pending_) {
      header_pending_ = false;
      continue;
    }
    Event event;
    if (ParseBarLine(line_buf_, options_.price_format, &event)) {
      *out = event;
      return true;
    }
    ++skipped_;
  }

  if (stream_.bad()) {
    last_error_ = "failed to read CSV bar file: " + path_;
  }
  return false;
}

std::size_t CsvBarFeed::SkippedLines() const noexcept { return skipped_; }

const std::string& CsvBarFeed::LastError() const noexcept {
  return last_error_;
}

}  // namespace backtest
