#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "feedhub/aggregator/bar_aggregator.h"
#include "feedhub/storage/daily_bar_importer.h"
#include "feedhub/storage/duckdb_daily_bar_source.h"

namespace {

constexpr std::uint64_t kNanosecondsPerSecond = 1'000'000'000ULL;
constexpr std::uint64_t kNanosecondsPerDay =
    86'400ULL * kNanosecondsPerSecond;
constexpr const char* kDefaultDatabase =
    "/home/hanwen/quant/data/databases/quant.duckdb";

class MemoryMarketKvClient final : public feedhub::MarketKvClient {
 public:
  feedhub::MarketKvGetStatus Get(
      std::string_view,
      std::string*) override {
    return feedhub::MarketKvGetStatus::kNotFound;
  }

  bool Apply(
      std::span<const feedhub::MarketKvMutation> mutations) override {
    for (const feedhub::MarketKvMutation& mutation : mutations) {
      if (mutation.type == feedhub::MarketKvMutationType::kPut) {
        values[mutation.key] = mutation.value;
      } else {
        values.erase(mutation.key);
      }
    }
    return true;
  }

  bool Scan(
      std::string_view start_key,
      std::string_view end_key,
      std::vector<feedhub::MarketKvEntry>* entries) override {
    entries->clear();
    for (auto iterator = values.lower_bound(std::string(start_key));
         iterator != values.end() && iterator->first < end_key;
         ++iterator) {
      entries->push_back({iterator->first, iterator->second});
    }
    return true;
  }

