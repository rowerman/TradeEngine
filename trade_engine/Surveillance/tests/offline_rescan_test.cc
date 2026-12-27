#include <gtest/gtest.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <system_error>
#include <unistd.h>
#include <vector>

#include "surveillance/audit_log.h"
#include "surveillance/config.h"
#include "surveillance/event_log.h"
#include "surveillance/surveillance_pipeline.h"
#include "surveillance/types.h"

namespace {

namespace fs = std::filesystem;
namespace elf = surveillance::event_log_format;

using surveillance::AlertDispatcherConfig;
using surveillance::AlertEvent;
using surveillance::AuditLogOptions;
using surveillance::AuditLogWriter;
using surveillance::EventLogReader;
using surveillance::EventLogWriter;
using surveillance::ISurveillanceSink;
using surveillance::ReadAuditLog;
using surveillance::RuleKind;
using surveillance::Severity;
using surveillance::SurveillanceConfigSnapshot;
using surveillance::SurveillanceEvent;
using surveillance::SurveillanceEventKind;
using surveillance::SurveillancePipeline;
using surveillance::VerifyAuditLog;
using surveillance::VerifyResult;
using surveillance::VerifyStatus;
using trading::AccountId;
using trading::OrderId;
using trading::Price;
using trading::Qty;
using trading::Side;
using trading::SymbolId;

constexpr std::uint64_t kBaseTs = 1'000'000'000ULL;
constexpr std::uint64_t kMs = 1'000'000ULL;

class RecordingSink final : public ISurveillanceSink {
 public:
  void OnAlert(const AlertEvent& alert) override { alerts.push_back(alert); }
  std::vector<AlertEvent> alerts;
};

std::vector<std::uint8_t> ReadFileBytes(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(in),
                                   std::istreambuf_iterator<char>());
}

void WriteFileBytes(const fs::path& path,
                    const std::vector<std::uint8_t>& data) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char*>(data.data()),
            static_cast<std::streamsize>(data.size()));
  ASSERT_TRUE(out.good());
}

SurveillanceEvent MakeFullEvent(SurveillanceEventKind kind, std::uint64_t i) {
  SurveillanceEvent event{};
  event.event_ts_ns = 0x0102030405060708ULL + i;
  event.seq_no = 100 + i;
  event.seq_end =
      kind == SurveillanceEventKind::kGap ? 200 + i : 100 + i;
  event.event_kind = kind;
  event.side = (i % 2 == 0) ? Side::kBuy : Side::kSell;
  event.order_type = static_cast<trading::OrderType>(i % 4);
  event.session_phase = static_cast<trading::SessionPhase>(i % 6);
  event.symbol_id = static_cast<SymbolId>(7 + i);
  event.account_id = 1000 + i;
  event.counterparty_id = 2000 + i;
  event.order_id = 3000 + i;
  event.trade_id = 4000 + i;
  event.price = (i % 2 == 0) ? -1000 - static_cast<Price>(i)
                             : 1000 + static_cast<Price>(i);
  event.qty = 50 + static_cast<Qty>(i);
  event.reference_price = 9000 + static_cast<Price>(i);
  return event;
}

SurveillanceEvent MakeExtremeEvent() {
  SurveillanceEvent event{};
  event.event_ts_ns = std::numeric_limits<std::uint64_t>::max();
  event.seq_no = std::numeric_limits<std::uint64_t>::max();
  event.seq_end = std::numeric_limits<std::uint64_t>::max() - 1;
  event.event_kind = SurveillanceEventKind::kGap;
  event.side = Side::kSell;
  event.order_type = trading::OrderType::kFOK;
  event.session_phase = trading::SessionPhase::kClosed;
  event.symbol_id = std::numeric_limits<std::uint32_t>::max();
  event.account_id = 0x1122334455667788ULL;
  event.counterparty_id = 0x8877665544332211ULL;
  event.order_id = 0xFEDCBA9876543210ULL;
  event.trade_id = 0x0123456789ABCDEFULL;
  event.price = std::numeric_limits<std::int64_t>::min();
  event.qty = std::numeric_limits<std::int64_t>::max();
  event.reference_price = -123456789;
  return event;
}

