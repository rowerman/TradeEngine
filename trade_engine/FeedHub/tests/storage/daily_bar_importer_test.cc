#include <algorithm>
#include <chrono>
#include <cstddef>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "feedhub/storage/daily_bar_importer.h"

namespace {

constexpr std::uint64_t kNanosecondsPerDay = 86'400'000'000'000ULL;

class MemoryMarketKvClient final : public feedhub::MarketKvClient {
 public:
  feedhub::MarketKvGetStatus Get(
      std::string_view,
      std::string*) override {
    return feedhub::MarketKvGetStatus::kNotFound;
  }

  bool Apply(
      std::span<const feedhub::MarketKvMutation> mutations) override {
    if (fail_apply) {
      return false;
    }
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
  bool fail_apply = false;
};

class MemoryDailyBarSource final : public trading::IDailyBarSource {
 public:
  bool LoadDailyBars(
      std::string_view,
      std::chrono::year_month_day,
      std::chrono::year_month_day,
      std::vector<trading::DailyBarRecord>* bars) override {
    if (fail) {
      return false;
    }
    *bars = records;
    return true;
  }

  std::vector<trading::DailyBarRecord> records;
  bool fail = false;
};

trading::DailyBarRecord MakeRecord(
    std::chrono::year_month_day date,
    trading::Price close = 100'500) {
  return {
      .stock_code = "SH600000",
      .trade_date = date,
      .open = 100'000,
      .high = 102'000,
      .low = 99'000,
      .close = close,
      .volume = 1'000,
      .vwap = 100'250,
  };
}

feedhub::DailyBarImportRequest MakeRequest() {
  return {
      .stock_code = "SH600000",
      .symbol_id = 7,
      .start_date = std::chrono::year{2026} / 1 / 1,
      .end_date = std::chrono::year{2026} / 1 / 31,
  };
}

}  // namespace

TEST(DailyBarImporterTest, ImportsSortedUtcDailyBarsWithFixedVwap) {
  MemoryDailyBarSource source;
  source.records = {
      MakeRecord(std::chrono::year{2026} / 1 / 6, 101'500),
      MakeRecord(std::chrono::year{2026} / 1 / 5, 100'500),
  };
  MemoryMarketKvClient client;
  feedhub::KvMarketStore store{client};
  feedhub::DailyBarImporter importer{source, store};

  std::size_t imported = 0;
  ASSERT_TRUE(importer.ImportToStore(MakeRequest(), &imported));
  EXPECT_EQ(imported, 2U);

  std::vector<feedhub::OhlcvBar> bars;
  ASSERT_TRUE(store.QueryBars(
      7, feedhub::BarPeriod::k1d, 0, UINT64_MAX, 10, &bars));
  ASSERT_EQ(bars.size(), 2U);
  EXPECT_EQ(bars[0].start_time_ns, 1'767'571'200'000'000'000ULL);
  EXPECT_EQ(bars[0].end_time_ns,
            bars[0].start_time_ns + kNanosecondsPerDay);
  EXPECT_EQ(bars[0].open, 100'000);
  EXPECT_EQ(bars[0].high, 102'000);
  EXPECT_EQ(bars[0].low, 99'000);
  EXPECT_EQ(bars[0].close, 100'500);
  EXPECT_EQ(bars[0].volume, 1'000);
  EXPECT_EQ(bars[0].turnover, 100'250'000);
  EXPECT_EQ(bars[1].close, 101'500);
}

TEST(DailyBarImporterTest, RejectsInvalidSourceRowsWithoutWriting) {
  MemoryDailyBarSource source;
  MemoryMarketKvClient client;
  feedhub::KvMarketStore store{client};
  feedhub::DailyBarImporter importer{source, store};

  auto request = MakeRequest();
  source.records = {
      {
          .stock_code = "SZ000001",
          .trade_date = std::chrono::year{2026} / 1 / 5,
          .open = 100'000,
          .high = 101'000,
          .low = 99'000,
          .close = 100'500,
          .volume = 1,
          .vwap = 100'000,
      },
  };
  EXPECT_FALSE(importer.ImportToStore(request));

  source.records = {
      MakeRecord(std::chrono::year{2026} / 1 / 5),
      MakeRecord(std::chrono::year{2026} / 1 / 5),
  };
  EXPECT_FALSE(importer.ImportToStore(request));

  source.records = {MakeRecord(std::chrono::year{2025} / 12 / 31)};
  EXPECT_FALSE(importer.ImportToStore(request));
  EXPECT_TRUE(client.values.empty());
}

TEST(DailyBarImporterTest, RejectsSourceAndStoreFailures) {
  MemoryDailyBarSource source;
  MemoryMarketKvClient client;
  feedhub::KvMarketStore store{client};
  feedhub::DailyBarImporter importer{source, store};
  std::size_t imported = 99;

  source.fail = true;
  EXPECT_FALSE(importer.ImportToStore(MakeRequest(), &imported));
  EXPECT_EQ(imported, 0U);

  source.fail = false;
  source.records = {MakeRecord(std::chrono::year{2026} / 1 / 5)};
  client.fail_apply = true;
  EXPECT_FALSE(importer.ImportToStore(MakeRequest(), &imported));
  EXPECT_EQ(imported, 0U);
  EXPECT_TRUE(client.values.empty());
}

TEST(DailyBarImporterTest, AcceptsEmptyRangeAndRejectsInvalidRequest) {
  MemoryDailyBarSource source;
  MemoryMarketKvClient client;
  feedhub::KvMarketStore store{client};
  feedhub::DailyBarImporter importer{source, store};

  std::size_t imported = 99;
  EXPECT_TRUE(importer.ImportToStore(MakeRequest(), &imported));
  EXPECT_EQ(imported, 0U);

  auto request = MakeRequest();
  request.symbol_id = 0;
  EXPECT_FALSE(importer.ImportToStore(request));

  request = MakeRequest();
  request.stock_code.clear();
  EXPECT_FALSE(importer.ImportToStore(request));

  request = MakeRequest();
  request.start_date = std::chrono::year{2026} / 2 / 1;
  EXPECT_FALSE(importer.ImportToStore(request));

  request = MakeRequest();
  request.start_date = std::chrono::year_month_day{};
  EXPECT_FALSE(importer.ImportToStore(request));
}
