#pragma once

#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "backtest/events.h"
#include "trading_common/daily_bar_source.h"
#include "trading_common/types.h"

namespace backtest {

// Streaming historical market data source yielding Events in source order.
// Next() returns false on EOF or fatal error; LastError() is non-empty only
// after a fatal error. Malformed records are skipped and counted.
class IDataFeed {
 public:
  virtual ~IDataFeed() = default;

  // Fills *out and returns true when another valid event is available.
  // Returns false at EOF or on fatal error, and safely returns false when
  // out == nullptr.
  virtual bool Next(Event* out) = 0;

  // Rewinds to the beginning of the feed (if supported) and clears counters
  // and error state.
  virtual void Reset() = 0;

  // Number of malformed records skipped since creation/Reset().
  virtual std::size_t SkippedLines() const noexcept { return 0; }

  // Empty when no fatal error has occurred.
  virtual const std::string& LastError() const noexcept = 0;
};

// How CSV price fields (open/high/low/close/vwap/limit_up/limit_down) are
// encoded: either raw trading::Price fixed-point integers (scale 10'000) or
// decimal yuan strings (e.g. "10.25") converted via trading::ToFixedPrice.
enum class CsvPriceFormat : std::uint8_t {
  kFixedPoint = 0,
  kDecimalYuan = 1,
};

struct CsvBarFeedOptions {
  // Skip the first non-blank line as a header.
  bool skip_header{true};
  CsvPriceFormat price_format{CsvPriceFormat::kFixedPoint};
};

// CSV bar feed with columns:
//   symbol,ts_ns,open,high,low,close,volume,vwap[,limit_up,limit_down]
// - symbol is a numeric trading::SymbolId (uint32).
// - ts_ns is an unsigned nanosecond timestamp.
// - volume is a non-negative integer quantity.
// - Rows must have exactly 8 columns (no price limits) or 10 columns (both
//   limit_up and limit_down); any other column count is malformed.
// - LF and CRLF line endings are accepted; blank/whitespace-only lines are
//   ignored without counting as skipped. Malformed rows (non-numeric fields,
//   OHLC <= 0, high < low, high < max(open, close), low > min(open, close),
//   negative volume/vwap/limits, limit_up > 0 && limit_down > 0 &&
//   limit_up < limit_down, wrong column count) increment SkippedLines() and
//   are skipped.
// - Each valid row yields Event{ts_ns, EventPriority::kMarketTick, BarEvent}.
class CsvBarFeed final : public IDataFeed {
 public:
  explicit CsvBarFeed(std::string path,
                      CsvBarFeedOptions options = CsvBarFeedOptions{});

  bool Next(Event* out) override;
  void Reset() override;
  std::size_t SkippedLines() const noexcept override;
  const std::string& LastError() const noexcept override;

 private:
  void Open();

  std::string path_;
  CsvBarFeedOptions options_;
  std::ifstream stream_;
  std::string line_buf_;
  bool header_pending_{true};
  std::size_t skipped_{0};
  std::string last_error_;
};

inline constexpr std::array<char, 4> kBinaryTickMagic = {'B', 'T', 'K', '1'};
inline constexpr std::uint32_t kBinaryTickVersion = 1;

inline constexpr std::uint8_t kBinarySideUnknown = 0;
inline constexpr std::uint8_t kBinarySideBuy = 1;
inline constexpr std::uint8_t kBinarySideSell = 2;

// Host-endian fixed-layout tick record (32 bytes); little-endian hosts
// are required by the static_assert below.
struct BinaryTickRecord {
  std::uint64_t ts_ns{0};
  std::uint32_t symbol{0};
  std::uint8_t side_code{kBinarySideUnknown};
  std::uint8_t reserved[3]{0, 0, 0};
  std::int64_t price{0};
  std::int64_t qty{0};
};

static_assert(std::is_trivially_copyable_v<BinaryTickRecord>);
static_assert(std::is_standard_layout_v<BinaryTickRecord>);
static_assert(sizeof(BinaryTickRecord) == 32);
static_assert(std::endian::native == std::endian::little,
              "BinaryTickRecord requires a little-endian host");
static_assert(offsetof(BinaryTickRecord, price) == 16);
static_assert(offsetof(BinaryTickRecord, qty) == 24);

// 16-byte file header preceding packed BinaryTickRecord entries.
struct BinaryTickHeader {
  std::array<char, 4> magic{{'B', 'T', 'K', '1'}};
  std::uint32_t version{kBinaryTickVersion};
  std::uint32_t record_size{sizeof(BinaryTickRecord)};
  std::uint32_t reserved{0};
};

static_assert(std::is_trivially_copyable_v<BinaryTickHeader>);
static_assert(std::is_standard_layout_v<BinaryTickHeader>);
static_assert(sizeof(BinaryTickHeader) == 16);

// Writes a header and the given records to path, overwriting any existing
// file. On failure returns false and, when error is non-null, stores a
// message; on success clears *error when non-null.
bool WriteBinaryTickFile(const std::string& path,
                         const std::vector<BinaryTickRecord>& records,
                         std::string* error = nullptr);

// Fixed-layout binary tick feed. The header magic, version, and record_size
// are validated on open; truncation (header or trailing partial record) is a
// fatal error reported via LastError(). Records with price <= 0, qty <= 0, or
// side_code outside {0, 1, 2} are skipped and counted in SkippedLines().
// Side codes: 0 = unknown (std::nullopt), 1 = buy, 2 = sell.
// Each valid record yields Event{ts_ns, kMarketTick, TradeTickEvent}.
class BinaryTickFeed final : public IDataFeed {
 public:
  explicit BinaryTickFeed(std::string path);