void ExpectEventEq(const SurveillanceEvent& actual,
                   const SurveillanceEvent& expected) {
  EXPECT_EQ(actual.event_ts_ns, expected.event_ts_ns);
  EXPECT_EQ(actual.seq_no, expected.seq_no);
  EXPECT_EQ(actual.seq_end, expected.seq_end);
  EXPECT_EQ(actual.event_kind, expected.event_kind);
  EXPECT_EQ(actual.side, expected.side);
  EXPECT_EQ(actual.order_type, expected.order_type);
  EXPECT_EQ(actual.session_phase, expected.session_phase);
  EXPECT_EQ(actual.symbol_id, expected.symbol_id);
  EXPECT_EQ(actual.account_id, expected.account_id);
  EXPECT_EQ(actual.counterparty_id, expected.counterparty_id);
  EXPECT_EQ(actual.order_id, expected.order_id);
  EXPECT_EQ(actual.trade_id, expected.trade_id);
  EXPECT_EQ(actual.price, expected.price);
  EXPECT_EQ(actual.qty, expected.qty);
  EXPECT_EQ(actual.reference_price, expected.reference_price);
}

void ExpectAlertEq(const AlertEvent& actual, const AlertEvent& expected) {
  EXPECT_EQ(actual.alert_id, expected.alert_id);
  EXPECT_EQ(actual.ts_ns, expected.ts_ns);
  EXPECT_EQ(actual.rule, expected.rule);
  EXPECT_EQ(actual.severity, expected.severity);
  EXPECT_EQ(actual.account_id, expected.account_id);
  EXPECT_EQ(actual.counterparty_id, expected.counterparty_id);
  EXPECT_EQ(actual.symbol_id, expected.symbol_id);
  EXPECT_EQ(actual.evidence_seq_start, expected.evidence_seq_start);
  EXPECT_EQ(actual.evidence_seq_end, expected.evidence_seq_end);
  EXPECT_EQ(actual.suppressed_count, expected.suppressed_count);
  EXPECT_EQ(std::bit_cast<std::uint64_t>(actual.score),
            std::bit_cast<std::uint64_t>(expected.score));
  EXPECT_EQ(std::memcmp(actual.summary, expected.summary,
                        sizeof(actual.summary)),
            0);
}

struct EventStreamBuilder {
  std::vector<SurveillanceEvent> events;
  std::uint64_t next_seq{1};

  void Push(SurveillanceEvent event) {
    event.seq_no = next_seq++;
    events.push_back(event);
  }

  void BookTop(SymbolId symbol, Side side, Price price, Qty qty,
               std::uint64_t ts) {
    SurveillanceEvent event{};
    event.event_kind = SurveillanceEventKind::kBookTop;
    event.symbol_id = symbol;
    event.side = side;
    event.price = price;
    event.qty = qty;
    event.event_ts_ns = ts;
    Push(event);
  }

  void Order(SurveillanceEventKind kind, AccountId account, SymbolId symbol,
             Side side, OrderId order_id, Price price, Qty qty,
             std::uint64_t ts) {
    SurveillanceEvent event{};
    event.event_kind = kind;
    event.account_id = account;
    event.symbol_id = symbol;
    event.side = side;
    event.order_id = order_id;
    event.price = price;
    event.qty = qty;
    event.event_ts_ns = ts;
    Push(event);
  }

  void Trade(AccountId aggressor, AccountId maker, SymbolId symbol, Side side,
             Price price, Qty qty, std::uint64_t ts) {
    SurveillanceEvent event{};
    event.event_kind = SurveillanceEventKind::kTrade;
    event.account_id = aggressor;
    event.counterparty_id = maker;
    event.symbol_id = symbol;
    event.side = side;
    event.price = price;
    event.qty = qty;
    event.event_ts_ns = ts;
    Push(event);
  }

