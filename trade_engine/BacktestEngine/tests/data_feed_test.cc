#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "backtest/data_feed.h"
#include "trading_common/daily_bar_source.h"
#include "trading_common/fixed_point.h"

namespace {

using backtest::BarEvent;
using backtest::BinaryTickHeader;
using backtest::BinaryTickRecord;
using backtest::BinaryTickFeed;
using backtest::CsvBarFeed;
using backtest::CsvBarFeedOptions;
using backtest::CsvPriceFormat;
using backtest::DailyBarSourceAdapter;
using backtest::Event;
using backtest::EventPriority;
using backtest::SymbolCodeMap;
using backtest::TradeDateToCloseTsNs;
using backtest::TradeTickEvent;

class TempFile {
 public:
  explicit TempFile(std::string stem) {
    static std::atomic<std::uint64_t> counter{0};
    const auto unique = std::to_string(
                            std::chrono::steady_clock::now()
                                .time_since_epoch()
                                .count()) +
                        "_" + std::to_string(counter.fetch_add(1));
    path_ = std::filesystem::temp_directory_path() /
            (stem + "_" + unique + ".tmp");
  }

  ~TempFile() {
    std::error_code ec;
    std::filesystem::remove(path_, ec);
  }

  TempFile(const TempFile&) = delete;
  TempFile& operator=(const TempFile&) = delete;

  std::string Path() const { return path_.string(); }

  void Write(std::string_view content) const {
    std::ofstream out(path_, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out.is_open());
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    ASSERT_TRUE(out.good());
  }

