#include "backtest/data_feed.h"

#include <algorithm>
#include <exception>
#include <limits>
#include <utility>

namespace backtest {

bool SymbolCodeMap::Register(std::string stock_code,
                             trading::SymbolId symbol_id) {
  if (stock_code.empty()) {
    return false;
  }
  if (code_to_id_.find(stock_code) != code_to_id_.end()) {
    return false;
  }
  if (id_to_code_.find(symbol_id) != id_to_code_.end()) {
    return false;
  }
  auto [it, inserted] =
      id_to_code_.emplace(symbol_id, std::move(stock_code));
  if (!inserted) {
    return false;
  }
  try {
    if (!code_to_id_.emplace(it->second, symbol_id).second) {
      id_to_code_.erase(it);
      return false;
    }
  } catch (...) {
    id_to_code_.erase(it);
    throw;
  }
  return true;
}

std::optional<trading::SymbolId> SymbolCodeMap::FindSymbolId(
    std::string_view stock_code) const {
  const auto it = code_to_id_.find(std::string(stock_code));
  if (it == code_to_id_.end()) {
    return std::nullopt;
  }
  return it->second;
}

std::optional<std::string_view> SymbolCodeMap::FindStockCode(
    trading::SymbolId symbol_id) const {
  const auto it = id_to_code_.find(symbol_id);
  if (it == id_to_code_.end()) {
    return std::nullopt;
  }
  return std::string_view(it->second);
}

std::optional<TimestampNs> TradeDateToCloseTsNs(
    std::chrono::year_month_day date,
    std::uint64_t close_time_of_day_ns) noexcept {
  constexpr std::uint64_t kSecondsPerDay = 86'400ULL;
  constexpr std::uint64_t kNsPerSecond = 1'000'000'000ULL;
  constexpr std::uint64_t kNsPerDay = kSecondsPerDay * kNsPerSecond;

  if (!date.ok() || close_time_of_day_ns >= kNsPerDay) {
    return std::nullopt;
  }
  const std::chrono::sys_days sys_date{date};
  const auto days = sys_date.time_since_epoch().count();
  if (days < 0) {
    return std::nullopt;
  }
  const auto unsigned_days = static_cast<std::uint64_t>(days);
  constexpr std::uint64_t kMaxDays =
      (std::numeric_limits<std::uint64_t>::max() - (kNsPerDay - 1)) /
      kNsPerDay;
  if (unsigned_days > kMaxDays) {
    return std::nullopt;
  }
  return unsigned_days * kNsPerDay + close_time_of_day_ns;
}

DailyBarSourceAdapter::DailyBarSourceAdapter(
    trading::IDailyBarSource& source, SymbolCodeMap symbol_map,
    std::string stock_code, std::chrono::year_month_day start_date,
    std::chrono::year_month_day end_date,
    std::uint64_t close_time_of_day_ns)
    : source_(source),
      symbol_map_(std::move(symbol_map)),
      stock_code_(std::move(stock_code)),
      start_date_(start_date),
      end_date_(end_date),
      close_time_of_day_ns_(close_time_of_day_ns) {}

bool DailyBarSourceAdapter::EnsureLoaded() {
  if (loaded_) {
    return last_error_.empty();
  }
  loaded_ = true;
  bars_.clear();
  next_index_ = 0;

  const auto mapped = symbol_map_.FindSymbolId(stock_code_);
  if (!mapped.has_value()) {
    last_error_ =
        "stock code not registered in SymbolCodeMap: " + stock_code_;
    return false;
  }
  symbol_id_ = *mapped;

  try {
    if (!source_.LoadDailyBars(stock_code_, start_date_, end_date_, &bars_)) {
      bars_.clear();
      last_error_ = "daily bar source failed for stock code: " + stock_code_;
      return false;
    }
  } catch (const std::exception& e) {
    bars_.clear();
    last_error_ = "daily bar source threw exception for stock code " +
                  stock_code_ + ": " + e.what();
    return false;
  }
  return true;
}

bool DailyBarSourceAdapter::Next(Event* out) {
  if (out == nullptr) {
    return false;
  }
  if (!EnsureLoaded()) {
    return false;
  }

  while (next_index_ < bars_.size()) {
    const trading::DailyBarRecord& bar = bars_[next_index_++];
    if (bar.stock_code != stock_code_) {
      ++skipped_;
      continue;
    }
    if (bar.open <= 0 || bar.high <= 0 || bar.low <= 0 || bar.close <= 0 ||
        bar.high < bar.low ||
        bar.high < std::max(bar.open, bar.close) ||
        bar.low > std::min(bar.open, bar.close) || bar.volume < 0 ||
        bar.vwap < 0) {
      ++skipped_;
      continue;
    }
    const auto ts_ns =
        TradeDateToCloseTsNs(bar.trade_date, close_time_of_day_ns_);
    if (!ts_ns.has_value()) {
      ++skipped_;
      continue;
    }

    BarEvent bar_event;
    bar_event.symbol = symbol_id_;
    bar_event.ts_ns = *ts_ns;
    bar_event.open = bar.open;
    bar_event.high = bar.high;
    bar_event.low = bar.low;
    bar_event.close = bar.close;
    bar_event.volume = bar.volume;
    bar_event.vwap = bar.vwap;
    bar_event.limit_up = 0;
    bar_event.limit_down = 0;

    Event event;
    event.ts_ns = *ts_ns;
    event.priority = EventPriority::kMarketTick;
    event.seq = 0;
    event.payload = bar_event;
    *out = event;
    return true;
  }
  return false;
}

void DailyBarSourceAdapter::Reset() {
  loaded_ = false;
  next_index_ = 0;
  symbol_id_ = 0;
  skipped_ = 0;
  last_error_.clear();
  bars_.clear();
}

std::size_t DailyBarSourceAdapter::SkippedLines() const noexcept {
  return skipped_;
}

const std::string& DailyBarSourceAdapter::LastError() const noexcept {
  return last_error_;
}

}  // namespace backtest