  void AddSpoofingScript(std::uint64_t base_ts, AccountId spoofer = 42,
                         AccountId counterparty = 99,
                         bool invert_second_trade = false) {
    constexpr SymbolId kSymbol = 1;
    BookTop(kSymbol, Side::kBuy, 10000, 100, base_ts);
    BookTop(kSymbol, Side::kSell, 10001, 100, base_ts);

    // Episode 1.
    Order(SurveillanceEventKind::kOrderNew, spoofer, kSymbol, Side::kBuy,
          /*order_id=*/1001, 10000, 2000, base_ts + 100 * kMs);
    BookTop(kSymbol, Side::kBuy, 10050, 100, base_ts + 150 * kMs);
    Trade(spoofer, counterparty, kSymbol, Side::kSell, 10000, 500,
          base_ts + 200 * kMs);
    Order(SurveillanceEventKind::kOrderCancel, spoofer, kSymbol, Side::kBuy,
          /*order_id=*/1001, 10000, 0, base_ts + 300 * kMs);

    // Episode 2 repeats within repeat_window_ns to trigger the alert.
    BookTop(kSymbol, Side::kBuy, 10000, 100, base_ts + 900 * kMs);
    Order(SurveillanceEventKind::kOrderNew, spoofer, kSymbol, Side::kBuy,
          /*order_id=*/1002, 10000, 2500, base_ts + 1000 * kMs);
    BookTop(kSymbol, Side::kBuy, 10080, 100, base_ts + 1050 * kMs);
    if (invert_second_trade) {
      Trade(counterparty, spoofer, kSymbol, Side::kBuy, 10000, 600,
            base_ts + 1200 * kMs);
    } else {
      Trade(spoofer, counterparty, kSymbol, Side::kSell, 10000, 600,
            base_ts + 1200 * kMs);
    }
    Order(SurveillanceEventKind::kOrderCancel, spoofer, kSymbol, Side::kBuy,
          /*order_id=*/1002, 10000, 0, base_ts + 1300 * kMs);
  }

  void AddWashScript(SymbolId symbol, std::uint64_t base_ts) {
    constexpr AccountId kA = 200;
    constexpr AccountId kB = 100;
    for (int i = 0; i < 4; ++i) {
      const AccountId aggressor = (i % 2 == 0) ? kA : kB;
      const AccountId maker = (i % 2 == 0) ? kB : kA;
      Trade(aggressor, maker, symbol, Side::kBuy, 100, 50,
            base_ts + static_cast<std::uint64_t>(i) * 10 * kMs);
    }
  }

  void AddCancelRatioScript(AccountId account, SymbolId symbol,
                            std::uint64_t base_ts) {
    constexpr std::uint64_t kOrders = 25;
    for (std::uint64_t i = 0; i < kOrders; ++i) {
      Order(SurveillanceEventKind::kOrderNew, account, symbol, Side::kBuy,
            5000 + i, 0, 0, base_ts + i * 1000);
    }
    const std::uint64_t cancel_ts = base_ts + 2 * kMs;
    for (std::uint64_t i = 0; i < kOrders; ++i) {
      Order(SurveillanceEventKind::kOrderCancel, account, symbol, Side::kBuy,
            5000 + i, 0, 0, cancel_ts);
    }
  }
};

std::vector<SurveillanceEvent> BuildMixedStream() {
  EventStreamBuilder builder;
  builder.AddSpoofingScript(kBaseTs);
  builder.AddWashScript(2, kBaseTs + 2000 * kMs);
  builder.AddCancelRatioScript(101, 3, kBaseTs + 5000 * kMs);
  return builder.events;
}

class OfflineRescanTest : public ::testing::Test {
 protected:
  void SetUp() override {
    const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
    const std::string unique = std::string(info->test_suite_name()) + "_" +
                               std::string(info->name());
    dir_ = fs::temp_directory_path() /
           ("sv_offline_rescan_test_" + std::to_string(::getpid()) + "_" +
            unique);
    std::error_code ec;
    fs::remove_all(dir_, ec);
    fs::create_directories(dir_);
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(dir_, ec);
  }

  fs::path dir_;
};

TEST_F(OfflineRescanTest, EventLogRoundTripsAllFieldsAndKinds) {
  const fs::path path = dir_ / "roundtrip.evtlog";
  std::vector<SurveillanceEvent> expected;
  for (int i = 0; i < 8; ++i) {
    expected.push_back(
        MakeFullEvent(static_cast<SurveillanceEventKind>(i),
                      static_cast<std::uint64_t>(i)));
  }
  expected.push_back(MakeExtremeEvent());

  EventLogWriter writer;
  std::string error;
  ASSERT_TRUE(writer.Open(path, &error)) << error;
  for (const auto& event : expected) {
    ASSERT_TRUE(writer.Append(event)) << writer.last_error();
  }
  EXPECT_EQ(writer.event_count(), expected.size());
  ASSERT_TRUE(writer.Close(&error)) << error;

  const auto bytes = ReadFileBytes(path);
  ASSERT_EQ(bytes.size(),
            elf::kFileHeaderSize +
                expected.size() * elf::kRecordSize);
  EXPECT_EQ(std::memcmp(bytes.data(), elf::kFileMagic.data(),
                        elf::kFileMagic.size()),
            0);
  EXPECT_EQ(bytes[8], 1u);
  EXPECT_EQ(bytes[9], 0u);
  EXPECT_EQ(bytes[10], 0u);
  EXPECT_EQ(bytes[11], 0u);
  EXPECT_EQ(std::memcmp(bytes.data() + elf::kFileHeaderSize, "SVER", 4), 0);
  EXPECT_EQ(bytes[elf::kFileHeaderSize + 4],
            static_cast<std::uint8_t>(elf::kPayloadSize & 0xFFu));
  EXPECT_EQ(bytes[elf::kFileHeaderSize + 5], 0u);

  EventLogReader reader;
  ASSERT_TRUE(reader.Open(path, &error)) << error;
  SurveillanceEvent out{};
  std::size_t index = 0;
  while (reader.TryNext(out)) {
    ASSERT_LT(index, expected.size());
    ExpectEventEq(out, expected[index]);
    ++index;
  }
  EXPECT_FALSE(reader.had_error()) << reader.error();
  EXPECT_EQ(index, expected.size());
  EXPECT_EQ(reader.event_count(), expected.size());
  EXPECT_TRUE(reader.Close());
}

