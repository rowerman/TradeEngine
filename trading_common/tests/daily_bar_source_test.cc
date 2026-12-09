#include <chrono>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "trading_common/daily_bar_source.h"

namespace {

class MemoryDailyBarSource final : public trading::IDailyBarSource {
 public:
  bool LoadDailyBars(
      std::string_view stock_code,
      std::chrono::year_month_day start_date,
      std::chrono::year_month_day end_date,
      std::vector<trading::DailyBarRecord>* bars) override {
    received_code = std::string(stock_code);
    received_start = start_date;
    received_end = end_date;
    *bars = records;
    return true;
  }

  std::string received_code;
  std::chrono::year_month_day received_start{};
  std::chrono::year_month_day received_end{};
  std::vector<trading::DailyBarRecord> records;
};

}  // namespace

TEST(DailyBarSourceTest, ExposesStableDefaultRecord) {
  const trading::DailyBarRecord bar;
  EXPECT_TRUE(bar.stock_code.empty());
  EXPECT_FALSE(bar.trade_date.ok());
  EXPECT_EQ(bar.open, 0);
  EXPECT_EQ(bar.high, 0);
  EXPECT_EQ(bar.low, 0);
  EXPECT_EQ(bar.close, 0);
  EXPECT_EQ(bar.volume, 0);
  EXPECT_EQ(bar.vwap, 0);
}

TEST(DailyBarSourceTest, DispatchesInclusiveDateQuery) {
  MemoryDailyBarSource source;
  source.records = {
      {
          .stock_code = "SH600000",
          .trade_date = std::chrono::year{2026} / 1 / 5,
          .open = 100'000,
          .high = 101'000,
          .low = 99'000,
          .close = 100'500,
          .volume = 1'000,
          .vwap = 100'200,
      },
  };
  trading::IDailyBarSource& port = source;
  std::vector<trading::DailyBarRecord> bars;

  ASSERT_TRUE(port.LoadDailyBars(
      "SH600000", std::chrono::year{2026} / 1 / 1,
      std::chrono::year{2026} / 1 / 31, &bars));
  EXPECT_EQ(source.received_code, "SH600000");
  EXPECT_EQ(source.received_start, std::chrono::year{2026} / 1 / 1);
  EXPECT_EQ(source.received_end, std::chrono::year{2026} / 1 / 31);
  ASSERT_EQ(bars.size(), 1U);
  EXPECT_EQ(bars.front().trade_date, std::chrono::year{2026} / 1 / 5);
  EXPECT_EQ(bars.front().close, 100'500);
}