  bool Next(Event* out) override;
  void Reset() override;
  std::size_t SkippedLines() const noexcept override;
  const std::string& LastError() const noexcept override;

 private:
  void Open();

  std::string path_;
  std::ifstream stream_;
  std::size_t skipped_{0};
  std::string last_error_;
};

// Bidirectional mapping between stock codes (e.g. "600000") and SymbolIds.
class SymbolCodeMap {
 public:
  // Rejects empty stock_code, duplicate stock_code, and duplicate symbol_id.
  bool Register(std::string stock_code, trading::SymbolId symbol_id);

  std::optional<trading::SymbolId> FindSymbolId(
      std::string_view stock_code) const;
  std::optional<std::string_view> FindStockCode(
      trading::SymbolId symbol_id) const;

 private:
  std::unordered_map<std::string, trading::SymbolId> code_to_id_;
  std::unordered_map<trading::SymbolId, std::string> id_to_code_;
};

// Default A-share close time-of-day offset: 15:00:00 in nanoseconds.
inline constexpr std::uint64_t kDefaultCloseTimeOfDayNs =
    15ULL * 3'600ULL * 1'000'000'000ULL;

// Converts a trading date to a close timestamp expressed as nanoseconds since
// the Unix epoch: sys_days{date} days * 86'400 * 1e9 + close_time_of_day_ns.
//
// Timezone convention: kDefaultCloseTimeOfDayNs and close_time_of_day_ns are
// naive exchange wall-clock offsets applied directly on the UTC epoch (i.e.
// std::chrono::sys_days{date} + offset, matching FeedHub). The returned
// timestamp is NOT a true UTC instant for the exchange's local time; callers
// that mix daily bars with real UTC tick timestamps must pass a UTC-adjusted
// offset (e.g. 07:00:00 = 25'200'000'000'000 ns for A-share CST/UTC+8).
//
// Returns std::nullopt when the date is invalid (e.g. Feb 30), predates
// 1970-01-01, close_time_of_day_ns >= 24h, or the result would overflow.
std::optional<TimestampNs> TradeDateToCloseTsNs(
    std::chrono::year_month_day date,
    std::uint64_t close_time_of_day_ns = kDefaultCloseTimeOfDayNs) noexcept;

// Adapts trading::IDailyBarSource to IDataFeed for a single stock code.
// The non-owning `source` reference must outlive this adapter.
// Bars are loaded lazily on the first Next() after construction/Reset();
// Reset() discards cached bars and reloads from the source on next Next().
// Each valid record becomes Event{close_ts_ns, kMarketTick, BarEvent} with
// limit_up = 0 and limit_down = 0 (limit prices unavailable from the source).
// Bars whose stock_code does not match `stock_code` are skipped.
// Bars with OHLC <= 0, high < low, high < max(open, close),
// low > min(open, close), negative volume/vwap, or an invalid date
// are skipped and counted in SkippedLines().
class DailyBarSourceAdapter final : public IDataFeed {
 public:
  DailyBarSourceAdapter(trading::IDailyBarSource& source,
                        SymbolCodeMap symbol_map, std::string stock_code,
                        std::chrono::year_month_day start_date,
                        std::chrono::year_month_day end_date,
                        std::uint64_t close_time_of_day_ns =
                            kDefaultCloseTimeOfDayNs);

  bool Next(Event* out) override;
  void Reset() override;
  std::size_t SkippedLines() const noexcept override;
  const std::string& LastError() const noexcept override;

 private:
  bool EnsureLoaded();

  trading::IDailyBarSource& source_;
  SymbolCodeMap symbol_map_;
  std::string stock_code_;
  std::chrono::year_month_day start_date_;
  std::chrono::year_month_day end_date_;
  std::uint64_t close_time_of_day_ns_;
  std::vector<trading::DailyBarRecord> bars_;
  std::size_t next_index_{0};
  trading::SymbolId symbol_id_{0};
  std::size_t skipped_{0};
  bool loaded_{false};
  std::string last_error_;
};

}  // namespace backtest