TEST_F(OfflineRescanTest, EmptyLogReadsCleanEof) {
  const fs::path path = dir_ / "empty.evtlog";
  EventLogWriter writer;
  ASSERT_TRUE(writer.Open(path));
  ASSERT_TRUE(writer.Close());

  EventLogReader reader;
  std::string error;
  ASSERT_TRUE(reader.Open(path, &error)) << error;
  SurveillanceEvent out{};
  EXPECT_FALSE(reader.TryNext(out));
  EXPECT_FALSE(reader.had_error());
  EXPECT_TRUE(reader.error().empty());
  EXPECT_EQ(reader.event_count(), 0u);
}

TEST_F(OfflineRescanTest, ReaderDetectsTruncatedRecordAndHeader) {
  const fs::path path = dir_ / "truncated.evtlog";
  EventLogWriter writer;
  std::string error;
  ASSERT_TRUE(writer.Open(path, &error)) << error;
  const SurveillanceEvent first = MakeFullEvent(SurveillanceEventKind::kOrderNew, 0);
  ASSERT_TRUE(writer.Append(first));
  ASSERT_TRUE(writer.Append(MakeFullEvent(SurveillanceEventKind::kTrade, 1)));
  ASSERT_TRUE(writer.Close(&error)) << error;

  const std::uintmax_t size = fs::file_size(path);
  ASSERT_GT(size, 5u);
  fs::resize_file(path, size - 5);

  EventLogReader reader;
  ASSERT_TRUE(reader.Open(path, &error)) << error;
  SurveillanceEvent out{};
  ASSERT_TRUE(reader.TryNext(out));
  ExpectEventEq(out, first);
  EXPECT_FALSE(reader.TryNext(out));
  EXPECT_TRUE(reader.had_error());
  EXPECT_FALSE(reader.error().empty());
  EXPECT_EQ(reader.event_count(), 1u);
  EXPECT_TRUE(reader.Close());

  const fs::path short_path = dir_ / "short_header.evtlog";
  WriteFileBytes(short_path, {0x53, 0x56, 0x45});
  EventLogReader short_reader;
  std::string short_error;
  EXPECT_FALSE(short_reader.Open(short_path, &short_error));
  EXPECT_FALSE(short_error.empty());
  EXPECT_TRUE(short_reader.had_error());
  EXPECT_FALSE(short_reader.error().empty());

  const fs::path empty_path = dir_ / "zero_bytes.evtlog";
  WriteFileBytes(empty_path, {});
  EventLogReader empty_reader;
  EXPECT_FALSE(empty_reader.Open(empty_path));
  EXPECT_TRUE(empty_reader.had_error());
}

