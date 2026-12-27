#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <vector>

#include "surveillance/audit_log.h"
#include "surveillance/sha256.h"
#include "surveillance/types.h"

namespace {

namespace fs = std::filesystem;
namespace af = surveillance::audit_format;

using surveillance::AlertEvent;
using surveillance::AuditLogOptions;
using surveillance::AuditLogWriter;
using surveillance::CopySummary;
using surveillance::ReadAuditLog;
using surveillance::RuleKind;
using surveillance::Severity;
using surveillance::VerifyAuditLog;
using surveillance::VerifyResult;
using surveillance::VerifyStatus;
using surveillance::sha256::Digest;
using surveillance::sha256::Sha256;
using surveillance::sha256::Sha256Digest;
using surveillance::sha256::ToHex;

std::vector<std::uint8_t> ReadFileBytes(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(in),
                                   std::istreambuf_iterator<char>());
}

void WriteFileBytes(const fs::path& path, const std::vector<std::uint8_t>& data) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char*>(data.data()),
            static_cast<std::streamsize>(data.size()));
  ASSERT_TRUE(out.good());
}

void AppendFileBytes(const fs::path& path,
                     const std::vector<std::uint8_t>& data) {
  std::ofstream out(path, std::ios::binary | std::ios::app);
  out.write(reinterpret_cast<const char*>(data.data()),
            static_cast<std::streamsize>(data.size()));
  ASSERT_TRUE(out.good());
}

AlertEvent MakeAlert(std::uint64_t id, double score, std::string_view summary) {
  AlertEvent alert{};
  alert.alert_id = id;
  alert.ts_ns = 1'000'000'000ULL * id + 123;
  alert.rule = static_cast<RuleKind>(id % 7);
  alert.severity = static_cast<Severity>(id % 5);
  alert.account_id = 1000 + id;
  alert.counterparty_id = 2000 + id;
  alert.symbol_id = static_cast<std::uint32_t>(id % 13);
  alert.evidence_seq_start = id * 10;
  alert.evidence_seq_end = id * 10 + 5;
  alert.suppressed_count = static_cast<std::uint32_t>(id * 3);
  alert.reserved = static_cast<std::uint32_t>(id & 0x7u);
  alert.score = score;
  CopySummary(alert, summary);
  return alert;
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
  EXPECT_EQ(actual.reserved, expected.reserved);
  EXPECT_EQ(std::bit_cast<std::uint64_t>(actual.score),
            std::bit_cast<std::uint64_t>(expected.score));
  EXPECT_EQ(std::memcmp(actual.summary, expected.summary,
                        sizeof(actual.summary)),
            0);
}

class AuditLogTest : public ::testing::Test {
 protected:
  void SetUp() override {
    const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
    const std::string unique = std::string(info->test_suite_name()) + "_" +
                               std::string(info->name());
    dir_ = fs::temp_directory_path() /
           ("sv_audit_log_test_" + std::to_string(::getpid()) + "_" + unique);
    std::error_code ec;
    fs::remove_all(dir_, ec);
    fs::create_directories(dir_);
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(dir_, ec);
  }

  fs::path LogPath() const { return dir_ / "audit.log"; }
  fs::path AnchorPath() const { return dir_ / "audit.log.anchor"; }

  void WriteLog(const fs::path& path, const std::vector<AlertEvent>& alerts) {
    AuditLogWriter writer;
    std::string error;
    ASSERT_TRUE(writer.Open(path, &error)) << error;
    for (const auto& alert : alerts) {
      ASSERT_TRUE(writer.Append(alert)) << writer.last_error();
    }
    ASSERT_TRUE(writer.Close(&error)) << error;
  }

  fs::path dir_;
};