  std::map<std::string, std::string> values;
};

std::string DatabasePath() {
  const char* path = std::getenv("FEEDHUB_ASHARE_DB");
  return path == nullptr || *path == '\0' ? kDefaultDatabase : path;
}

std::uint64_t DayStartNs(
    std::chrono::year_month_day date) {
  return static_cast<std::uint64_t>(
             std::chrono::sys_days{date}.time_since_epoch().count()) *
         kNanosecondsPerDay;
}

feedhub::TradeTick MakeSyntheticTrade(
    trading::SymbolId symbol_id,
    std::chrono::year_month_day date,
    std::uint64_t time_of_day_ns,
    trading::Price price,
    trading::Qty qty) {
  return {
      .symbol_id = symbol_id,
      .timestamp_ns = DayStartNs(date) + time_of_day_ns,
      .price = price,
      .qty = qty,
      .is_test = false,
  };
}

TEST(AshareVerifyTest, LoadsRealDailyBarsWithInclusiveDateRange) {
  if (!std::filesystem::exists(DatabasePath())) {
    GTEST_SKIP() << "DuckDB A 股数据库不存在: " << DatabasePath();
  }

  feedhub::DuckDbDailyBarSource source{DatabasePath()};
  std::vector<trading::DailyBarRecord> bars;
  ASSERT_TRUE(source.LoadDailyBars(
      "SH600000", std::chrono::year{2026} / 9 / 21,
      std::chrono::year{2026} / 9 / 30, &bars));
  ASSERT_EQ(bars.size(), 7U);
  EXPECT_EQ(bars.front().trade_date,
            std::chrono::year{2026} / 9 / 21);
  EXPECT_EQ(bars.back().trade_date,
            std::chrono::year{2026} / 9 / 30);
  EXPECT_EQ(bars.front().open, 90'400);
  EXPECT_EQ(bars.front().high, 90'600);
  EXPECT_EQ(bars.front().low, 89'100);
  EXPECT_EQ(bars.front().close, 90'100);
  EXPECT_EQ(bars.front().volume, 65'906'232);
  EXPECT_EQ(bars.front().vwap, 90'051);

  ASSERT_TRUE(source.LoadDailyBars(
      "SZ000001", std::chrono::year{2026} / 9 / 21,
      std::chrono::year{2026} / 9 / 22, &bars));
  EXPECT_FALSE(bars.empty());
  EXPECT_TRUE(std::ranges::all_of(
      bars, [](const trading::DailyBarRecord& bar) {
        return bar.stock_code == "SZ000001" &&
               bar.trade_date >= std::chrono::year{2026} / 9 / 21 &&
               bar.trade_date <= std::chrono::year{2026} / 9 / 22;
      }));

  EXPECT_FALSE(source.LoadDailyBars(
      "SH600000", std::chrono::year{2026} / 10 / 1,
      std::chrono::year{2026} / 9 / 30, &bars));
}

TEST(AshareVerifyTest, ImportsRealBarsAndMatchesDailyAggregation) {
  if (!std::filesystem::exists(DatabasePath())) {
    GTEST_SKIP() << "DuckDB A 股数据库不存在: " << DatabasePath();
  }

  feedhub::DuckDbDailyBarSource source{DatabasePath()};
  MemoryMarketKvClient client;
  feedhub::KvMarketStore store{client};
  feedhub::DailyBarImporter importer{source, store};
  const feedhub::DailyBarImportRequest request{
      .stock_code = "SH600000",
      .symbol_id = 600000,
      .start_date = std::chrono::year{2026} / 9 / 21,
      .end_date = std::chrono::year{2026} / 9 / 30,
  };

  std::size_t imported = 0;
  ASSERT_TRUE(importer.ImportToStore(request, &imported));
  ASSERT_EQ(imported, 7U);

  std::vector<trading::DailyBarRecord> source_bars;
  ASSERT_TRUE(source.LoadDailyBars(
      request.stock_code, request.start_date,
      request.end_date, &source_bars));
  ASSERT_EQ(source_bars.size(), imported);

  std::vector<feedhub::OhlcvBar> stored_bars;
  const std::uint64_t query_end =
      DayStartNs(request.end_date) + kNanosecondsPerDay;
  ASSERT_TRUE(store.QueryBars(
      request.symbol_id, feedhub::BarPeriod::k1d,
      DayStartNs(request.start_date), query_end, 32,
      &stored_bars));
  ASSERT_EQ(stored_bars.size(), source_bars.size());
  for (std::size_t index = 0; index < stored_bars.size(); ++index) {
    EXPECT_EQ(stored_bars[index].start_time_ns,
              DayStartNs(source_bars[index].trade_date));
    EXPECT_EQ(stored_bars[index].open, source_bars[index].open);
    EXPECT_EQ(stored_bars[index].high, source_bars[index].high);
    EXPECT_EQ(stored_bars[index].low, source_bars[index].low);
    EXPECT_EQ(stored_bars[index].close, source_bars[index].close);
    EXPECT_EQ(stored_bars[index].volume, source_bars[index].volume);
  }

  feedhub::BarAggregator aggregator{
      request.symbol_id, {feedhub::BarPeriod::k1d}};
  std::vector<feedhub::OhlcvBar> aggregated;
  [[maybe_unused]] const auto observer_id =
      aggregator.AddBarClosedCallback(
          [&aggregated](const feedhub::OhlcvBar& bar) {
            aggregated.push_back(bar);
          });

  constexpr std::uint64_t kOpenTimeNs =
      9ULL * 3'600 * kNanosecondsPerSecond;
  constexpr std::uint64_t kLowTimeNs =
      10ULL * 3'600 * kNanosecondsPerSecond;
  constexpr std::uint64_t kHighTimeNs =
      14ULL * 3'600 * kNanosecondsPerSecond;
  constexpr std::uint64_t kCloseTimeNs =
      14ULL * 3'600 * kNanosecondsPerSecond +
      30ULL * 60 * kNanosecondsPerSecond;

  for (const trading::DailyBarRecord& bar : source_bars) {
    ASSERT_GT(bar.volume, 3);
    ASSERT_TRUE(aggregator.OnTrade(MakeSyntheticTrade(
        request.symbol_id, bar.trade_date, kOpenTimeNs,
        bar.open, 1)))
        << "date=" << bar.trade_date << " open=" << bar.open
        << " volume=" << bar.volume;
    ASSERT_TRUE(aggregator.OnTrade(MakeSyntheticTrade(
        request.symbol_id, bar.trade_date, kLowTimeNs,
        bar.low, 1)));
    ASSERT_TRUE(aggregator.OnTrade(MakeSyntheticTrade(
        request.symbol_id, bar.trade_date, kHighTimeNs,
        bar.high, 1)));
    ASSERT_TRUE(aggregator.OnTrade(MakeSyntheticTrade(
        request.symbol_id, bar.trade_date, kCloseTimeNs,
        bar.close, bar.volume - 3)));
  }

  // 再喂入下一日首笔成交，触发最后一个日桶闭合。
  const std::chrono::year_month_day next_day{
      std::chrono::sys_days{request.end_date} +
      std::chrono::days{1}};
  ASSERT_TRUE(aggregator.OnTrade(MakeSyntheticTrade(
      request.symbol_id, next_day, kOpenTimeNs,
      source_bars.back().close, 1)));
  ASSERT_EQ(aggregated.size(), source_bars.size());
  for (std::size_t index = 0; index < aggregated.size(); ++index) {
    EXPECT_EQ(aggregated[index].open, source_bars[index].open);
    EXPECT_EQ(aggregated[index].high, source_bars[index].high);
    EXPECT_EQ(aggregated[index].low, source_bars[index].low);
    EXPECT_EQ(aggregated[index].close, source_bars[index].close);
    EXPECT_EQ(aggregated[index].volume, source_bars[index].volume);
  }
}

}  // namespace