TEST_F(OfflineRescanTest, ReaderDetectsCorruptHeaderAndRecord) {
  const fs::path path = dir_ / "corrupt.evtlog";
  EventLogWriter writer;
  std::string error;
  ASSERT_TRUE(writer.Open(path, &error)) << error;
  ASSERT_TRUE(writer.Append(MakeFullEvent(SurveillanceEventKind::kTrade, 0)));
  ASSERT_TRUE(writer.Close(&error)) << error;

  const auto bytes = ReadFileBytes(path);
  ASSERT_GT(bytes.size(),
            elf::kFileHeaderSize + elf::kRecordHeaderSize + 40);

  // Flip one payload byte -> checksum mismatch.
  {
    auto corrupted = bytes;
    corrupted[elf::kFileHeaderSize + elf::kRecordHeaderSize + 40] ^= 0x01u;
    const fs::path corrupt_path = dir_ / "corrupt_payload.evtlog";
    WriteFileBytes(corrupt_path, corrupted);
    EventLogReader reader;
    ASSERT_TRUE(reader.Open(corrupt_path, &error)) << error;
    SurveillanceEvent out{};
    EXPECT_FALSE(reader.TryNext(out));
    EXPECT_TRUE(reader.had_error());
    EXPECT_NE(reader.error().find("checksum"), std::string::npos);
  }

  // Flip record magic -> framed record magic failure.
  {
    auto corrupted = bytes;
    corrupted[elf::kFileHeaderSize] ^= 0xFFu;
    const fs::path corrupt_path = dir_ / "corrupt_record_magic.evtlog";
    WriteFileBytes(corrupt_path, corrupted);
    EventLogReader reader;
    ASSERT_TRUE(reader.Open(corrupt_path, &error)) << error;
    SurveillanceEvent out{};
    EXPECT_FALSE(reader.TryNext(out));
    EXPECT_TRUE(reader.had_error());
    EXPECT_NE(reader.error().find("magic"), std::string::npos);
  }

  // Flip file header magic -> Open fails.
  {
    auto corrupted = bytes;
    corrupted[0] ^= 0xFFu;
    const fs::path corrupt_path = dir_ / "corrupt_header_magic.evtlog";
    WriteFileBytes(corrupt_path, corrupted);
    EventLogReader reader;
    EXPECT_FALSE(reader.Open(corrupt_path));
    EXPECT_TRUE(reader.had_error());
  }

  // Corrupt header version -> Open fails.
  {
    auto corrupted = bytes;
    corrupted[8] = 2u;
    const fs::path corrupt_path = dir_ / "corrupt_header_version.evtlog";
    WriteFileBytes(corrupt_path, corrupted);
    EventLogReader reader;
    EXPECT_FALSE(reader.Open(corrupt_path));
    EXPECT_TRUE(reader.had_error());
  }
}

TEST_F(OfflineRescanTest, RealTimeAndOfflineProduceIdenticalAlertSequence) {
  const fs::path log_path = dir_ / "mixed_stream.evtlog";
  const std::vector<SurveillanceEvent> stream = BuildMixedStream();
  const SurveillanceConfigSnapshot config{};
  const AlertDispatcherConfig dispatcher_config{};

  RecordingSink live_sink;
  SurveillancePipeline live(&live_sink, config, dispatcher_config);
  EventLogWriter writer;
  std::string error;
  ASSERT_TRUE(writer.Open(log_path, &error)) << error;
  for (const auto& event : stream) {
    live.ProcessEvent(event);
    ASSERT_TRUE(writer.Append(event)) << writer.last_error();
  }
  live.Flush();
  ASSERT_TRUE(writer.Close(&error)) << error;
  ASSERT_EQ(writer.event_count(), stream.size());

  RecordingSink offline_sink;
  SurveillancePipeline offline(&offline_sink, config, dispatcher_config);
  EventLogReader reader;
  ASSERT_TRUE(reader.Open(log_path, &error)) << error;
  EXPECT_EQ(offline.RunSource(reader), stream.size());
  EXPECT_FALSE(reader.had_error()) << reader.error();
  offline.Flush();
  EXPECT_TRUE(reader.Close());

  ASSERT_FALSE(live_sink.alerts.empty());
  ASSERT_EQ(offline_sink.alerts.size(), live_sink.alerts.size());
  for (std::size_t i = 0; i < live_sink.alerts.size(); ++i) {
    SCOPED_TRACE(i);
    ExpectAlertEq(offline_sink.alerts[i], live_sink.alerts[i]);
  }
  EXPECT_EQ(live.next_alert_id(), offline.next_alert_id());
  EXPECT_EQ(live.dispatched_alerts(), offline.dispatched_alerts());
  EXPECT_EQ(live.processed_events(), stream.size());
  EXPECT_EQ(offline.processed_events(), stream.size());

  bool has_spoofing = false;
  bool has_wash = false;
  bool has_cancel = false;
  bool has_suppressed = false;
  for (const auto& alert : live_sink.alerts) {
    if (alert.rule == RuleKind::kSpoofing) {
      has_spoofing = true;
    }
    if (alert.rule == RuleKind::kWashTrade) {
      has_wash = true;
    }
    if (alert.rule == RuleKind::kAbnormalCancelRatio) {
      has_cancel = true;
    }
    if (alert.suppressed_count > 0) {
      has_suppressed = true;
    }
  }
  EXPECT_TRUE(has_spoofing);
  EXPECT_TRUE(has_wash);
  EXPECT_TRUE(has_cancel);
  EXPECT_TRUE(has_suppressed);
}

