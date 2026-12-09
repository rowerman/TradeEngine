#include "feedhub/storage/daily_bar_importer.h"

#include <algorithm>
#include <limits>
#include <vector>

namespace feedhub {

namespace {

constexpr std::uint64_t kNanosecondsPerDay = 86'400'000'000'000ULL;

[[nodiscard]] bool IsValidDate(
    const std::chrono::year_month_day& date) noexcept {
  return date.ok();
}

[[nodiscard]] bool ToDayStartNs(
    const std::chrono::year_month_day& date,
    std::uint64_t* timestamp_ns) noexcept {
  const std::chrono::sys_days days{date};
  const std::int64_t day_count = days.time_since_epoch().count();
  constexpr std::int64_t kMaxDays =
      static_cast<std::int64_t>(
          std::numeric_limits<std::uint64_t>::max() /
          kNanosecondsPerDay);
  if (day_count < 0 || day_count > kMaxDays) {
    return false;
  }
  // sys_days 的计数单位是天，必须按整日换算为纳秒。
  *timestamp_ns =
      static_cast<std::uint64_t>(day_count) * kNanosecondsPerDay;
  return true;
}

[[nodiscard]] bool MakeOhlcvBar(
    const trading::DailyBarRecord& record,
    const DailyBarImportRequest& request,
    OhlcvBar* bar) {
  if (record.stock_code != request.stock_code ||
      !IsValidDate(record.trade_date) ||
      record.trade_date < request.start_date ||
      record.trade_date > request.end_date ||
      record.open <= 0 || record.high <= 0 ||
      record.low <= 0 || record.close <= 0 ||
      record.high < std::max(record.open, record.close) ||
      record.low > std::min(record.open, record.close) ||
      record.vwap <= 0 || record.vwap < record.low ||
      record.vwap > record.high || record.volume <= 0) {
    return false;
  }

  std::uint64_t start_time_ns = 0;
  if (!ToDayStartNs(record.trade_date, &start_time_ns) ||
      start_time_ns >
          std::numeric_limits<std::uint64_t>::max() -
              kNanosecondsPerDay) {
    return false;
  }

  constexpr trading::Price kMaxTurnover =
      std::numeric_limits<trading::Price>::max();
  if (record.vwap > kMaxTurnover / record.volume) {
    return false;
  }

  *bar = {
      .symbol_id = request.symbol_id,
      .period = BarPeriod::k1d,
      .start_time_ns = start_time_ns,
      .end_time_ns = start_time_ns + kNanosecondsPerDay,
      .open = record.open,
      .high = record.high,
      .low = record.low,
      .close = record.close,
      .volume = record.volume,
      .turnover = record.vwap * record.volume,
      .is_incomplete = false,
  };
  return true;
}

}  // namespace

DailyBarImporter::DailyBarImporter(
    trading::IDailyBarSource& source,
    KvMarketStore& store) noexcept
    : source_(source), store_(store) {}

bool DailyBarImporter::ImportToStore(
    const DailyBarImportRequest& request,
    std::size_t* imported_bars) const {
  if (imported_bars != nullptr) {
    *imported_bars = 0;
  }
  if (request.stock_code.empty() || request.symbol_id == 0 ||
      !IsValidDate(request.start_date) ||
      !IsValidDate(request.end_date) ||
      request.start_date > request.end_date) {
    return false;
  }

  std::vector<trading::DailyBarRecord> records;
  if (!source_.LoadDailyBars(
          request.stock_code, request.start_date,
          request.end_date, &records)) {
    return false;
  }
  if (records.empty()) {
    return true;
  }

  // 公共契约要求升序；这里仍排序并拒绝重复日期，保护 KV 键唯一性。
  std::sort(
      records.begin(), records.end(),
      [](const trading::DailyBarRecord& lhs,
         const trading::DailyBarRecord& rhs) {
        return lhs.trade_date < rhs.trade_date;
      });

  std::vector<OhlcvBar> bars;
  bars.reserve(records.size());
  for (const trading::DailyBarRecord& record : records) {
    if (!bars.empty() &&
        record.trade_date == records[bars.size() - 1].trade_date) {
      return false;
    }
    OhlcvBar bar;
    if (!MakeOhlcvBar(record, request, &bar)) {
      return false;
    }
    bars.push_back(bar);
  }

  if (!store_.WriteBarsBatch(bars)) {
    return false;
  }
  if (imported_bars != nullptr) {
    *imported_bars = bars.size();
  }
  return true;
}

}  // namespace feedhub