TEST(Sha256Test, Rfc6234StandardVectors) {
  EXPECT_EQ(ToHex(Sha256Digest(std::string_view(""))),
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  EXPECT_EQ(ToHex(Sha256Digest(std::string_view("abc"))),
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  EXPECT_EQ(
      ToHex(Sha256Digest(std::string_view(
          "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"))),
      "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  EXPECT_EQ(
      ToHex(Sha256Digest(std::string_view(
          "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmno"
          "ijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu"))),
      "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1");

  const std::string million_a(1'000'000, 'a');
  EXPECT_EQ(ToHex(Sha256Digest(million_a.data(), million_a.size())),
            "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");

  Sha256 chunked;
  for (std::size_t offset = 0; offset < million_a.size(); offset += 997) {
    const std::size_t n = std::min<std::size_t>(997, million_a.size() - offset);
    chunked.Update(million_a.data() + offset, n);
  }
  EXPECT_EQ(ToHex(chunked.Final()),
            "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST(Sha256Test, BlockBoundariesAndIncrementalUpdatesMatchSingleShot) {
  const std::size_t lengths[] = {0,   1,   54,  55,  56,  57,  63,  64,  65,
                                 119, 120, 127, 128, 129, 255, 256, 257, 4096};
  for (const std::size_t len : lengths) {
    std::string data(len, '\0');
    for (std::size_t i = 0; i < len; ++i) {
      data[i] = static_cast<char>((i * 37 + 11) & 0xFF);
    }
    const Digest expected = Sha256Digest(data.data(), data.size());
    for (const std::size_t chunk : {1u, 3u, 7u, 13u, 64u, 128u}) {
      Sha256 hasher;
      for (std::size_t offset = 0; offset < len; offset += chunk) {
        const std::size_t n = std::min(chunk, len - offset);
        hasher.Update(data.data() + offset, n);
      }
      EXPECT_EQ(hasher.Final(), expected)
          << "len=" << len << " chunk=" << chunk;
    }
    Sha256 span_hasher;
    span_hasher.Update(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(data.data()), data.size()));
    EXPECT_EQ(span_hasher.Final(), expected) << "len=" << len;
  }
}

TEST(Sha256Test, ResetReusesHasherAndHandlesEmptyUpdates) {
  const Digest empty =
      Sha256Digest(std::string_view(""));
  const Digest abc = Sha256Digest(std::string_view("abc"));

  Sha256 hasher;
  hasher.Update(static_cast<const void*>(nullptr), 0);
  EXPECT_EQ(hasher.Final(), empty);

  hasher.Reset();
  hasher.Update("abc", 3);
  const Digest first = hasher.Final();
  EXPECT_EQ(first, abc);
  EXPECT_EQ(hasher.Final(), abc);

  hasher.Reset();
  hasher.Update("abc", 3);
  EXPECT_EQ(hasher.Final(), abc);

  for (int i = 0; i < 5; ++i) {
    hasher.Reset();
    hasher.Update("abc", 3);
    EXPECT_EQ(hasher.Final(), abc);
  }
  hasher.Reset();
  EXPECT_EQ(hasher.Final(), empty);

  const std::vector<std::uint8_t> bytes = {'a', 'b', 'c'};
  hasher.Reset();
  hasher.Update(std::span<const std::uint8_t>(bytes));
  EXPECT_EQ(hasher.Final(), abc);
}

TEST_F(AuditLogTest, WriteCloseVerifyReadRoundTrip) {
  std::vector<AlertEvent> alerts;
  alerts.push_back(MakeAlert(1, 0.25, "first alert"));
  alerts.push_back(MakeAlert(2, 3.5, "second alert with text"));
  AlertEvent third = MakeAlert(3, -7.125, "third alert");
  third.suppressed_count = 42;
  third.reserved = 0xDEADBEEFu;
  third.evidence_seq_start = 555;
  third.evidence_seq_end = 999;
  CopySummary(third, "third alert summary");
  alerts.push_back(third);

  {
    AuditLogWriter writer;
    std::string error;
    ASSERT_TRUE(writer.Open(LogPath(), &error)) << error;
    EXPECT_TRUE(writer.is_open());
    EXPECT_EQ(writer.log_path(), LogPath());
    EXPECT_EQ(writer.anchor_path(), AnchorPath());
    for (const auto& alert : alerts) {
      ASSERT_TRUE(writer.Append(alert)) << writer.last_error();
    }
    EXPECT_EQ(writer.record_count(), alerts.size());
    ASSERT_TRUE(writer.Close(&error)) << error;
    EXPECT_FALSE(writer.is_open());
    EXPECT_TRUE(writer.Close(&error));
  }
  ASSERT_TRUE(fs::exists(LogPath()));
  ASSERT_TRUE(fs::exists(AnchorPath()));

  const VerifyResult verified = VerifyAuditLog(LogPath());
  ASSERT_EQ(verified.status, VerifyStatus::kOk) << verified.message;
  EXPECT_EQ(verified.record_count, alerts.size());
  EXPECT_TRUE(verified.message.empty());
  EXPECT_EQ(ReadFileBytes(LogPath()).size(),
            af::kLogHeaderSize + alerts.size() * af::kRecordSize);
  EXPECT_EQ(ReadFileBytes(AnchorPath()).size(), af::kAnchorSize);

  std::vector<AlertEvent> read_back;
  const VerifyResult read_result = ReadAuditLog(LogPath(), read_back);
  ASSERT_EQ(read_result.status, VerifyStatus::kOk) << read_result.message;
  ASSERT_EQ(read_back.size(), alerts.size());
  EXPECT_EQ(read_result.last_digest, verified.last_digest);
  for (std::size_t i = 0; i < alerts.size(); ++i) {
    ExpectAlertEq(read_back[i], alerts[i]);
  }
}

TEST_F(AuditLogTest, EmptyLogAndOnAlertDelegation) {
  {
    AuditLogWriter writer;
    std::string error;
    ASSERT_TRUE(writer.Open(LogPath(), &error)) << error;
    ASSERT_TRUE(writer.Close(&error)) << error;
  }
  VerifyResult empty_result = VerifyAuditLog(LogPath());
  EXPECT_EQ(empty_result.status, VerifyStatus::kOk) << empty_result.message;
  EXPECT_EQ(empty_result.record_count, 0u);
  EXPECT_EQ(ReadFileBytes(LogPath()).size(), af::kLogHeaderSize);

  std::vector<AlertEvent> out{AlertEvent{}};
  EXPECT_EQ(ReadAuditLog(LogPath(), out).status, VerifyStatus::kOk);
  EXPECT_TRUE(out.empty());

  AlertEvent alert = MakeAlert(7, 2.75, "delegated alert");
  {
    AuditLogWriter writer;
    std::string error;
    ASSERT_TRUE(writer.Open(LogPath(), &error)) << error;
    writer.OnAlert(alert);
    ASSERT_TRUE(writer.Close(&error)) << error;
  }
  VerifyResult result = VerifyAuditLog(LogPath());
  ASSERT_EQ(result.status, VerifyStatus::kOk) << result.message;
  EXPECT_EQ(result.record_count, 1u);
  ASSERT_EQ(ReadAuditLog(LogPath(), out).status, VerifyStatus::kOk);
  ASSERT_EQ(out.size(), 1u);
  ExpectAlertEq(out[0], alert);
}

TEST_F(AuditLogTest, ReopenContinuesChain) {
  const AlertEvent a1 = MakeAlert(1, 1.0, "one");
  const AlertEvent a2 = MakeAlert(2, 2.0, "two");
  WriteLog(LogPath(), {a1});
  {
    AuditLogWriter writer;
    std::string error;
    ASSERT_TRUE(writer.Open(LogPath(), &error)) << error;
    EXPECT_EQ(writer.record_count(), 1u);
    ASSERT_TRUE(writer.Append(a2)) << writer.last_error();
    ASSERT_TRUE(writer.Close(&error)) << error;
  }
  VerifyResult result = VerifyAuditLog(LogPath());
  ASSERT_EQ(result.status, VerifyStatus::kOk) << result.message;
  EXPECT_EQ(result.record_count, 2u);
  std::vector<AlertEvent> out;
  ASSERT_EQ(ReadAuditLog(LogPath(), out).status, VerifyStatus::kOk);
  ASSERT_EQ(out.size(), 2u);
  ExpectAlertEq(out[0], a1);
  ExpectAlertEq(out[1], a2);
}

TEST_F(AuditLogTest, FlippingAnySingleByteOfLogOrAnchorIsRejected) {
  const AlertEvent a1 = MakeAlert(1, 1.5, "first");
  const AlertEvent a2 = MakeAlert(2, 2.5, "second");
  WriteLog(LogPath(), {a1, a2});

  const std::vector<std::uint8_t> original_log = ReadFileBytes(LogPath());
  ASSERT_EQ(original_log.size(), af::kLogHeaderSize + 2 * af::kRecordSize);
  std::vector<std::uint8_t> log = original_log;
  for (std::size_t offset = 0; offset < original_log.size(); ++offset) {
    log[offset] ^= 0xFFu;
    WriteFileBytes(LogPath(), log);
    const VerifyResult result = VerifyAuditLog(LogPath());
    if (offset < af::kLogHeaderSize) {
      EXPECT_EQ(result.status, VerifyStatus::kInvalidHeader)
          << "header offset=" << offset << " msg=" << result.message;
    } else {
      EXPECT_EQ(result.status, VerifyStatus::kChainBroken)
          << "record offset=" << offset << " msg=" << result.message;
    }
    log[offset] ^= 0xFFu;
  }
  WriteFileBytes(LogPath(), original_log);
  ASSERT_EQ(VerifyAuditLog(LogPath()).status, VerifyStatus::kOk);

  const std::vector<std::uint8_t> original_anchor = ReadFileBytes(AnchorPath());
  ASSERT_EQ(original_anchor.size(), af::kAnchorSize);
  std::vector<std::uint8_t> anchor = original_anchor;
  for (std::size_t offset = 0; offset < original_anchor.size(); ++offset) {
    anchor[offset] ^= 0xFFu;
    WriteFileBytes(AnchorPath(), anchor);
    const VerifyResult result = VerifyAuditLog(LogPath());
    EXPECT_EQ(result.status, VerifyStatus::kInvalidAnchor)
        << "anchor offset=" << offset << " msg=" << result.message;
    anchor[offset] ^= 0xFFu;
  }
  WriteFileBytes(AnchorPath(), original_anchor);
  const VerifyResult restored = VerifyAuditLog(LogPath());
  EXPECT_EQ(restored.status, VerifyStatus::kOk) << restored.message;
}

TEST_F(AuditLogTest, DeleteMiddleRecordIsChainBroken) {
  WriteLog(LogPath(), {MakeAlert(1, 1.0, "one"), MakeAlert(2, 2.0, "two"),
                       MakeAlert(3, 3.0, "three")});
  std::vector<std::uint8_t> bytes = ReadFileBytes(LogPath());
  const std::size_t record1_offset = af::kLogHeaderSize + af::kRecordSize;
  bytes.erase(bytes.begin() + static_cast<std::ptrdiff_t>(record1_offset),
              bytes.begin() +
                  static_cast<std::ptrdiff_t>(record1_offset + af::kRecordSize));
  WriteFileBytes(LogPath(), bytes);

  const VerifyResult result = VerifyAuditLog(LogPath());
  EXPECT_EQ(result.status, VerifyStatus::kChainBroken) << result.message;
  EXPECT_EQ(result.first_bad_seq, 2u);
}

TEST_F(AuditLogTest, DeleteTrailingRecordIsTailTruncatedAgainstAnchor) {
  WriteLog(LogPath(), {MakeAlert(1, 1.0, "one"), MakeAlert(2, 2.0, "two"),
                       MakeAlert(3, 3.0, "three")});
  std::vector<std::uint8_t> bytes = ReadFileBytes(LogPath());
  ASSERT_EQ(bytes.size(), af::kLogHeaderSize + 3 * af::kRecordSize);

  std::vector<std::uint8_t> one_deleted = bytes;
  one_deleted.resize(one_deleted.size() - af::kRecordSize);
  WriteFileBytes(LogPath(), one_deleted);
  VerifyResult result = VerifyAuditLog(LogPath());
  EXPECT_EQ(result.status, VerifyStatus::kTailTruncatedAgainstAnchor)
      << result.message;
  EXPECT_EQ(result.record_count, 2u);
  EXPECT_EQ(result.first_bad_seq, 3u);

  std::vector<std::uint8_t> all_deleted = bytes;
  all_deleted.resize(af::kLogHeaderSize);
  WriteFileBytes(LogPath(), all_deleted);
  result = VerifyAuditLog(LogPath());
  EXPECT_EQ(result.status, VerifyStatus::kTailTruncatedAgainstAnchor)
      << result.message;
  EXPECT_EQ(result.record_count, 0u);
}

TEST_F(AuditLogTest, ForgedTrailingRecordWithSameCountIsAnchorMismatch) {
  const AlertEvent a1 = MakeAlert(1, 1.0, "one");
  const AlertEvent a2 = MakeAlert(2, 2.0, "two");
  const AlertEvent forged = MakeAlert(2, 99.0, "forged two");

  const fs::path forged_log = dir_ / "forged.log";
  WriteLog(LogPath(), {a1, a2});
  WriteLog(forged_log, {a1, forged});

  std::vector<std::uint8_t> log_bytes = ReadFileBytes(LogPath());
  const std::vector<std::uint8_t> forged_bytes = ReadFileBytes(forged_log);
  ASSERT_EQ(log_bytes.size(), forged_bytes.size());
  const std::size_t last_record_offset =
      af::kLogHeaderSize + af::kRecordSize;
  std::memcpy(log_bytes.data() + last_record_offset,
              forged_bytes.data() + last_record_offset, af::kRecordSize);
  WriteFileBytes(LogPath(), log_bytes);

  const VerifyResult result = VerifyAuditLog(LogPath());
  EXPECT_EQ(result.status, VerifyStatus::kAnchorMismatch) << result.message;
  EXPECT_EQ(result.record_count, 2u);

  AuditLogWriter writer;
  std::string error;
  EXPECT_FALSE(writer.Open(LogPath(), &error));
  EXPECT_FALSE(error.empty());
  EXPECT_FALSE(writer.is_open());
}

TEST_F(AuditLogTest, CrashRecoveryTruncatesPartialTail) {
  const std::vector<std::size_t> partial_sizes = {1, 100,
                                                  af::kRecordSize - 1};
  for (const std::size_t partial : partial_sizes) {
    const fs::path log_path =
        dir_ / ("partial_" + std::to_string(partial) + ".log");
    const fs::path anchor_path = surveillance::DefaultAnchorPath(log_path);
    const AlertEvent a1 = MakeAlert(1, 1.0, "one");
    const AlertEvent a2 = MakeAlert(2, 2.0, "two");
    WriteLog(log_path, {a1, a2});

    ASSERT_EQ(VerifyAuditLog(log_path).status, VerifyStatus::kOk);
    std::vector<std::uint8_t> bytes = ReadFileBytes(log_path);
    const std::size_t valid_size = bytes.size();
    bytes.insert(bytes.end(), partial, 0xABu);
    WriteFileBytes(log_path, bytes);
    EXPECT_EQ(VerifyAuditLog(log_path).status, VerifyStatus::kIncompleteRecord);

    const AlertEvent a3 = MakeAlert(3, 3.0, "three");
    {
      AuditLogWriter writer;
      std::string error;
      ASSERT_TRUE(writer.Open(log_path, &error)) << error;
      EXPECT_EQ(writer.record_count(), 2u);
      ASSERT_TRUE(writer.Append(a3)) << writer.last_error();
      ASSERT_TRUE(writer.Close(&error)) << error;
    }
    EXPECT_EQ(ReadFileBytes(log_path).size(),
              valid_size + af::kRecordSize);
    const VerifyResult result = VerifyAuditLog(log_path);
    ASSERT_EQ(result.status, VerifyStatus::kOk) << result.message;
    EXPECT_EQ(result.record_count, 3u);
    std::vector<AlertEvent> out;
    ASSERT_EQ(ReadAuditLog(log_path, out).status, VerifyStatus::kOk);
    ASSERT_EQ(out.size(), 3u);
    ExpectAlertEq(out[0], a1);
    ExpectAlertEq(out[1], a2);
    ExpectAlertEq(out[2], a3);
    EXPECT_TRUE(fs::exists(anchor_path));
  }
}

TEST_F(AuditLogTest, CrashAheadRecoveryAdvancesAnchorAndContinues) {
  const AlertEvent a1 = MakeAlert(1, 1.0, "one");
  const AlertEvent a2 = MakeAlert(2, 2.0, "two");
  const AlertEvent a3 = MakeAlert(3, 3.0, "three");
  WriteLog(LogPath(), {a1});
  const std::vector<std::uint8_t> stale_anchor = ReadFileBytes(AnchorPath());

  {
    AuditLogOptions options;
    options.sync_every_record = false;
    AuditLogWriter writer(options);
    std::string error;
    ASSERT_TRUE(writer.Open(LogPath(), &error)) << error;
    ASSERT_TRUE(writer.Append(a2)) << writer.last_error();
    ASSERT_TRUE(writer.Close(&error)) << error;
  }
  // Simulate crash after the log record was committed but before anchor update.
  WriteFileBytes(AnchorPath(), stale_anchor);

  const VerifyResult before_recovery = VerifyAuditLog(LogPath());
  EXPECT_EQ(before_recovery.status, VerifyStatus::kOk)
      << before_recovery.message;
  EXPECT_EQ(before_recovery.record_count, 2u);
  EXPECT_FALSE(before_recovery.message.empty());

  {
    AuditLogWriter writer;
    std::string error;
    ASSERT_TRUE(writer.Open(LogPath(), &error)) << error;
    EXPECT_EQ(writer.record_count(), 2u);
    ASSERT_TRUE(writer.Append(a3)) << writer.last_error();
    ASSERT_TRUE(writer.Close(&error)) << error;
  }
  const VerifyResult after_recovery = VerifyAuditLog(LogPath());
  ASSERT_EQ(after_recovery.status, VerifyStatus::kOk)
      << after_recovery.message;
  EXPECT_EQ(after_recovery.record_count, 3u);
  EXPECT_TRUE(after_recovery.message.empty());

  std::vector<AlertEvent> out;
  ASSERT_EQ(ReadAuditLog(LogPath(), out).status, VerifyStatus::kOk);
  ASSERT_EQ(out.size(), 3u);
  ExpectAlertEq(out[0], a1);
  ExpectAlertEq(out[1], a2);
  ExpectAlertEq(out[2], a3);
}

TEST_F(AuditLogTest, CrashAheadWithPartialTailRecoversCleanly) {
  const AlertEvent a1 = MakeAlert(1, 1.0, "one");
  const AlertEvent a2 = MakeAlert(2, 2.0, "two");
  WriteLog(LogPath(), {a1});
  const std::vector<std::uint8_t> stale_anchor = ReadFileBytes(AnchorPath());
  {
    AuditLogOptions options;
    options.sync_every_record = false;
    AuditLogWriter writer(options);
    std::string error;
    ASSERT_TRUE(writer.Open(LogPath(), &error)) << error;
    ASSERT_TRUE(writer.Append(a2)) << writer.last_error();
    ASSERT_TRUE(writer.Close(&error)) << error;
  }
  WriteFileBytes(AnchorPath(), stale_anchor);
  AppendFileBytes(LogPath(), std::vector<std::uint8_t>(af::kRecordSize - 1,
                                                       0xCDu));

  const AlertEvent a3 = MakeAlert(3, 3.0, "three");
  {
    AuditLogWriter writer;
    std::string error;
    ASSERT_TRUE(writer.Open(LogPath(), &error)) << error;
    EXPECT_EQ(writer.record_count(), 2u);
    ASSERT_TRUE(writer.Append(a3)) << writer.last_error();
    ASSERT_TRUE(writer.Close(&error)) << error;
  }
  const VerifyResult result = VerifyAuditLog(LogPath());
  ASSERT_EQ(result.status, VerifyStatus::kOk) << result.message;
  EXPECT_EQ(result.record_count, 3u);
  EXPECT_EQ(ReadFileBytes(LogPath()).size(),
            af::kLogHeaderSize + 3 * af::kRecordSize);
}

TEST_F(AuditLogTest, WriterRefusesTruncatedOrForgedTail) {
  const AlertEvent a1 = MakeAlert(1, 1.0, "one");
  const AlertEvent a2 = MakeAlert(2, 2.0, "two");

  // Case 1: trailing record deleted (log lags anchor).
  {
    const fs::path log_path = dir_ / "truncated.log";
    WriteLog(log_path, {a1, a2});
    std::vector<std::uint8_t> bytes = ReadFileBytes(log_path);
    bytes.resize(bytes.size() - af::kRecordSize);
    WriteFileBytes(log_path, bytes);

    AuditLogWriter writer;
    std::string error;
    EXPECT_FALSE(writer.Open(log_path, &error));
    EXPECT_FALSE(error.empty());
    EXPECT_FALSE(writer.is_open());
    EXPECT_EQ(ReadFileBytes(log_path).size(), bytes.size());
  }

  // Case 2: trailing record forged with valid chain hash but count unchanged.
  {
    const fs::path log_path = dir_ / "forged.log";
    const fs::path other_path = dir_ / "forged_other.log";
    WriteLog(log_path, {a1, a2});
    WriteLog(other_path, {a1, MakeAlert(2, 88.0, "forged")});
    std::vector<std::uint8_t> bytes = ReadFileBytes(log_path);
    const std::vector<std::uint8_t> other = ReadFileBytes(other_path);
    const std::size_t last_offset = af::kLogHeaderSize + af::kRecordSize;
    std::memcpy(bytes.data() + last_offset, other.data() + last_offset,
                af::kRecordSize);
    WriteFileBytes(log_path, bytes);

    EXPECT_EQ(VerifyAuditLog(log_path).status, VerifyStatus::kAnchorMismatch);
    AuditLogWriter writer;
    std::string error;
    EXPECT_FALSE(writer.Open(log_path, &error));
    EXPECT_FALSE(error.empty());
    EXPECT_FALSE(writer.is_open());
  }

  // Case 3: middle record deleted (chain broken).
  {
    const fs::path log_path = dir_ / "broken_chain.log";
    WriteLog(log_path, {a1, MakeAlert(2, 2.0, "two"),
                        MakeAlert(3, 3.0, "three")});
    std::vector<std::uint8_t> bytes = ReadFileBytes(log_path);
    const std::size_t offset = af::kLogHeaderSize + af::kRecordSize;
    bytes.erase(bytes.begin() + static_cast<std::ptrdiff_t>(offset),
                bytes.begin() +
                    static_cast<std::ptrdiff_t>(offset + af::kRecordSize));
    WriteFileBytes(log_path, bytes);

    AuditLogWriter writer;
    std::string error;
    EXPECT_FALSE(writer.Open(log_path, &error));
    EXPECT_FALSE(error.empty());
    EXPECT_FALSE(writer.is_open());
  }
}

TEST_F(AuditLogTest, WriterRefusesTamperedAnchor) {
  WriteLog(LogPath(), {MakeAlert(1, 1.0, "one"), MakeAlert(2, 2.0, "two")});
  std::vector<std::uint8_t> anchor = ReadFileBytes(AnchorPath());
  anchor[40] ^= 0xFFu;
  WriteFileBytes(AnchorPath(), anchor);

  EXPECT_EQ(VerifyAuditLog(LogPath()).status, VerifyStatus::kInvalidAnchor);
  AuditLogWriter writer;
  std::string error;
  EXPECT_FALSE(writer.Open(LogPath(), &error));
  EXPECT_FALSE(error.empty());
  EXPECT_FALSE(writer.is_open());

  // Corrupt anchor magic as well.
  anchor[40] ^= 0xFFu;
  anchor[0] ^= 0xFFu;
  WriteFileBytes(AnchorPath(), anchor);
  AuditLogWriter writer2;
  error.clear();
  EXPECT_FALSE(writer2.Open(LogPath(), &error));
  EXPECT_FALSE(error.empty());
}

TEST_F(AuditLogTest, MissingAnchorRequiresExplicitOptIn) {
  const AlertEvent a1 = MakeAlert(1, 1.0, "one");
  const AlertEvent a2 = MakeAlert(2, 2.0, "two");
  const AlertEvent a3 = MakeAlert(3, 3.0, "three");
  WriteLog(LogPath(), {a1, a2});
  const std::size_t valid_size = ReadFileBytes(LogPath()).size();
  fs::remove(AnchorPath());

  EXPECT_EQ(VerifyAuditLog(LogPath()).status, VerifyStatus::kInvalidAnchor);
  EXPECT_EQ(VerifyAuditLog(LogPath(), {}, false).status, VerifyStatus::kOk);

  AuditLogWriter strict_writer;
  std::string error;
  EXPECT_FALSE(strict_writer.Open(LogPath(), &error));
  EXPECT_NE(error.find("anchor"), std::string::npos);
  EXPECT_EQ(ReadFileBytes(LogPath()).size(), valid_size);

  AuditLogOptions options;
  options.allow_missing_anchor = true;
  AuditLogWriter permissive_writer(options);
  error.clear();
  ASSERT_TRUE(permissive_writer.Open(LogPath(), &error)) << error;
  EXPECT_EQ(permissive_writer.record_count(), 2u);
  ASSERT_TRUE(permissive_writer.Append(a3)) << permissive_writer.last_error();
  ASSERT_TRUE(permissive_writer.Close(&error)) << error;
  EXPECT_TRUE(fs::exists(AnchorPath()));

  const VerifyResult result = VerifyAuditLog(LogPath());
  ASSERT_EQ(result.status, VerifyStatus::kOk) << result.message;
  EXPECT_EQ(result.record_count, 3u);
  std::vector<AlertEvent> out;
  ASSERT_EQ(ReadAuditLog(LogPath(), out).status, VerifyStatus::kOk);
  ASSERT_EQ(out.size(), 3u);
  ExpectAlertEq(out[2], a3);
}

TEST_F(AuditLogTest, DeferredSyncUpdatesAnchorOnSyncAndClose) {
  AuditLogOptions options;
  options.sync_every_record = false;
  AuditLogWriter writer(options);
  std::string error;
  ASSERT_TRUE(writer.Open(LogPath(), &error)) << error;
  ASSERT_TRUE(writer.Append(MakeAlert(1, 1.0, "one"))) << writer.last_error();
  ASSERT_TRUE(writer.Append(MakeAlert(2, 2.0, "two"))) << writer.last_error();

  // Log ahead of still-initial anchor: valid crash-ahead state.
  const VerifyResult mid = VerifyAuditLog(LogPath());
  ASSERT_EQ(mid.status, VerifyStatus::kOk) << mid.message;
  EXPECT_EQ(mid.record_count, 2u);
  EXPECT_FALSE(mid.message.empty());

  ASSERT_TRUE(writer.Sync(&error)) << error;
  const VerifyResult synced = VerifyAuditLog(LogPath());
  ASSERT_EQ(synced.status, VerifyStatus::kOk) << synced.message;
  EXPECT_TRUE(synced.message.empty());

  ASSERT_TRUE(writer.Append(MakeAlert(3, 3.0, "three"))) << writer.last_error();
  ASSERT_TRUE(writer.Close(&error)) << error;
  const VerifyResult done = VerifyAuditLog(LogPath());
  ASSERT_EQ(done.status, VerifyStatus::kOk) << done.message;
  EXPECT_EQ(done.record_count, 3u);
  EXPECT_TRUE(done.message.empty());
}

TEST_F(AuditLogTest, CustomAnchorPathIsUsed) {
  const fs::path custom_anchor = dir_ / "custom.checkpoint";
  AuditLogOptions options;
  options.anchor_path = custom_anchor;
  const AlertEvent alert = MakeAlert(1, 4.5, "custom anchor");
  {
    AuditLogWriter writer(options);
    std::string error;
    ASSERT_TRUE(writer.Open(LogPath(), &error)) << error;
    EXPECT_EQ(writer.anchor_path(), custom_anchor);
    ASSERT_TRUE(writer.Append(alert)) << writer.last_error();
    ASSERT_TRUE(writer.Close(&error)) << error;
  }
  EXPECT_TRUE(fs::exists(custom_anchor));
  EXPECT_FALSE(fs::exists(AnchorPath()));

  const VerifyResult ok_result = VerifyAuditLog(LogPath(), custom_anchor);
  ASSERT_EQ(ok_result.status, VerifyStatus::kOk) << ok_result.message;
  EXPECT_EQ(ok_result.record_count, 1u);
  EXPECT_EQ(VerifyAuditLog(LogPath()).status, VerifyStatus::kInvalidAnchor);

  std::vector<AlertEvent> out;
  ASSERT_EQ(ReadAuditLog(LogPath(), out, custom_anchor).status,
            VerifyStatus::kOk);
  ASSERT_EQ(out.size(), 1u);
  ExpectAlertEq(out[0], alert);

  // Reopen with the same custom anchor path.
  {
    AuditLogWriter writer(options);
    std::string error;
    ASSERT_TRUE(writer.Open(LogPath(), &error)) << error;
    EXPECT_EQ(writer.record_count(), 1u);
    ASSERT_TRUE(writer.Append(MakeAlert(2, 5.5, "second"))) << writer.last_error();
    ASSERT_TRUE(writer.Close(&error)) << error;
  }
  EXPECT_EQ(VerifyAuditLog(LogPath(), custom_anchor).status,
            VerifyStatus::kOk);
}

TEST_F(AuditLogTest, VerifyMissingLogIsIoError) {
  const VerifyResult result = VerifyAuditLog(dir_ / "does_not_exist.log");
  EXPECT_EQ(result.status, VerifyStatus::kIoError);
  EXPECT_FALSE(result.message.empty());
}

TEST_F(AuditLogTest, CrashAheadWithMismatchedCheckpointDigestIsRejected) {
  const AlertEvent a1 = MakeAlert(1, 1.0, "one");
  const AlertEvent a2 = MakeAlert(2, 2.0, "two");
  const AlertEvent a3 = MakeAlert(3, 3.0, "three");
  const fs::path forged_log = dir_ / "forged_checkpoint.log";
  WriteLog(LogPath(), {a1, a2, a3});
  // Anchor with record_count == 2 but last_digest of a forged record 2.
  WriteLog(forged_log, {a1, MakeAlert(2, 99.0, "forged two")});
  const std::vector<std::uint8_t> forged_anchor =
      ReadFileBytes(surveillance::DefaultAnchorPath(forged_log));
  WriteFileBytes(AnchorPath(), forged_anchor);

  const VerifyResult result = VerifyAuditLog(LogPath());
  EXPECT_EQ(result.status, VerifyStatus::kAnchorMismatch) << result.message;
  EXPECT_EQ(result.record_count, 3u);

  AuditLogWriter writer;
  std::string error;
  EXPECT_FALSE(writer.Open(LogPath(), &error));
  EXPECT_FALSE(error.empty());
  EXPECT_FALSE(writer.is_open());
}

TEST_F(AuditLogTest, OpenRefusesMissingLogWhenAnchorHasRecords) {
  WriteLog(LogPath(), {MakeAlert(1, 1.0, "one")});
  ASSERT_TRUE(fs::exists(AnchorPath()));
  fs::remove(LogPath());
  ASSERT_FALSE(fs::exists(LogPath()));

  AuditLogWriter writer;
  std::string error;
  EXPECT_FALSE(writer.Open(LogPath(), &error));
  EXPECT_FALSE(error.empty());
  EXPECT_FALSE(writer.is_open());
  EXPECT_FALSE(fs::exists(LogPath()));
}

TEST_F(AuditLogTest, OpenWhenAlreadyOpenFailsAndPreservesHandle) {
  const AlertEvent a1 = MakeAlert(1, 1.0, "one");
  const AlertEvent a2 = MakeAlert(2, 2.0, "two");
  AuditLogWriter writer;
  std::string error;
  ASSERT_TRUE(writer.Open(LogPath(), &error)) << error;
  ASSERT_TRUE(writer.Append(a1)) << writer.last_error();

  std::string reopen_error;
  EXPECT_FALSE(writer.Open(LogPath(), &reopen_error));
  EXPECT_FALSE(reopen_error.empty());
  EXPECT_TRUE(writer.is_open());
  EXPECT_EQ(writer.record_count(), 1u);
  EXPECT_EQ(writer.log_path(), LogPath());
  EXPECT_EQ(writer.anchor_path(), AnchorPath());

  ASSERT_TRUE(writer.Append(a2)) << writer.last_error();
  ASSERT_TRUE(writer.Close(&error)) << error;
  const VerifyResult result = VerifyAuditLog(LogPath());
  ASSERT_EQ(result.status, VerifyStatus::kOk) << result.message;
  EXPECT_EQ(result.record_count, 2u);
}

TEST_F(AuditLogTest, ReadAuditLogClearsOutputOnFailure) {
  std::vector<AlertEvent> out{MakeAlert(1, 1.0, "stale")};
  const VerifyResult result = ReadAuditLog(dir_ / "missing.log", out);
  EXPECT_NE(result.status, VerifyStatus::kOk);
  EXPECT_TRUE(out.empty());
}

}  // namespace