TEST_F(OfflineRescanTest, GapAlertCoversExactRangeAndIsNeverSuppressedOrExempted) {
  RecordingSink sink;
  SurveillanceConfigSnapshot config{};
  config.enable_spoofing = false;
  config.enable_wash_trade = false;
  config.enable_layering = false;
  config.enable_momentum_ignition = false;
  config.enable_cancel_ratio = false;
  config.enable_auction = false;
  config.exempt_accounts.insert(0);
  config.exempt_symbols.insert(0);
  const AlertDispatcherConfig dispatcher_config{};

  SurveillancePipeline pipeline(&sink, config, dispatcher_config);

  SurveillanceEvent gap{};
  gap.event_kind = SurveillanceEventKind::kGap;
  gap.seq_no = 100;
  gap.seq_end = 150;
  gap.event_ts_ns = 123456;
  gap.account_id = 0;
  pipeline.ProcessEvent(gap);

  SurveillanceEvent gap2 = gap;
  gap2.seq_no = 200;
  gap2.seq_end = 200;
  gap2.event_ts_ns = 123460;
  pipeline.ProcessEvent(gap2);
  pipeline.Flush();

  ASSERT_EQ(sink.alerts.size(), 2u);
  const AlertEvent& first = sink.alerts[0];
  EXPECT_EQ(first.alert_id, 1u);
  EXPECT_EQ(first.ts_ns, 123456u);
  EXPECT_EQ(first.rule, RuleKind::kSurveillanceGap);
  EXPECT_EQ(first.severity, Severity::kHigh);
  EXPECT_EQ(first.account_id, 0u);
  EXPECT_EQ(first.counterparty_id, 0u);
  EXPECT_EQ(first.symbol_id, 0u);
  EXPECT_EQ(first.evidence_seq_start, 100u);
  EXPECT_EQ(first.evidence_seq_end, 150u);
  EXPECT_EQ(first.suppressed_count, 0u);
  EXPECT_EQ(first.score, 0.0);
  EXPECT_STREQ(first.summary, "event feed overrun: lost seq [100, 150]");

  const AlertEvent& second = sink.alerts[1];
  EXPECT_EQ(second.alert_id, 2u);
  EXPECT_EQ(second.ts_ns, 123460u);
  EXPECT_EQ(second.rule, RuleKind::kSurveillanceGap);
  EXPECT_EQ(second.severity, Severity::kHigh);
  EXPECT_EQ(second.evidence_seq_start, 200u);
  EXPECT_EQ(second.evidence_seq_end, 200u);
  EXPECT_EQ(second.suppressed_count, 0u);
  EXPECT_EQ(pipeline.gap_count(), 2u);
}

TEST_F(OfflineRescanTest, GapClearsPollutedDetectorState) {
  RecordingSink sink;
  const SurveillanceConfigSnapshot config{};
  SurveillancePipeline pipeline(&sink, config);

  constexpr AccountId kAccount = 101;
  constexpr SymbolId kSymbol = 3;
  // 19 orders = min_samples(20) - 1, so no cancel-ratio alert yet.
  for (std::uint64_t i = 0; i < 19; ++i) {
    SurveillanceEvent event{};
    event.event_kind = SurveillanceEventKind::kOrderNew;
    event.account_id = kAccount;
    event.symbol_id = kSymbol;
    event.order_id = 1000 + i;
    event.seq_no = 1 + i;
    event.event_ts_ns = kBaseTs + i * 1000;
    pipeline.ProcessEvent(event);
  }
  EXPECT_TRUE(sink.alerts.empty());

  SurveillanceEvent gap{};
  gap.event_kind = SurveillanceEventKind::kGap;
  gap.seq_no = 20;
  gap.seq_end = 25;
  gap.event_ts_ns = kBaseTs + 50'000;
  pipeline.ProcessEvent(gap);
  ASSERT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(sink.alerts[0].rule, RuleKind::kSurveillanceGap);
  EXPECT_EQ(sink.alerts[0].evidence_seq_start, 20u);
  EXPECT_EQ(sink.alerts[0].evidence_seq_end, 25u);

  // Without the gap reset, these 19 stale orders would make order_count == 20
  // and this flash cancel (1us lifetime) would trigger a cancel-ratio alert.
  SurveillanceEvent order_new{};
  order_new.event_kind = SurveillanceEventKind::kOrderNew;
  order_new.account_id = kAccount;
  order_new.symbol_id = kSymbol;
  order_new.order_id = 2000;
  order_new.seq_no = 26;
  order_new.event_ts_ns = kBaseTs + 60'000;
  pipeline.ProcessEvent(order_new);

  SurveillanceEvent order_cancel{};
  order_cancel.event_kind = SurveillanceEventKind::kOrderCancel;
  order_cancel.account_id = kAccount;
  order_cancel.symbol_id = kSymbol;
  order_cancel.order_id = 2000;
  order_cancel.seq_no = 27;
  order_cancel.event_ts_ns = kBaseTs + 61'000;
  pipeline.ProcessEvent(order_cancel);
  pipeline.Flush();

  EXPECT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(pipeline.gap_count(), 1u);
}