 private:
  std::filesystem::path path_;
};

template <typename T>
void AppendRaw(std::string* out, const T& value) {
  out->append(reinterpret_cast<const char*>(&value), sizeof(T));
}

template <typename T>
const T& PayloadAs(const Event& event) {
  EXPECT_TRUE(std::holds_alternative<T>(event.payload));
  return std::get<T>(event.payload);
}

std::vector<Event> Drain(backtest::IDataFeed& feed) {
  std::vector<Event> events;
  Event event;
  while (feed.Next(&event)) {
    events.push_back(event);
  }
  return events;
}

std::chrono::year_month_day MakeDate(int year, unsigned month, unsigned day) {
  return std::chrono::year_month_day{std::chrono::year{year},
                                     std::chrono::month{month},
                                     std::chrono::day{day}};
}

trading::DailyBarRecord MakeDailyBar(std::string stock_code,
                                     std::chrono::year_month_day date,
                                     trading::Price open, trading::Price high,
                                     trading::Price low,
                                     trading::Price close,
                                     trading::Qty volume,
                                     trading::Price vwap) {
  trading::DailyBarRecord bar;
  bar.stock_code = std::move(stock_code);
  bar.trade_date = date;
  bar.open = open;
  bar.high = high;
  bar.low = low;
  bar.close = close;
  bar.volume = volume;
  bar.vwap = vwap;
  return bar;
}

// --- CsvBarFeed -------------------------------------------------------------

TEST(CsvBarFeedTest, ParsesHeaderRowsAndOptionalLimits) {
  TempFile file("csv_basic");
  file.Write(
      "symbol,ts_ns,open,high,low,close,volume,vwap,limit_up,limit_down\n"
      "1,1000000000,100000,105000,99000,103000,2000,102000,110000,90000\n"
      "2,2000000000,50000,52000,49000,51000,0,50500\n");

  CsvBarFeed feed(file.Path());
  Event event;
  EXPECT_FALSE(feed.Next(nullptr));

  ASSERT_TRUE(feed.Next(&event));
  EXPECT_EQ(event.ts_ns, 1'000'000'000ULL);
  EXPECT_EQ(event.priority, EventPriority::kMarketTick);
  EXPECT_EQ(event.seq, 0u);
  const BarEvent& bar0 = PayloadAs<BarEvent>(event);
  EXPECT_EQ(bar0.symbol, 1u);
  EXPECT_EQ(bar0.ts_ns, 1'000'000'000ULL);
  EXPECT_EQ(bar0.open, 100'000);
  EXPECT_EQ(bar0.high, 105'000);
  EXPECT_EQ(bar0.low, 99'000);
  EXPECT_EQ(bar0.close, 103'000);
  EXPECT_EQ(bar0.volume, 2'000);
  EXPECT_EQ(bar0.vwap, 102'000);
  EXPECT_EQ(bar0.limit_up, 110'000);
  EXPECT_EQ(bar0.limit_down, 90'000);

  ASSERT_TRUE(feed.Next(&event));
  EXPECT_EQ(event.ts_ns, 2'000'000'000ULL);
  const BarEvent& bar1 = PayloadAs<BarEvent>(event);
  EXPECT_EQ(bar1.symbol, 2u);
  EXPECT_EQ(bar1.volume, 0);
  EXPECT_EQ(bar1.vwap, 50'500);
  EXPECT_EQ(bar1.limit_up, 0);
  EXPECT_EQ(bar1.limit_down, 0);

  EXPECT_FALSE(feed.Next(&event));
  EXPECT_EQ(feed.SkippedLines(), 0u);
  EXPECT_TRUE(feed.LastError().empty());
}

TEST(CsvBarFeedTest, HandlesCrlfLfAndBlankLines) {
  TempFile file("csv_blank");
  file.Write(
      "\r\n"
      "symbol,ts_ns,open,high,low,close,volume,vwap\r\n"
      "   \t  \r\n"
      "1,1000,100000,110000,90000,105000,10,102000\n"
      "\n"
      " \r\n"
      "2,2000,100000,110000,90000,105000,10,102000\r\n");

  CsvBarFeed feed(file.Path());
  const std::vector<Event> events = Drain(feed);
  ASSERT_EQ(events.size(), 2u);
  EXPECT_EQ(events[0].ts_ns, 1000ULL);
  EXPECT_EQ(PayloadAs<BarEvent>(events[0]).symbol, 1u);
  EXPECT_EQ(events[1].ts_ns, 2000ULL);
  EXPECT_EQ(PayloadAs<BarEvent>(events[1]).symbol, 2u);
  EXPECT_EQ(feed.SkippedLines(), 0u);
  EXPECT_TRUE(feed.LastError().empty());
}

TEST(CsvBarFeedTest, SkipsMalformedRowsAndContinues) {
  TempFile file("csv_malformed");
  file.Write(
      "symbol,ts_ns,open,high,low,close,volume,vwap,limit_up,limit_down\n"
      "1,1000,100000,110000,90000,105000,10,102000\n"               // valid
      "1,2000,0,110000,90000,105000,10,102000\n"                    // open 0
      "1,3000,100000,80000,90000,105000,10,102000\n"                // high < low
      "1,4000,abc,110000,90000,105000,10,102000\n"                  // bad price
      "x,5000,100000,110000,90000,105000,10,102000\n"               // bad symbol
      "1,bad,100000,110000,90000,105000,10,102000\n"                // bad ts
      "1,7000,100000,110000,90000,105000,10\n"                      // 7 cols
      "1,8000,100000,110000,90000,105000,10,102000,\n"              // 9 cols
      "1,9000,100000,110000,90000,105000,-1,102000\n"               // neg volume
      "1,10000,100000,110000,90000,105000,10,-5\n"                  // neg vwap
      "1,11000,100000,110000,90000,105000,10,102000,110000\n"       // 9 cols
      "1,12000,100000,110000,90000,105000,10,102000,-1,90000\n"     // neg limit
      "1,13000,100000,110000,90000,105000,10,102000,110000,-1\n"    // neg limit
      "2,14000,100000,110000,90000,105000,10,102000\n");            // valid

  CsvBarFeed feed(file.Path());
  const std::vector<Event> events = Drain(feed);
  ASSERT_EQ(events.size(), 2u);
  EXPECT_EQ(PayloadAs<BarEvent>(events[0]).symbol, 1u);
  EXPECT_EQ(PayloadAs<BarEvent>(events[0]).ts_ns, 1000ULL);
  EXPECT_EQ(PayloadAs<BarEvent>(events[1]).symbol, 2u);
  EXPECT_EQ(PayloadAs<BarEvent>(events[1]).ts_ns, 14000ULL);
  EXPECT_EQ(feed.SkippedLines(), 12u);
  EXPECT_TRUE(feed.LastError().empty());
}

TEST(CsvBarFeedTest, RejectsInconsistentOhlcAndLimits) {
  TempFile file("csv_ohlc_consistency");
  file.Write(
      "symbol,ts_ns,open,high,low,close,volume,vwap,limit_up,limit_down\n"
      "1,1000,100000,105000,99000,103000,10,102000,110000,90000\n"  // valid
      "1,2000,105000,104000,99000,100000,10,102000\n"  // high < open
      "1,3000,100000,102000,99000,103000,10,102000\n"  // high < close
      "1,4000,100000,105000,101000,103000,10,102000\n"  // low > open
      "1,5000,110000,115000,105000,100000,10,102000\n"  // low > close
      "1,6000,100000,105000,99000,103000,10,102000,90000,110000\n"  // up<down
      "2,7000,100000,105000,99000,103000,10,102000,0,110000\n"  // valid (one 0)
      "2,8000,100000,105000,99000,103000,10,102000,90000,0\n");  // valid

  CsvBarFeed feed(file.Path());
  const std::vector<Event> events = Drain(feed);
  ASSERT_EQ(events.size(), 3u);
  EXPECT_EQ(PayloadAs<BarEvent>(events[0]).ts_ns, 1000ULL);
  EXPECT_EQ(PayloadAs<BarEvent>(events[1]).ts_ns, 7000ULL);
  EXPECT_EQ(PayloadAs<BarEvent>(events[2]).ts_ns, 8000ULL);
  EXPECT_EQ(feed.SkippedLines(), 5u);
  EXPECT_TRUE(feed.LastError().empty());
}

TEST(CsvBarFeedTest, ParsesDecimalYuanMode) {
  TempFile file("csv_decimal");
  file.Write(
      "symbol,ts_ns,open,high,low,close,volume,vwap,limit_up,limit_down\n"
      "1,1000,10.00,10.55,9.90,10.30,2000,10.20,11.00,9.00\n"
      "2,2000,0.001,0.002,0.001,0.0015,1,0.001\n"
      "1,3000,1.2.3,2.0,1.0,1.0,1,1.0\n"
      "1,4000,1e300,1e300,1.0,1.0,1,1.0\n"
      "1,5000,-1.5,2.0,1.0,1.0,1,1.0\n");

  CsvBarFeedOptions options;
  options.price_format = CsvPriceFormat::kDecimalYuan;
  CsvBarFeed feed(file.Path(), options);
  const std::vector<Event> events = Drain(feed);
  ASSERT_EQ(events.size(), 2u);

  const BarEvent& bar0 = PayloadAs<BarEvent>(events[0]);
  EXPECT_EQ(bar0.open, trading::ToFixedPrice(10.00));
  EXPECT_EQ(bar0.high, trading::ToFixedPrice(10.55));
  EXPECT_EQ(bar0.low, trading::ToFixedPrice(9.90));
  EXPECT_EQ(bar0.close, trading::ToFixedPrice(10.30));
  EXPECT_EQ(bar0.vwap, trading::ToFixedPrice(10.20));
  EXPECT_EQ(bar0.limit_up, trading::ToFixedPrice(11.00));
  EXPECT_EQ(bar0.limit_down, trading::ToFixedPrice(9.00));

  const BarEvent& bar1 = PayloadAs<BarEvent>(events[1]);
  EXPECT_EQ(bar1.open, 10);
  EXPECT_EQ(bar1.high, 20);
  EXPECT_EQ(bar1.low, 10);
  EXPECT_EQ(bar1.close, 15);
  EXPECT_EQ(bar1.vwap, 10);
  EXPECT_EQ(bar1.limit_up, 0);
  EXPECT_EQ(bar1.limit_down, 0);

  EXPECT_EQ(feed.SkippedLines(), 3u);
  EXPECT_TRUE(feed.LastError().empty());
}

TEST(CsvBarFeedTest, CanDisableHeaderSkip) {
  TempFile file("csv_no_header");
  file.Write("1,1000,100000,110000,90000,105000,10,102000\n");

  CsvBarFeedOptions options;
  options.skip_header = false;
  CsvBarFeed feed(file.Path(), options);
  const std::vector<Event> events = Drain(feed);
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(PayloadAs<BarEvent>(events[0]).symbol, 1u);
  EXPECT_EQ(feed.SkippedLines(), 0u);
}

TEST(CsvBarFeedTest, NonexistentFileReportsError) {
  TempFile file("csv_missing");
  CsvBarFeed feed(file.Path());
  EXPECT_FALSE(feed.LastError().empty());
  Event event;
  EXPECT_FALSE(feed.Next(&event));
  EXPECT_EQ(feed.SkippedLines(), 0u);

  feed.Reset();
  EXPECT_FALSE(feed.LastError().empty());
  EXPECT_FALSE(feed.Next(&event));
}

TEST(CsvBarFeedTest, ResetRewindsAndClearsCounters) {
  TempFile file("csv_reset");
  file.Write(
      "symbol,ts_ns,open,high,low,close,volume,vwap\n"
      "bad,row,here\n"
      "1,1000,100000,110000,90000,105000,10,102000\n"
      "2,2000,100000,110000,90000,105000,10,102000\n");

  CsvBarFeed feed(file.Path());
  const std::vector<Event> first = Drain(feed);
  ASSERT_EQ(first.size(), 2u);
  EXPECT_EQ(feed.SkippedLines(), 1u);

  feed.Reset();
  EXPECT_TRUE(feed.LastError().empty());
  EXPECT_EQ(feed.SkippedLines(), 0u);
  const std::vector<Event> second = Drain(feed);
  ASSERT_EQ(second.size(), 2u);
  EXPECT_EQ(second[0].ts_ns, first[0].ts_ns);
  EXPECT_EQ(second[1].ts_ns, first[1].ts_ns);
  EXPECT_EQ(PayloadAs<BarEvent>(second[1]).symbol, 2u);
  EXPECT_EQ(feed.SkippedLines(), 1u);
}

// --- BinaryTickFeed ---------------------------------------------------------

TEST(BinaryTickFeedTest, LayoutAndHeaderDefaults) {
  EXPECT_EQ(sizeof(BinaryTickRecord), 32u);
  EXPECT_EQ(sizeof(BinaryTickHeader), 16u);
  EXPECT_TRUE(std::is_trivially_copyable_v<BinaryTickRecord>);
  EXPECT_TRUE(std::is_standard_layout_v<BinaryTickRecord>);
  const BinaryTickHeader header;
  EXPECT_EQ(header.magic, backtest::kBinaryTickMagic);
  EXPECT_EQ(header.version, 1u);
  EXPECT_EQ(header.record_size, sizeof(BinaryTickRecord));
  EXPECT_EQ(header.reserved, 0u);
}

TEST(BinaryTickFeedTest, RoundTripWriteAndRead) {
  TempFile file("bin_roundtrip");
  std::vector<BinaryTickRecord> records(3);
  records[0].ts_ns = 1000;
  records[0].symbol = 7;
  records[0].side_code = backtest::kBinarySideUnknown;
  records[0].price = 100'000;
  records[0].qty = 500;

  records[1].ts_ns = 2000;
  records[1].symbol = 8;
  records[1].side_code = backtest::kBinarySideBuy;
  records[1].price = 101'000;
  records[1].qty = 300;

  records[2].ts_ns = 3000;
  records[2].symbol = 9;
  records[2].side_code = backtest::kBinarySideSell;
  records[2].price = 102'000;
  records[2].qty = 700;

  std::string error = "stale";
  ASSERT_TRUE(backtest::WriteBinaryTickFile(file.Path(), records, &error));
  EXPECT_TRUE(error.empty());

  BinaryTickFeed feed(file.Path());
  Event event;
  EXPECT_FALSE(feed.Next(nullptr));

  ASSERT_TRUE(feed.Next(&event));
  EXPECT_EQ(event.ts_ns, 1000ULL);
  EXPECT_EQ(event.priority, EventPriority::kMarketTick);
  EXPECT_EQ(event.seq, 0u);
  const TradeTickEvent& tick0 = PayloadAs<TradeTickEvent>(event);
  EXPECT_EQ(tick0.symbol, 7u);
  EXPECT_EQ(tick0.ts_ns, 1000ULL);
  EXPECT_EQ(tick0.price, 100'000);
  EXPECT_EQ(tick0.qty, 500);
  EXPECT_FALSE(tick0.aggressor_side.has_value());

  ASSERT_TRUE(feed.Next(&event));
  const TradeTickEvent& tick1 = PayloadAs<TradeTickEvent>(event);
  EXPECT_EQ(tick1.symbol, 8u);
  EXPECT_EQ(tick1.ts_ns, 2000ULL);
  EXPECT_EQ(tick1.price, 101'000);
  EXPECT_EQ(tick1.qty, 300);
  ASSERT_TRUE(tick1.aggressor_side.has_value());
  EXPECT_EQ(*tick1.aggressor_side, trading::Side::kBuy);

  ASSERT_TRUE(feed.Next(&event));
  const TradeTickEvent& tick2 = PayloadAs<TradeTickEvent>(event);
  EXPECT_EQ(tick2.symbol, 9u);
  EXPECT_EQ(tick2.ts_ns, 3000ULL);
  EXPECT_EQ(tick2.price, 102'000);
  EXPECT_EQ(tick2.qty, 700);
  ASSERT_TRUE(tick2.aggressor_side.has_value());
  EXPECT_EQ(*tick2.aggressor_side, trading::Side::kSell);

  EXPECT_FALSE(feed.Next(&event));
  EXPECT_EQ(feed.SkippedLines(), 0u);
  EXPECT_TRUE(feed.LastError().empty());
}

TEST(BinaryTickFeedTest, EmptyRecordFileIsCleanEof) {
  TempFile file("bin_empty");
  std::string error;
  ASSERT_TRUE(backtest::WriteBinaryTickFile(file.Path(), {}, &error));
  EXPECT_TRUE(error.empty());

  BinaryTickFeed feed(file.Path());
  Event event;
  EXPECT_FALSE(feed.Next(&event));
  EXPECT_EQ(feed.SkippedLines(), 0u);
  EXPECT_TRUE(feed.LastError().empty());
}

TEST(BinaryTickFeedTest, RejectsBadMagicVersionAndRecordSize) {
  BinaryTickRecord record;
  record.ts_ns = 1000;
  record.symbol = 1;
  record.price = 100'000;
  record.qty = 10;

  {
    TempFile file("bin_bad_magic");
    BinaryTickHeader header;
    header.magic = {'X', 'T', 'K', '1'};
    std::string raw;
    AppendRaw(&raw, header);
    AppendRaw(&raw, record);
    file.Write(raw);

    BinaryTickFeed feed(file.Path());
    EXPECT_FALSE(feed.LastError().empty());
    Event event;
    EXPECT_FALSE(feed.Next(&event));
  }
  {
    TempFile file("bin_bad_version");
    BinaryTickHeader header;
    header.version = 2;
    std::string raw;
    AppendRaw(&raw, header);
    AppendRaw(&raw, record);
    file.Write(raw);

    BinaryTickFeed feed(file.Path());
    EXPECT_FALSE(feed.LastError().empty());
    Event event;
    EXPECT_FALSE(feed.Next(&event));
  }
  {
    TempFile file("bin_bad_record_size");
    BinaryTickHeader header;
    header.record_size = sizeof(BinaryTickRecord) + 4;
    std::string raw;
    AppendRaw(&raw, header);
    file.Write(raw);

    BinaryTickFeed feed(file.Path());
    EXPECT_FALSE(feed.LastError().empty());
    Event event;
    EXPECT_FALSE(feed.Next(&event));
  }
}

TEST(BinaryTickFeedTest, TruncatedHeaderIsFatalError) {
  TempFile file("bin_trunc_header");
  file.Write("BTK");

  BinaryTickFeed feed(file.Path());
  EXPECT_FALSE(feed.LastError().empty());
  Event event;
  EXPECT_FALSE(feed.Next(&event));
}

TEST(BinaryTickFeedTest, TruncatedRecordIsReportedAsError) {
  TempFile file("bin_trunc_record");
  BinaryTickHeader header;
  BinaryTickRecord record;
  record.ts_ns = 1000;
  record.symbol = 1;
  record.side_code = backtest::kBinarySideBuy;
  record.price = 100'000;
  record.qty = 10;

  std::string raw;
  AppendRaw(&raw, header);
  AppendRaw(&raw, record);
  raw.append(10, '\0');
  file.Write(raw);

  BinaryTickFeed feed(file.Path());
  Event event;
  ASSERT_TRUE(feed.Next(&event));
  EXPECT_EQ(event.ts_ns, 1000ULL);
  EXPECT_FALSE(feed.Next(&event));
  EXPECT_FALSE(feed.LastError().empty());
  EXPECT_EQ(feed.SkippedLines(), 0u);
}

TEST(BinaryTickFeedTest, SkipsInvalidRecords) {
  TempFile file("bin_invalid");
  std::vector<BinaryTickRecord> records;

  auto make = [](std::uint64_t ts, std::uint8_t side, std::int64_t price,
                 std::int64_t qty) {
    BinaryTickRecord record;
    record.ts_ns = ts;
    record.symbol = 3;
    record.side_code = side;
    record.price = price;
    record.qty = qty;
    return record;
  };

  records.push_back(make(100, backtest::kBinarySideBuy, 100'000, 10));
  records.push_back(make(200, backtest::kBinarySideBuy, 0, 10));
  records.push_back(make(300, backtest::kBinarySideBuy, -1, 10));
  records.push_back(make(400, backtest::kBinarySideBuy, 100'000, 0));
  records.push_back(make(500, backtest::kBinarySideBuy, 100'000, -5));
  records.push_back(make(600, 3, 100'000, 10));
  records.push_back(make(700, 255, 100'000, 10));
  records.push_back(make(800, backtest::kBinarySideSell, 101'000, 20));

  std::string error;
  ASSERT_TRUE(backtest::WriteBinaryTickFile(file.Path(), records, &error));

  BinaryTickFeed feed(file.Path());
  const std::vector<Event> events = Drain(feed);
  ASSERT_EQ(events.size(), 2u);
  EXPECT_EQ(events[0].ts_ns, 100ULL);
  EXPECT_EQ(events[1].ts_ns, 800ULL);
  const TradeTickEvent& last = PayloadAs<TradeTickEvent>(events[1]);
  ASSERT_TRUE(last.aggressor_side.has_value());
  EXPECT_EQ(*last.aggressor_side, trading::Side::kSell);
  EXPECT_EQ(feed.SkippedLines(), 6u);
  EXPECT_TRUE(feed.LastError().empty());
}

TEST(BinaryTickFeedTest, ResetRewinds) {
  TempFile file("bin_reset");
  std::vector<BinaryTickRecord> records(2);
  records[0].ts_ns = 100;
  records[0].symbol = 1;
  records[0].side_code = backtest::kBinarySideBuy;
  records[0].price = 100'000;
  records[0].qty = 10;
  records[1].ts_ns = 200;
  records[1].symbol = 1;
  records[1].side_code = backtest::kBinarySideSell;
  records[1].price = 101'000;
  records[1].qty = 20;
  std::string error;
  ASSERT_TRUE(backtest::WriteBinaryTickFile(file.Path(), records, &error));

  BinaryTickFeed feed(file.Path());
  const std::vector<Event> first = Drain(feed);
  ASSERT_EQ(first.size(), 2u);
  EXPECT_FALSE(feed.Next(nullptr));

  feed.Reset();
  EXPECT_TRUE(feed.LastError().empty());
  EXPECT_EQ(feed.SkippedLines(), 0u);
  const std::vector<Event> second = Drain(feed);
  ASSERT_EQ(second.size(), 2u);
  EXPECT_EQ(second[0].ts_ns, 100ULL);
  EXPECT_EQ(second[1].ts_ns, 200ULL);
  EXPECT_TRUE(feed.LastError().empty());
}

TEST(BinaryTickFeedTest, NonexistentFileReportsError) {
  TempFile file("bin_missing");
  BinaryTickFeed feed(file.Path());
  EXPECT_FALSE(feed.LastError().empty());
  Event event;
  EXPECT_FALSE(feed.Next(&event));

  feed.Reset();
  EXPECT_FALSE(feed.LastError().empty());
  EXPECT_FALSE(feed.Next(&event));
}

TEST(BinaryTickFeedTest, WriterReportsOpenFailure) {
  const std::filesystem::path bad_path =
      std::filesystem::temp_directory_path() /
      "backtest_nonexistent_dir_for_write_test" / "ticks.bin";
  std::string error;
  EXPECT_FALSE(backtest::WriteBinaryTickFile(
      bad_path.string(), std::vector<BinaryTickRecord>{}, &error));
  EXPECT_FALSE(error.empty());
}

// --- SymbolCodeMap ----------------------------------------------------------

TEST(SymbolCodeMapTest, BidirectionalLookup) {
  SymbolCodeMap map;
  EXPECT_TRUE(map.Register("600000", 1));
  EXPECT_TRUE(map.Register("000001", 2));

  const auto id = map.FindSymbolId("600000");
  ASSERT_TRUE(id.has_value());
  EXPECT_EQ(*id, 1u);

  const auto code = map.FindStockCode(1);
  ASSERT_TRUE(code.has_value());
  EXPECT_EQ(*code, "600000");

  const auto id2 = map.FindSymbolId("000001");
  ASSERT_TRUE(id2.has_value());
  EXPECT_EQ(*id2, 2u);
  const auto code2 = map.FindStockCode(2);
  ASSERT_TRUE(code2.has_value());
  EXPECT_EQ(*code2, "000001");

  EXPECT_FALSE(map.FindSymbolId("999999").has_value());
  EXPECT_FALSE(map.FindStockCode(99).has_value());
}

TEST(SymbolCodeMapTest, RejectsInvalidAndDuplicateRegistrations) {
  SymbolCodeMap map;
  EXPECT_FALSE(map.Register("", 1));
  EXPECT_FALSE(map.FindSymbolId("").has_value());

  EXPECT_TRUE(map.Register("600000", 1));
  EXPECT_FALSE(map.Register("600000", 2));
  EXPECT_FALSE(map.Register("600001", 1));

  ASSERT_TRUE(map.FindSymbolId("600000").has_value());
  EXPECT_EQ(*map.FindSymbolId("600000"), 1u);
  ASSERT_TRUE(map.FindStockCode(1).has_value());
  EXPECT_EQ(*map.FindStockCode(1), "600000");
  EXPECT_FALSE(map.FindSymbolId("600001").has_value());
  EXPECT_FALSE(map.FindStockCode(2).has_value());
}

// --- TradeDateToCloseTsNs ---------------------------------------------------

TEST(TradeDateToCloseTsNsTest, ValidDateUsesDefaultCloseOffset) {
  const auto date = MakeDate(2024, 1, 2);
  EXPECT_EQ(backtest::kDefaultCloseTimeOfDayNs, 54'000'000'000'000ULL);

  const std::chrono::sys_days sys_days{date};
  const std::uint64_t expected =
      static_cast<std::uint64_t>(sys_days.time_since_epoch().count()) *
          86'400ULL * 1'000'000'000ULL +
      backtest::kDefaultCloseTimeOfDayNs;

  const auto ts = TradeDateToCloseTsNs(date);
  ASSERT_TRUE(ts.has_value());
  EXPECT_EQ(*ts, expected);
}

TEST(TradeDateToCloseTsNsTest, SupportsCustomOffsetAndEpoch) {
  const auto epoch = MakeDate(1970, 1, 1);
  const auto start = TradeDateToCloseTsNs(epoch, 0);
  ASSERT_TRUE(start.has_value());
  EXPECT_EQ(*start, 0ULL);

  const auto custom = TradeDateToCloseTsNs(epoch, 3'600'000'000'000ULL);
  ASSERT_TRUE(custom.has_value());
  EXPECT_EQ(*custom, 3'600'000'000'000ULL);

  const auto date = MakeDate(2024, 1, 3);
  const auto a = TradeDateToCloseTsNs(date, 0);
  const auto b = TradeDateToCloseTsNs(date);
  ASSERT_TRUE(a.has_value());
  ASSERT_TRUE(b.has_value());
  EXPECT_EQ(*b - *a, backtest::kDefaultCloseTimeOfDayNs);
}

TEST(TradeDateToCloseTsNsTest, RejectsInvalidPre1970AndOverflow) {
  const auto invalid_date = MakeDate(2024, 2, 30);
  EXPECT_FALSE(invalid_date.ok());
  EXPECT_FALSE(TradeDateToCloseTsNs(invalid_date).has_value());

  EXPECT_FALSE(TradeDateToCloseTsNs(MakeDate(1969, 12, 31)).has_value());
  EXPECT_FALSE(TradeDateToCloseTsNs(MakeDate(1969, 12, 31), 0).has_value());
  EXPECT_FALSE(
      TradeDateToCloseTsNs(MakeDate(1970, 1, 1), 86'400ULL * 1'000'000'000ULL)
          .has_value());
  EXPECT_FALSE(TradeDateToCloseTsNs(MakeDate(9999, 12, 31)).has_value());
}

// --- DailyBarSourceAdapter --------------------------------------------------

class MockDailyBarSource : public trading::IDailyBarSource {
 public:
  std::vector<trading::DailyBarRecord> bars;
  bool result{true};
  bool throw_error{false};
  int calls{0};
  std::string last_stock_code;
  std::chrono::year_month_day last_start{};
  std::chrono::year_month_day last_end{};

  bool LoadDailyBars(std::string_view stock_code,
                     std::chrono::year_month_day start_date,
                     std::chrono::year_month_day end_date,
                     std::vector<trading::DailyBarRecord>* out) override {
    ++calls;
    last_stock_code = std::string(stock_code);
    last_start = start_date;
    last_end = end_date;
    if (throw_error) {
      throw std::runtime_error("mock failure");
    }
    if (!result) {
      return false;
    }
    *out = bars;
    return true;
  }
};

TEST(DailyBarSourceAdapterTest, ConvertsMockBarsExactly) {
  SymbolCodeMap map;
  ASSERT_TRUE(map.Register("600000", 42));
  MockDailyBarSource source;
  const auto date1 = MakeDate(2024, 1, 2);
  const auto date2 = MakeDate(2024, 1, 3);
  source.bars.push_back(MakeDailyBar("600000", date1, 100'000, 110'000, 99'000,
                                     105'000, 12'345, 102'000));
  source.bars.push_back(MakeDailyBar("600000", date2, 105'000, 108'000, 101'000,
                                     103'000, 6'789, 104'000));

  const auto start = MakeDate(2024, 1, 1);
  const auto end = MakeDate(2024, 1, 5);
  DailyBarSourceAdapter feed(source, map, "600000", start, end);

  EXPECT_FALSE(feed.Next(nullptr));
  EXPECT_EQ(source.calls, 0);

  Event event;
  ASSERT_TRUE(feed.Next(&event));
  EXPECT_EQ(source.calls, 1);
  EXPECT_EQ(source.last_stock_code, "600000");
  EXPECT_EQ(source.last_start, start);
  EXPECT_EQ(source.last_end, end);

  const auto expected_ts1 = TradeDateToCloseTsNs(date1);
  ASSERT_TRUE(expected_ts1.has_value());
  EXPECT_EQ(event.ts_ns, *expected_ts1);
  EXPECT_EQ(event.priority, EventPriority::kMarketTick);
  EXPECT_EQ(event.seq, 0u);
  const BarEvent& bar1 = PayloadAs<BarEvent>(event);
  EXPECT_EQ(bar1.symbol, 42u);
  EXPECT_EQ(bar1.ts_ns, *expected_ts1);
  EXPECT_EQ(bar1.open, 100'000);
  EXPECT_EQ(bar1.high, 110'000);
  EXPECT_EQ(bar1.low, 99'000);
  EXPECT_EQ(bar1.close, 105'000);
  EXPECT_EQ(bar1.volume, 12'345);
  EXPECT_EQ(bar1.vwap, 102'000);
  EXPECT_EQ(bar1.limit_up, 0);
  EXPECT_EQ(bar1.limit_down, 0);

  ASSERT_TRUE(feed.Next(&event));
  EXPECT_EQ(source.calls, 1);
  const auto expected_ts2 = TradeDateToCloseTsNs(date2);
  ASSERT_TRUE(expected_ts2.has_value());
  EXPECT_EQ(event.ts_ns, *expected_ts2);
  const BarEvent& bar2 = PayloadAs<BarEvent>(event);
  EXPECT_EQ(bar2.symbol, 42u);
  EXPECT_EQ(bar2.open, 105'000);
  EXPECT_EQ(bar2.high, 108'000);
  EXPECT_EQ(bar2.low, 101'000);
  EXPECT_EQ(bar2.close, 103'000);
  EXPECT_EQ(bar2.volume, 6'789);
  EXPECT_EQ(bar2.vwap, 104'000);
  EXPECT_EQ(bar2.limit_up, 0);
  EXPECT_EQ(bar2.limit_down, 0);

  EXPECT_FALSE(feed.Next(&event));
  EXPECT_EQ(source.calls, 1);
  EXPECT_EQ(feed.SkippedLines(), 0u);
  EXPECT_TRUE(feed.LastError().empty());
}

TEST(DailyBarSourceAdapterTest, UnmappedStockCodeFailsCleanly) {
  SymbolCodeMap map;
  ASSERT_TRUE(map.Register("000001", 1));
  MockDailyBarSource source;
  source.bars.push_back(MakeDailyBar("600000", MakeDate(2024, 1, 2), 100'000,
                                     110'000, 90'000, 105'000, 10, 102'000));

  DailyBarSourceAdapter feed(source, map, "600000", MakeDate(2024, 1, 1),
                             MakeDate(2024, 1, 5));
  Event event;
  EXPECT_FALSE(feed.Next(&event));
  EXPECT_FALSE(feed.LastError().empty());
  EXPECT_EQ(source.calls, 0);
  EXPECT_FALSE(feed.Next(&event));
}

TEST(DailyBarSourceAdapterTest, SourceFailureSetsErrorAndResetRetries) {
  SymbolCodeMap map;
  ASSERT_TRUE(map.Register("600000", 42));
  MockDailyBarSource source;
  source.result = false;
  source.bars.push_back(MakeDailyBar("600000", MakeDate(2024, 1, 2), 100'000,
                                     110'000, 90'000, 105'000, 10, 102'000));

  DailyBarSourceAdapter feed(source, map, "600000", MakeDate(2024, 1, 1),
                             MakeDate(2024, 1, 5));
  Event event;
  EXPECT_FALSE(feed.Next(&event));
  EXPECT_FALSE(feed.LastError().empty());
  EXPECT_EQ(source.calls, 1);
  EXPECT_FALSE(feed.Next(&event));
  EXPECT_EQ(source.calls, 1);

  source.result = true;
  feed.Reset();
  EXPECT_TRUE(feed.LastError().empty());
  ASSERT_TRUE(feed.Next(&event));
  EXPECT_EQ(source.calls, 2);
  EXPECT_EQ(PayloadAs<BarEvent>(event).symbol, 42u);
}

TEST(DailyBarSourceAdapterTest, SourceExceptionSetsError) {
  SymbolCodeMap map;
  ASSERT_TRUE(map.Register("600000", 42));
  MockDailyBarSource source;
  source.throw_error = true;

  DailyBarSourceAdapter feed(source, map, "600000", MakeDate(2024, 1, 1),
                             MakeDate(2024, 1, 5));
  Event event;
  EXPECT_FALSE(feed.Next(&event));
  EXPECT_FALSE(feed.LastError().empty());
}

TEST(DailyBarSourceAdapterTest, SkipsInvalidBars) {
  SymbolCodeMap map;
  ASSERT_TRUE(map.Register("600000", 42));
  MockDailyBarSource source;
  const auto valid_date = MakeDate(2024, 1, 2);
  source.bars.push_back(
      MakeDailyBar("600000", valid_date, 100'000, 110'000, 90'000, 105'000, 10,
                   102'000));  // valid
  source.bars.push_back(
      MakeDailyBar("600000", valid_date, 0, 110'000, 90'000, 105'000, 10,
                   102'000));  // open <= 0
  source.bars.push_back(
      MakeDailyBar("600000", valid_date, 100'000, 80'000, 90'000, 105'000, 10,
                   102'000));  // high < low
  source.bars.push_back(
      MakeDailyBar("600000", valid_date, 100'000, 110'000, 90'000, 105'000, -1,
                   102'000));  // negative volume
  source.bars.push_back(
      MakeDailyBar("600000", valid_date, 100'000, 110'000, 90'000, 105'000, 10,
                   -5));  // negative vwap
  source.bars.push_back(MakeDailyBar("600000", MakeDate(2024, 2, 30), 100'000,
                                     110'000, 90'000, 105'000, 10,
                                     102'000));  // invalid date
  const auto valid_date2 = MakeDate(2024, 1, 3);
  source.bars.push_back(
      MakeDailyBar("600000", valid_date2, 101'000, 112'000, 91'000, 106'000, 20,
                   103'000));  // valid

  DailyBarSourceAdapter feed(source, map, "600000", MakeDate(2024, 1, 1),
                             MakeDate(2024, 1, 5));
  const std::vector<Event> events = Drain(feed);
  ASSERT_EQ(events.size(), 2u);
  EXPECT_EQ(events[0].ts_ns, TradeDateToCloseTsNs(valid_date).value());
  EXPECT_EQ(events[1].ts_ns, TradeDateToCloseTsNs(valid_date2).value());
  EXPECT_EQ(PayloadAs<BarEvent>(events[1]).close, 106'000);
  EXPECT_EQ(feed.SkippedLines(), 5u);
  EXPECT_TRUE(feed.LastError().empty());
}

TEST(DailyBarSourceAdapterTest, RejectsInconsistentOhlc) {
  SymbolCodeMap map;
  ASSERT_TRUE(map.Register("600000", 42));
  MockDailyBarSource source;
  const auto date = MakeDate(2024, 1, 2);
  source.bars.push_back(MakeDailyBar("600000", date, 100'000, 105'000, 99'000,
                                     103'000, 10, 102'000));  // valid
  source.bars.push_back(MakeDailyBar("600000", date, 106'000, 105'000, 99'000,
                                     103'000, 10, 102'000));  // high < open
  source.bars.push_back(MakeDailyBar("600000", date, 100'000, 105'000, 104'000,
                                     103'000, 10, 102'000));  // low > close

  DailyBarSourceAdapter feed(source, map, "600000", MakeDate(2024, 1, 1),
                             MakeDate(2024, 1, 5));
  const std::vector<Event> events = Drain(feed);
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(PayloadAs<BarEvent>(events[0]).high, 105'000);
  EXPECT_EQ(feed.SkippedLines(), 2u);
  EXPECT_TRUE(feed.LastError().empty());
}

TEST(DailyBarSourceAdapterTest, ResetReloadsAndRewinds) {
  SymbolCodeMap map;
  ASSERT_TRUE(map.Register("600000", 42));
  MockDailyBarSource source;
  const auto date1 = MakeDate(2024, 1, 2);
  const auto date2 = MakeDate(2024, 1, 3);
  source.bars.push_back(
      MakeDailyBar("600000", date1, 100'000, 110'000, 90'000, 105'000, 10,
                   102'000));
  source.bars.push_back(
      MakeDailyBar("600000", date1, 100'000, 80'000, 90'000, 105'000, 10,
                   102'000));  // invalid
  source.bars.push_back(
      MakeDailyBar("600000", date2, 101'000, 111'000, 91'000, 106'000, 20,
                   103'000));

  DailyBarSourceAdapter feed(source, map, "600000", MakeDate(2024, 1, 1),
                             MakeDate(2024, 1, 5));
  const std::vector<Event> first = Drain(feed);
  ASSERT_EQ(first.size(), 2u);
  EXPECT_EQ(feed.SkippedLines(), 1u);

  feed.Reset();
  EXPECT_TRUE(feed.LastError().empty());
  EXPECT_EQ(feed.SkippedLines(), 0u);
  const std::vector<Event> second = Drain(feed);
  ASSERT_EQ(second.size(), 2u);
  EXPECT_EQ(second[0].ts_ns, first[0].ts_ns);
  EXPECT_EQ(second[1].ts_ns, first[1].ts_ns);
  EXPECT_EQ(PayloadAs<BarEvent>(second[1]).close, 106'000);
  EXPECT_EQ(feed.SkippedLines(), 1u);
}

TEST(DailyBarSourceAdapterTest, EmptySourceIsCleanEofAndCustomOffsetWorks) {
  SymbolCodeMap map;
  ASSERT_TRUE(map.Register("600000", 42));
  MockDailyBarSource source;

  DailyBarSourceAdapter empty_feed(source, map, "600000",
                                   MakeDate(2024, 1, 1),
                                   MakeDate(2024, 1, 5));
  Event event;
  EXPECT_FALSE(empty_feed.Next(&event));
  EXPECT_TRUE(empty_feed.LastError().empty());
  EXPECT_EQ(empty_feed.SkippedLines(), 0u);

  const auto date = MakeDate(2024, 1, 2);
  source.bars.push_back(MakeDailyBar("600000", date, 100'000, 110'000, 90'000,
                                     105'000, 10, 102'000));
  DailyBarSourceAdapter custom_feed(source, map, "600000",
                                    MakeDate(2024, 1, 1),
                                    MakeDate(2024, 1, 5), 0);
  ASSERT_TRUE(custom_feed.Next(&event));
  EXPECT_EQ(event.ts_ns, TradeDateToCloseTsNs(date, 0).value());
}

}  // namespace