TEST_F(OfflineRescanTest, ExemptAccountsSymbolsAndDisabledRulesFilterAlerts) {
  RecordingSink sink;
  SurveillanceConfigSnapshot config{};
  config.exempt_accounts.insert(42);
  config.exempt_symbols.insert(2);
  SurveillancePipeline pipeline(&sink, config);

  EventStreamBuilder builder;
  builder.AddSpoofingScript(kBaseTs);
  builder.AddWashScript(2, kBaseTs + 2000 * kMs);
  for (const auto& event : builder.events) {
    pipeline.ProcessEvent(event);
  }
  EXPECT_TRUE(sink.alerts.empty());

  SurveillanceEvent self_trade{};
  self_trade.event_kind = SurveillanceEventKind::kTrade;
  self_trade.account_id = 7;
  self_trade.counterparty_id = 7;
  self_trade.symbol_id = 1;
  self_trade.side = Side::kBuy;
  self_trade.price = 100;
  self_trade.qty = 50;
  self_trade.seq_no = builder.next_seq;
  self_trade.event_ts_ns = kBaseTs + 9000 * kMs;
  pipeline.ProcessEvent(self_trade);
  ASSERT_EQ(sink.alerts.size(), 1u);
  EXPECT_EQ(sink.alerts[0].rule, RuleKind::kWashTrade);
  EXPECT_EQ(sink.alerts[0].account_id, 7u);

  SurveillanceConfigSnapshot updated = config;
  updated.enable_wash_trade = false;
  pipeline.config_store().Update(updated);

  SurveillanceEvent self_trade2 = self_trade;
  self_trade2.account_id = 8;
  self_trade2.counterparty_id = 8;
  self_trade2.seq_no = builder.next_seq + 1;
  self_trade2.event_ts_ns = kBaseTs + 9100 * kMs;
  pipeline.ProcessEvent(self_trade2);
  pipeline.Flush();
  EXPECT_EQ(sink.alerts.size(), 1u);
}

TEST_F(OfflineRescanTest, ExemptMarketMakerDoesNotSuppressCounterpartyAlert) {
  constexpr AccountId kSpoofer = 42;
  constexpr AccountId kMarketMaker = 99;

  {
    RecordingSink sink;
    SurveillanceConfigSnapshot config{};
    config.exempt_accounts.insert(kMarketMaker);
    SurveillancePipeline pipeline(&sink, config);

    EventStreamBuilder builder;
    builder.AddSpoofingScript(kBaseTs, kSpoofer, kMarketMaker,
                              /*invert_second_trade=*/true);
    for (const auto& event : builder.events) {
      pipeline.ProcessEvent(event);
    }
    pipeline.Flush();

    ASSERT_EQ(sink.alerts.size(), 1u);
    EXPECT_EQ(sink.alerts[0].rule, RuleKind::kSpoofing);
    EXPECT_EQ(sink.alerts[0].account_id, kSpoofer);
  }

  {
    RecordingSink sink;
    SurveillanceConfigSnapshot config{};
    config.exempt_accounts.insert(kSpoofer);
    SurveillancePipeline pipeline(&sink, config);

    EventStreamBuilder builder;
    builder.AddSpoofingScript(kBaseTs, kSpoofer, kMarketMaker,
                              /*invert_second_trade=*/true);
    for (const auto& event : builder.events) {
      pipeline.ProcessEvent(event);
    }
    pipeline.Flush();
    EXPECT_TRUE(sink.alerts.empty());
  }

  {
    RecordingSink sink;
    SurveillanceConfigSnapshot config{};
    config.exempt_accounts.insert(kMarketMaker);
    SurveillancePipeline pipeline(&sink, config);

    EventStreamBuilder builder;
    builder.AddSpoofingScript(kBaseTs, kMarketMaker, kSpoofer,
                              /*invert_second_trade=*/true);
    for (const auto& event : builder.events) {
      pipeline.ProcessEvent(event);
    }
    pipeline.Flush();
    EXPECT_TRUE(sink.alerts.empty());
  }
}

TEST_F(OfflineRescanTest, InvalidGapRangesAreIgnored) {
  RecordingSink sink;
  const SurveillanceConfigSnapshot config{};
  SurveillancePipeline pipeline(&sink, config);

  SurveillanceEvent zero_seq{};
  zero_seq.event_kind = SurveillanceEventKind::kGap;
  zero_seq.seq_no = 0;
  zero_seq.seq_end = 5;
  zero_seq.event_ts_ns = kBaseTs;
  pipeline.ProcessEvent(zero_seq);

  SurveillanceEvent inverted = zero_seq;
  inverted.seq_no = 10;
  inverted.seq_end = 9;
  inverted.event_ts_ns = kBaseTs + 1;
  pipeline.ProcessEvent(inverted);

  SurveillanceEvent zero_range = zero_seq;
  zero_range.seq_no = 0;
  zero_range.seq_end = 0;
  pipeline.ProcessEvent(zero_range);

  pipeline.Flush();
  EXPECT_TRUE(sink.alerts.empty());
  EXPECT_EQ(pipeline.gap_count(), 0u);
  EXPECT_EQ(pipeline.processed_events(), 3u);
}

TEST_F(OfflineRescanTest, PipelineAuditLogRoundTripVerifiesChain) {
  const fs::path log_path = dir_ / "audit.log";
  const fs::path anchor_path = dir_ / "custom_anchor.chk";
  AuditLogOptions options{};
  options.anchor_path = anchor_path;
  AuditLogWriter writer(options);
  std::string error;
  ASSERT_TRUE(writer.Open(log_path, &error)) << error;

  const SurveillanceConfigSnapshot config{};
  const AlertDispatcherConfig dispatcher_config{};
  SurveillancePipeline pipeline(&writer, config, dispatcher_config);

  EventStreamBuilder builder;
  builder.AddSpoofingScript(kBaseTs);
  builder.AddWashScript(2, kBaseTs + 2000 * kMs);
  builder.AddCancelRatioScript(101, 3, kBaseTs + 5000 * kMs);
  for (const auto& event : builder.events) {
    pipeline.ProcessEvent(event);
  }

  SurveillanceEvent gap{};
  gap.event_kind = SurveillanceEventKind::kGap;
  gap.seq_no = builder.next_seq;
  gap.seq_end = builder.next_seq + 4;
  gap.event_ts_ns = kBaseTs + 6000 * kMs;
  pipeline.ProcessEvent(gap);

  pipeline.Flush();
  EXPECT_TRUE(writer.last_error().empty()) << writer.last_error();
  ASSERT_TRUE(writer.Close(&error)) << error;
  const std::uint64_t expected_records = writer.record_count();
  EXPECT_GT(expected_records, 0u);

  const VerifyResult verify = VerifyAuditLog(log_path, anchor_path, true);
  EXPECT_EQ(verify.status, VerifyStatus::kOk) << verify.message;
  EXPECT_EQ(verify.record_count, expected_records);

  std::vector<AlertEvent> alerts;
  const VerifyResult read = ReadAuditLog(log_path, alerts, anchor_path, true);
  ASSERT_EQ(read.status, VerifyStatus::kOk) << read.message;
  ASSERT_EQ(alerts.size(), expected_records);

  bool found_gap = false;
  bool found_suppressed = false;
  for (const auto& alert : alerts) {
    if (alert.rule == RuleKind::kSurveillanceGap) {
      found_gap = true;
      EXPECT_EQ(alert.evidence_seq_start, builder.next_seq);
      EXPECT_EQ(alert.evidence_seq_end, builder.next_seq + 4);
      EXPECT_EQ(alert.severity, Severity::kHigh);
    }
    if (alert.suppressed_count > 0) {
      found_suppressed = true;
    }
  }
  EXPECT_TRUE(found_gap);
  EXPECT_TRUE(found_suppressed);
}

}  // namespace
