#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "raftkv/common/slice.h"
#include "raftkv/common/status.h"
#include "raftkv/storage/lsm_tree.h"
#include "raftkv/storage/sstable.h"
#include "raftkv/storage/ts_block.h"
#include "raftkv/storage/ts_key_codec.h"
#include "raftkv/storage/version_set.h"

namespace raftkv {
namespace {

using Clock = std::chrono::steady_clock;

constexpr uint64_t kPrngSeed = 20261225ULL;
constexpr uint64_t kBaseTsNs = 1700000000001000000ULL;
constexpr uint64_t kTickIntervalNs = 1000000ULL;
constexpr uint32_t kSymbolCount = 8;

// 临时目录 RAII：析构时递归清理。
class TempDir {
 public:
  TempDir() {
    char pattern[] = "/tmp/raftkv-ts-compare-XXXXXX";
    const char* created = ::mkdtemp(pattern);
    if (created == nullptr) {
      throw std::runtime_error("mkdtemp failed");
    }
    path_ = created;
  }

  ~TempDir() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }

  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  std::string Path(const std::string& name) const {
    return path_ + "/" + name;
  }

 private:
  std::string path_;
};

std::string FormatFixed(double value, int precision) {
  std::ostringstream out;
  out.setf(std::ios::fixed);
  out.precision(precision);
  out << value;
  return out.str();
}

// 单条模拟行情 Tick 及两种 Key 编码所需的派生字段。
struct TickRecord {
  uint32_t symbol = 0;
  uint64_t ts_ns = 0;
  uint64_t seq = 0;
  TickValue tick;
  TsKey ts_key;
  InternalKey key;
  std::string value;
};

// 模拟 FeedHub 的原始文本 KV 记录。
struct RawTextRecord {
  InternalKey key;
  std::string value;
};

// 确定性生成多标的、小幅价格波动、重复报价、累计成交量与单调时间戳的 Tick。
std::vector<TickRecord> GenerateTicks(uint32_t symbols,
                                      uint64_t ticks_per_symbol,
                                      uint64_t seed) {
  const uint64_t total =
      static_cast<uint64_t>(symbols) * ticks_per_symbol;
  std::vector<TickRecord> records;
  records.reserve(static_cast<size_t>(total));

  std::mt19937_64 rng(seed);
  std::vector<int64_t> price_cents(symbols, 0);
  std::vector<int64_t> volume(symbols, 0);
  for (uint32_t symbol = 0; symbol < symbols; ++symbol) {
    price_cents[symbol] =
        1000 + static_cast<int64_t>(symbol) * 100;
    volume[symbol] =
        10000 + static_cast<int64_t>(symbol) * 1000;
  }

  for (uint64_t time_index = 0; time_index < ticks_per_symbol;
       ++time_index) {
    for (uint32_t symbol = 0; symbol < symbols; ++symbol) {
      const uint64_t roll = rng() % 10;
      int64_t delta_cents = 0;
      if (roll < 5) {
        // 50% 概率维持原价，模拟重复报价。
        delta_cents = 0;
      } else if (roll < 8) {
        delta_cents = 1;
      } else {
        delta_cents = -1;
      }
      if (price_cents[symbol] + delta_cents < 5) {
        delta_cents = 0;
      }
      price_cents[symbol] += delta_cents;
      // 成交量单调递增，模拟累计成交量。
      volume[symbol] += 1 + static_cast<int64_t>(rng() % 50);

      TickValue tick;
      tick.price =
          static_cast<double>(price_cents[symbol]) / 100.0;
      tick.bid =
          static_cast<double>(price_cents[symbol] * 2 - 1) / 200.0;
      tick.ask =
          static_cast<double>(price_cents[symbol] * 2 + 1) / 200.0;
      tick.volume = volume[symbol];

      const uint64_t seq =
          time_index * static_cast<uint64_t>(symbols) + symbol + 1;
      TsKey ts_key;
      ts_key.symbol_id = symbol;
      ts_key.bucket_ts_ns =
          kBaseTsNs + time_index * kTickIntervalNs;
      ts_key.seq = seq;

      TickRecord record;
      record.symbol = symbol;
      record.ts_ns = ts_key.bucket_ts_ns;
      record.seq = seq;
      record.tick = tick;
      record.ts_key = ts_key;
      record.key.user_key = EncodeTsKey(ts_key);
      record.key.sequence = seq;
      record.key.type = ValueType::kValue;
      record.value = EncodeTickValue(tick);
      records.push_back(std::move(record));
    }
  }

  std::sort(records.begin(), records.end(),
            [](const TickRecord& lhs, const TickRecord& rhs) {
              return CompareInternalKeys(lhs.key, rhs.key) < 0;
            });
  return records;
}

uint64_t DoubleBits(double value) {
  uint64_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  return bits;
}

// 按位比较 TickValue 全部字段，确保往返完全无损。
void ExpectTickBitsEqual(const TickValue& actual,
                         const TickValue& expected) {
  EXPECT_EQ(DoubleBits(actual.price), DoubleBits(expected.price));
  EXPECT_EQ(DoubleBits(actual.bid), DoubleBits(expected.bid));
  EXPECT_EQ(DoubleBits(actual.ask), DoubleBits(expected.ask));
  EXPECT_EQ(actual.volume, expected.volume);
}

// 构造人类可读 Key + JSON 文本值的 FeedHub 风格原始 KV 记录。
std::vector<RawTextRecord> BuildRawTextRecords(
    const std::vector<TickRecord>& records) {
  std::vector<RawTextRecord> raw_records;
  raw_records.reserve(records.size());
  for (const TickRecord& record : records) {
    char key_buffer[96];
    const int key_len = std::snprintf(
        key_buffer, sizeof(key_buffer),
        "feed:SYM%04u:ts=%019llu:seq=%06llu",
        static_cast<unsigned>(record.symbol + 1),
        static_cast<unsigned long long>(record.ts_ns),
        static_cast<unsigned long long>(record.seq));
    if (key_len <= 0 ||
        static_cast<size_t>(key_len) >= sizeof(key_buffer)) {
      throw std::runtime_error("raw key buffer too small");
    }

    char value_buffer[256];
    const int value_len = std::snprintf(
        value_buffer, sizeof(value_buffer),
        "{\"symbol\":\"SYM%04u\",\"ts\":%019llu,"
        "\"seq\":%06llu,\"price\":%.4f,\"bid\":%.4f,"
        "\"ask\":%.4f,\"volume\":%lld}",
        static_cast<unsigned>(record.symbol + 1),
        static_cast<unsigned long long>(record.ts_ns),
        static_cast<unsigned long long>(record.seq),
        record.tick.price, record.tick.bid, record.tick.ask,
        static_cast<long long>(record.tick.volume));
    if (value_len <= 0 ||
        static_cast<size_t>(value_len) >= sizeof(value_buffer)) {
      throw std::runtime_error("raw value buffer too small");
    }

    RawTextRecord raw;
    raw.key.user_key.assign(key_buffer, static_cast<size_t>(key_len));
    raw.key.sequence = record.seq;
    raw.key.type = ValueType::kValue;
    raw.value.assign(value_buffer, static_cast<size_t>(value_len));
    raw_records.push_back(std::move(raw));
  }

  std::sort(raw_records.begin(), raw_records.end(),
            [](const RawTextRecord& lhs, const RawTextRecord& rhs) {
              return CompareInternalKeys(lhs.key, rhs.key) < 0;
            });
  return raw_records;
}

Status BuildBinarySSTable(const std::string& path,
                          const SSTableBuilderOptions& options,
                          const std::vector<TickRecord>& records) {
  SSTableBuilder builder(path, options);
  for (const TickRecord& record : records) {
    const Status status =
        builder.Add(record.key, Slice(record.value));
    if (!status.ok()) {
      return status;
    }
  }
  return builder.Finish();
}

Status BuildRawSSTable(const std::string& path,
                        const SSTableBuilderOptions& options,
                        const std::vector<RawTextRecord>& records) {
  SSTableBuilder builder(path, options);
  for (const RawTextRecord& record : records) {
    const Status status =
        builder.Add(record.key, Slice(record.value));
    if (!status.ok()) {
      return status;
    }
  }
  return builder.Finish();
}

uint64_t FileSizeBytes(const std::string& path) {
  std::error_code error;
  const uintmax_t size =
      std::filesystem::file_size(path, error);
  EXPECT_FALSE(static_cast<bool>(error))
      << "stat " << path << ": " << error.message();
  return error ? 0U : static_cast<uint64_t>(size);
}

// 逐条迭代校验二进制 Value SSTable 的格式版本、时间元数据与位级往返。
void VerifyBinaryTable(const std::string& path,
                       const std::vector<TickRecord>& records,
                       uint32_t expected_format_version,
                       bool expect_time_meta) {
  std::unique_ptr<SSTableReader> reader;
  const Status open_status =
      SSTableReader::Open(path, nullptr, &reader);
  ASSERT_TRUE(open_status.ok()) << open_status.ToString();
  EXPECT_EQ(reader->format_version(), expected_format_version);
  EXPECT_EQ(reader->time_meta().has_time_meta, expect_time_meta);
  ASSERT_EQ(reader->EntryCount(),
            static_cast<uint64_t>(records.size()));

  std::unique_ptr<StorageIterator> iterator =
      reader->NewIterator();
  ASSERT_NE(iterator, nullptr);
  iterator->SeekToFirst();

  for (size_t index = 0; index < records.size(); ++index) {
    ASSERT_TRUE(iterator->Valid()) << "truncated at " << index;
    ASSERT_TRUE(iterator->status().ok())
        << iterator->status().ToString();

    const TickRecord& expected = records[index];
    EXPECT_EQ(iterator->key().user_key, expected.key.user_key);
    EXPECT_EQ(iterator->key().sequence, expected.key.sequence);
    EXPECT_EQ(static_cast<uint8_t>(iterator->key().type),
              static_cast<uint8_t>(ValueType::kValue));

    TsKey decoded_key;
    const Status key_status =
        DecodeTsKey(Slice(iterator->key().user_key), &decoded_key);
    ASSERT_TRUE(key_status.ok()) << key_status.ToString();
    EXPECT_EQ(decoded_key.symbol_id, expected.ts_key.symbol_id);
    EXPECT_EQ(decoded_key.bucket_ts_ns,
              expected.ts_key.bucket_ts_ns);
    EXPECT_EQ(decoded_key.seq, expected.ts_key.seq);

    TickValue decoded_tick;
    const Status value_status =
        DecodeTickValue(iterator->value(), &decoded_tick);
    ASSERT_TRUE(value_status.ok()) << value_status.ToString();
    ExpectTickBitsEqual(decoded_tick, expected.tick);

    iterator->Next();
  }
  EXPECT_FALSE(iterator->Valid());
  EXPECT_TRUE(iterator->status().ok());
}

// 逐条迭代校验原始文本 SSTable 的格式版本与 Key/Value 完全一致。
void VerifyRawTable(const std::string& path,
                    const std::vector<RawTextRecord>& records,
                    uint32_t expected_format_version) {
  std::unique_ptr<SSTableReader> reader;
  const Status open_status =
      SSTableReader::Open(path, nullptr, &reader);
  ASSERT_TRUE(open_status.ok()) << open_status.ToString();
  EXPECT_EQ(reader->format_version(), expected_format_version);
  ASSERT_EQ(reader->EntryCount(),
            static_cast<uint64_t>(records.size()));

  std::unique_ptr<StorageIterator> iterator =
      reader->NewIterator();
  ASSERT_NE(iterator, nullptr);
  iterator->SeekToFirst();

  for (size_t index = 0; index < records.size(); ++index) {
    ASSERT_TRUE(iterator->Valid()) << "truncated at " << index;
    ASSERT_TRUE(iterator->status().ok())
        << iterator->status().ToString();
    const RawTextRecord& expected = records[index];
    EXPECT_EQ(iterator->key().user_key, expected.key.user_key);
    EXPECT_EQ(iterator->key().sequence, expected.key.sequence);
    EXPECT_EQ(iterator->value().ToString(), expected.value);
    iterator->Next();
  }
  EXPECT_FALSE(iterator->Valid());
  EXPECT_TRUE(iterator->status().ok());
}

struct ScanMeasurement {
  uint64_t files_scanned = 0;
  uint64_t key_pruned = 0;
  uint64_t time_pruned = 0;
  double avg_us = 0.0;
  std::vector<std::pair<std::string, std::string>> rows;
};

// 先预热再重复执行同一扫描窗口，累计剪枝计数与平均延迟。
ScanMeasurement RunScanIterations(
    LSMTree* tree, const std::string& start_key,
    const std::string& end_key, size_t limit,
    uint64_t warmups, uint64_t iterations) {
  ScanMeasurement measurement;
  for (uint64_t i = 0; i < warmups; ++i) {
    std::vector<std::pair<std::string, std::string>> ignored;
    const Status status =
        tree->Scan(start_key, end_key, limit, &ignored);
    EXPECT_TRUE(status.ok()) << status.ToString();
    if (!status.ok()) {
      return measurement;
    }
  }

  const LSMTreeReadStats before = tree->ReadStats();
  const Clock::time_point begin = Clock::now();
  for (uint64_t i = 0; i < iterations; ++i) {
    const Status status =
        tree->Scan(start_key, end_key, limit, &measurement.rows);
    EXPECT_TRUE(status.ok()) << status.ToString();
    if (!status.ok()) {
      return measurement;
    }
  }
  const Clock::time_point end = Clock::now();
  const LSMTreeReadStats after = tree->ReadStats();
  measurement.files_scanned =
      after.files_scanned - before.files_scanned;
  measurement.key_pruned =
      after.files_pruned_by_key - before.files_pruned_by_key;
  measurement.time_pruned =
      after.files_pruned_by_time - before.files_pruned_by_time;
  measurement.avg_us =
      std::chrono::duration<double, std::micro>(end - begin)
          .count() /
      static_cast<double>(iterations);
  return measurement;
}

TEST(TsCompareTest, CompressesSimulatedFeedHubTicksVsRawKv) {
  TempDir temp;
  constexpr uint64_t kTicksPerSymbol = 1000;
  const std::vector<TickRecord> records =
      GenerateTicks(kSymbolCount, kTicksPerSymbol, kPrngSeed);
  ASSERT_EQ(records.size(), 8000U);
  const std::vector<RawTextRecord> raw_records =
      BuildRawTextRecords(records);

  SSTableBuilderOptions raw_options;
  raw_options.enable_bloom_filter = true;
  raw_options.block_size = kSSTableBlockSize;
  raw_options.format_version = 1;
  raw_options.compression = BlockCompressionType::kNone;
  raw_options.enable_ts_columnar = false;
  raw_options.ts_key_prefix =
      std::string(kDefaultTsKeyPrefix);

  SSTableBuilderOptions binary_v1_options = raw_options;

  SSTableBuilderOptions v2_options = raw_options;
  v2_options.format_version = 2;
  v2_options.compression = BlockCompressionType::kMiniLz4;
  v2_options.enable_ts_columnar = true;

  const std::string raw_path = temp.Path("raw_text_kv.sst");
  const std::string binary_v1_path =
      temp.Path("binary_v1_none.sst");
  const std::string v2_path = temp.Path("v2_columnar.sst");

  const Status raw_status =
      BuildRawSSTable(raw_path, raw_options, raw_records);
  ASSERT_TRUE(raw_status.ok()) << raw_status.ToString();
  const Status binary_status =
      BuildBinarySSTable(binary_v1_path, binary_v1_options, records);
  ASSERT_TRUE(binary_status.ok()) << binary_status.ToString();
  const Status v2_status =
      BuildBinarySSTable(v2_path, v2_options, records);
  ASSERT_TRUE(v2_status.ok()) << v2_status.ToString();

  // 三种格式都必须完整无损还原相同条目数。
  VerifyRawTable(raw_path, raw_records, 1);
  VerifyBinaryTable(binary_v1_path, records, 1, false);
  VerifyBinaryTable(v2_path, records, 2, true);

  const uint64_t raw_text_bytes = FileSizeBytes(raw_path);
  const uint64_t binary_v1_bytes = FileSizeBytes(binary_v1_path);
  const uint64_t v2_columnar_bytes = FileSizeBytes(v2_path);
  ASSERT_GT(v2_columnar_bytes, 0U);

  const double ratio_vs_binary =
      static_cast<double>(binary_v1_bytes) /
      static_cast<double>(v2_columnar_bytes);
  const double ratio_vs_raw =
      static_cast<double>(raw_text_bytes) /
      static_cast<double>(v2_columnar_bytes);
  const double bytes_per_tick =
      static_cast<double>(v2_columnar_bytes) /
      static_cast<double>(records.size());

  EXPECT_LT(v2_columnar_bytes, binary_v1_bytes);
  EXPECT_LT(binary_v1_bytes, raw_text_bytes);
  EXPECT_GE(ratio_vs_binary, 2.0);
  EXPECT_GE(ratio_vs_raw, 3.0);

  std::cout << "[F4.1] ticks=" << records.size()
            << " raw_text_kv=" << raw_text_bytes << "B"
            << " binary_v1_none=" << binary_v1_bytes << "B"
            << " v2_columnar=" << v2_columnar_bytes << "B"
            << " bytes/tick=" << FormatFixed(bytes_per_tick, 2)
            << " ratio_vs_binary="
            << FormatFixed(ratio_vs_binary, 2) << "x"
            << " ratio_vs_raw=" << FormatFixed(ratio_vs_raw, 2)
            << "x\n";

  RecordProperty("entry_count", std::to_string(records.size()));
  RecordProperty("raw_text_kv_bytes",
                 std::to_string(raw_text_bytes));
  RecordProperty("binary_v1_none_bytes",
                 std::to_string(binary_v1_bytes));
  RecordProperty("v2_columnar_bytes",
                 std::to_string(v2_columnar_bytes));
  RecordProperty("ratio_vs_binary_v1",
                 FormatFixed(ratio_vs_binary, 3));
  RecordProperty("ratio_vs_raw_text",
                 FormatFixed(ratio_vs_raw, 3));
}

TEST(TsCompareTest, PrunedSingleSymbolScanReadsFewerFilesAndIsFaster) {
  TempDir temp;
  constexpr uint64_t kTicksPerSymbol = 250;
  constexpr uint32_t kSymGroups = 2;
  constexpr uint64_t kWindowsPerGroup = 4;
  constexpr uint32_t kSymbolSplit = kSymbolCount / 2;
  constexpr size_t kFileCount =
      static_cast<size_t>(kSymGroups * kWindowsPerGroup);

  const std::vector<TickRecord> records = GenerateTicks(
      kSymbolCount, kTicksPerSymbol, kPrngSeed ^ 0x5A5AULL);
  ASSERT_EQ(records.size(), 2000U);

  uint64_t min_ts = std::numeric_limits<uint64_t>::max();
  uint64_t max_ts = 0;
  uint64_t max_sequence = 0;
  for (const TickRecord& record : records) {
    min_ts = std::min(min_ts, record.ts_ns);
    max_ts = std::max(max_ts, record.ts_ns);
    max_sequence = std::max(max_sequence, record.key.sequence);
  }
  const uint64_t total_slots =
      (max_ts - min_ts) / kTickIntervalNs + 1;

  // 按 2 标的组 × 4 时间窗拆分为 8 个多标的 v2 SSTable。
  std::vector<std::vector<const TickRecord*>> buckets(kFileCount);
  for (const TickRecord& record : records) {
    const uint32_t group =
        record.symbol >= kSymbolSplit ? 1U : 0U;
    const uint64_t slot =
        (record.ts_ns - min_ts) / kTickIntervalNs;
    uint64_t window = (slot * kWindowsPerGroup) / total_slots;
    if (window >= kWindowsPerGroup) {
      window = kWindowsPerGroup - 1;
    }
    const size_t file_index =
        static_cast<size_t>(group) +
        static_cast<size_t>(window) * kSymGroups;
    buckets[file_index].push_back(&record);
  }

  VersionSetOptions version_options;
  version_options.sstable_options.format_version = 2;
  version_options.sstable_options.compression =
      BlockCompressionType::kMiniLz4;
  version_options.sstable_options.enable_ts_columnar = true;
  version_options.sstable_options.block_size = kSSTableBlockSize;
  version_options.sstable_options.enable_bloom_filter = true;
  version_options.sstable_options.ts_key_prefix =
      std::string(kDefaultTsKeyPrefix);

  const std::string db_path = temp.Path("scan-db");
  std::unique_ptr<VersionSet> versions;
  Status status =
      VersionSet::Open(db_path, version_options, &versions);
  ASSERT_TRUE(status.ok()) << status.ToString();

  VersionEdit edit;
  for (size_t file_index = 0; file_index < buckets.size();
       ++file_index) {
    const std::vector<const TickRecord*>& bucket =
        buckets[file_index];
    ASSERT_FALSE(bucket.empty());
    uint64_t file_number = 0;
    status = versions->NewFileNumber(&file_number);
    ASSERT_TRUE(status.ok()) << status.ToString();
    const std::string path =
        versions->TableFileName(file_number);
    SSTableBuilder builder(path, version_options.sstable_options);
    for (const TickRecord* record : bucket) {
      status = builder.Add(record->key, Slice(record->value));
      ASSERT_TRUE(status.ok()) << status.ToString();
    }
    status = builder.Finish();
    ASSERT_TRUE(status.ok()) << status.ToString();

    std::unique_ptr<SSTableReader> reader;
    status = SSTableReader::Open(path, nullptr, &reader);
    ASSERT_TRUE(status.ok()) << status.ToString();
    const SSTableTimeMeta& time_meta = reader->time_meta();
    ASSERT_TRUE(time_meta.has_time_meta);
    reader.reset();

    FileMetaData metadata;
    metadata.file_number = file_number;
    metadata.file_size = FileSizeBytes(path);
    metadata.smallest_key = bucket.front()->key.user_key;
    metadata.largest_key = bucket.back()->key.user_key;
    metadata.has_time_meta = time_meta.has_time_meta;
    metadata.min_ts_ns = time_meta.min_ts_ns;
    metadata.max_ts_ns = time_meta.max_ts_ns;
    metadata.min_symbol = time_meta.min_symbol;
    metadata.max_symbol = time_meta.max_symbol;
    metadata.tier = time_meta.tier;
    edit.added_files.push_back(
        FileAddition{0, std::move(metadata)});
  }
  edit.has_last_sequence = true;
  edit.last_sequence = max_sequence;
  status = versions->LogAndApply(std::move(edit));
  ASSERT_TRUE(status.ok()) << status.ToString();
  versions.reset();

  LSMTOptions lsm_options;
  lsm_options.sstable_format_version = 2;
  lsm_options.memtable_size_limit = 256U * 1024U;
  lsm_options.sstable_block_size = kSSTableBlockSize;
  std::unique_ptr<LSMTree> tree;
  status = LSMTree::Open(db_path, lsm_options, &tree);
  ASSERT_TRUE(status.ok()) << status.ToString();

  // 窄窗口位于最后一个时间窗内且限定 symbol 0。
  const uint64_t narrow_start_slot =
      (total_slots * 3) / 4 + 5;
  const uint64_t narrow_end_slot =
      std::min(total_slots,
               narrow_start_slot + total_slots / 8);
  ASSERT_LT(narrow_start_slot, narrow_end_slot);
  const uint64_t narrow_start_ts =
      min_ts + narrow_start_slot * kTickIntervalNs;
  const uint64_t narrow_end_ts =
      min_ts + narrow_end_slot * kTickIntervalNs;

  const std::string narrow_start =
      EncodeTsKey(TsKey{0, narrow_start_ts, 0});
  const std::string narrow_end =
      EncodeTsKey(TsKey{0, narrow_end_ts, 0});
  const std::string wide_start = EncodeTsKey(TsKey{0, 0, 0});
  std::string wide_end;
  ASSERT_TRUE(EncodeTsSymbolUpperBound(
      Slice(kDefaultTsKeyPrefix), kSymbolCount - 1, &wide_end));

  std::vector<std::pair<std::string, std::string>> expected_narrow;
  std::vector<std::pair<std::string, std::string>> expected_wide;
  expected_wide.reserve(records.size());
  for (const TickRecord& record : records) {
    expected_wide.emplace_back(record.key.user_key, record.value);
    if (record.symbol == 0 &&
        record.ts_ns >= narrow_start_ts &&
        record.ts_ns < narrow_end_ts) {
      expected_narrow.emplace_back(
          record.key.user_key, record.value);
    }
  }
  ASSERT_FALSE(expected_narrow.empty());

  constexpr uint64_t kWarmups = 2;
  constexpr uint64_t kIterations = 20;
  const size_t limit = records.size();

  const ScanMeasurement narrow = RunScanIterations(
      tree.get(), narrow_start, narrow_end, limit,
      kWarmups, kIterations);
  const ScanMeasurement wide = RunScanIterations(
      tree.get(), wide_start, wide_end, limit,
      kWarmups, kIterations);

  EXPECT_EQ(narrow.rows, expected_narrow);
  EXPECT_EQ(wide.rows, expected_wide);
  EXPECT_EQ(narrow.files_scanned, kIterations);
  EXPECT_EQ(wide.files_scanned, kIterations * kFileCount);
  EXPECT_EQ(narrow.key_pruned, kIterations * 4ULL);
  EXPECT_EQ(narrow.time_pruned, kIterations * 3ULL);
  EXPECT_LT(narrow.files_scanned, wide.files_scanned);
  EXPECT_GT(narrow.key_pruned, 0U);
  EXPECT_GT(narrow.time_pruned, 0U);
  EXPECT_GT(narrow.avg_us, 0.0);
  EXPECT_GT(wide.avg_us, 0.0);

  const uint64_t narrow_scanned_per_scan =
      narrow.files_scanned / kIterations;
  const uint64_t wide_scanned_per_scan =
      wide.files_scanned / kIterations;
  std::cout << "[F4.1] scan narrow: files_scanned="
            << narrow_scanned_per_scan
            << " key_pruned=" << narrow.key_pruned / kIterations
            << " time_pruned=" << narrow.time_pruned / kIterations
            << " rows=" << narrow.rows.size()
            << " avg_us=" << FormatFixed(narrow.avg_us, 2)
            << "; wide: files_scanned="
            << wide_scanned_per_scan
            << " rows=" << wide.rows.size()
            << " avg_us=" << FormatFixed(wide.avg_us, 2) << "\n";

  RecordProperty("narrow_files_scanned_per_scan",
                 std::to_string(narrow_scanned_per_scan));
  RecordProperty("wide_files_scanned_per_scan",
                 std::to_string(wide_scanned_per_scan));
  RecordProperty("narrow_key_pruned_per_scan",
                 std::to_string(narrow.key_pruned / kIterations));
  RecordProperty("narrow_time_pruned_per_scan",
                 std::to_string(narrow.time_pruned / kIterations));
  RecordProperty("narrow_avg_us",
                 FormatFixed(narrow.avg_us, 3));
  RecordProperty("wide_avg_us",
                 FormatFixed(wide.avg_us, 3));
}

TEST(TsCompareTest, TieredColdStorageCompressesFeedHubTickWorkload) {
  TempDir temp;
  constexpr uint64_t kTicksPerSymbol = 32;
  const std::vector<TickRecord> records = GenerateTicks(
      kSymbolCount, kTicksPerSymbol, kPrngSeed ^ 0x7E11ULL);
  ASSERT_EQ(records.size(), 256U);

  LSMTOptions lsm_options;
  lsm_options.memtable_size_limit = 4U * 1024U * 1024U;
  lsm_options.sstable_block_size = kSSTableBlockSize;
  lsm_options.sstable_format_version = 2;
  lsm_options.enable_tiered_compaction = true;
  lsm_options.cold_tier_min_level = 1;
  lsm_options.cold_compression =
      BlockCompressionType::kMiniLz4;
  lsm_options.cold_enable_ts_columnar = true;

  VersionSetOptions version_options;
  version_options.sstable_options.format_version = 2;
  version_options.sstable_options.block_size = kSSTableBlockSize;
  version_options.sstable_options.enable_bloom_filter = true;
  version_options.sstable_options.ts_key_prefix =
      std::string(kDefaultTsKeyPrefix);
  version_options.enable_tiered_compaction = true;
  version_options.cold_tier_min_level = 1;
  version_options.cold_compression =
      BlockCompressionType::kMiniLz4;
  version_options.cold_enable_ts_columnar = true;

  // 热库：单次落盘仅产生 1 个 L0 文件，保持 tier=0 / kNone。
  const std::string hot_db = temp.Path("tiered-hot-db");
  std::unique_ptr<LSMTree> hot_tree;
  Status status = LSMTree::Open(hot_db, lsm_options, &hot_tree);
  ASSERT_TRUE(status.ok()) << status.ToString();
  for (const TickRecord& record : records) {
    status = hot_tree->Put(record.key.user_key, record.value);
    ASSERT_TRUE(status.ok()) << status.ToString();
  }
  status = hot_tree->CreateCheckpoint(temp.Path("tiered-hot-cp"));
  ASSERT_TRUE(status.ok()) << status.ToString();
  hot_tree.reset();

  std::unique_ptr<VersionSet> versions;
  status = VersionSet::Open(hot_db, version_options, &versions);
  ASSERT_TRUE(status.ok()) << status.ToString();
  VersionPtr hot_version = versions->CurrentVersion();
  ASSERT_NE(hot_version, nullptr);
  ASSERT_FALSE(hot_version->levels[0].empty());
  uint64_t hot_bytes = 0;
  for (uint32_t level = 0; level < kNumLevels; ++level) {
    for (const FileMetaData& metadata :
         hot_version->levels[level]) {
      if (level == 0) {
        EXPECT_EQ(metadata.tier, 0U);
        hot_bytes += metadata.file_size;
      } else {
        ADD_FAILURE() << "hot L0 tree has file at level "
                      << level;
      }
    }
  }
  versions.reset();
  ASSERT_GT(hot_bytes, 0U);

  // 冷库：4 次 checkpoint 触发 L0->L1 Compaction，冷层压缩为
  // tier=1 + MiniLz4 + TsColumnar。
  const std::string cold_db = temp.Path("tiered-cold-db");
  std::unique_ptr<LSMTree> cold_tree;
  status = LSMTree::Open(cold_db, lsm_options, &cold_tree);
  ASSERT_TRUE(status.ok()) << status.ToString();
  constexpr uint64_t kColdBatches = 4;
  for (uint64_t batch = 0; batch < kColdBatches; ++batch) {
    const size_t begin = static_cast<size_t>(
        (records.size() * batch) / kColdBatches);
    const size_t end = static_cast<size_t>(
        (records.size() * (batch + 1)) / kColdBatches);
    for (size_t i = begin; i < end; ++i) {
      status = cold_tree->Put(
          records[i].key.user_key, records[i].value);
      ASSERT_TRUE(status.ok()) << status.ToString();
    }
    status = cold_tree->CreateCheckpoint(
        temp.Path("tiered-cold-cp-" + std::to_string(batch)));
    ASSERT_TRUE(status.ok()) << status.ToString();
  }

  for (const TickRecord& record : records) {
    std::string value;
    status = cold_tree->Get(record.key.user_key, &value);
    ASSERT_TRUE(status.ok()) << status.ToString();
    EXPECT_EQ(value, record.value);
  }
  cold_tree.reset();

  status = VersionSet::Open(cold_db, version_options, &versions);
  ASSERT_TRUE(status.ok()) << status.ToString();
  VersionPtr cold_version = versions->CurrentVersion();
  ASSERT_NE(cold_version, nullptr);
  EXPECT_TRUE(cold_version->levels[0].empty());
  ASSERT_FALSE(cold_version->levels[1].empty());
  uint64_t cold_bytes = 0;
  for (uint32_t level = 0; level < kNumLevels; ++level) {
    for (const FileMetaData& metadata :
         cold_version->levels[level]) {
      if (level == 0) {
        ADD_FAILURE() << "cold compaction left file at L0";
      } else if (level == 1) {
        EXPECT_EQ(metadata.tier, 1U);
        EXPECT_TRUE(metadata.has_time_meta);
        cold_bytes += metadata.file_size;
      } else {
        ADD_FAILURE() << "unexpected file at cold level "
                      << level;
      }
    }
  }
  versions.reset();

  ASSERT_GT(cold_bytes, 0U);
  EXPECT_LT(cold_bytes, hot_bytes);
  const double ratio = static_cast<double>(hot_bytes) /
                       static_cast<double>(cold_bytes);
  std::cout << "[F4.1] tiered hot_l0=" << hot_bytes
            << "B cold_l1=" << cold_bytes << "B ratio="
            << FormatFixed(ratio, 2)
            << "x ticks=" << records.size() << "\n";

  RecordProperty("hot_l0_bytes", std::to_string(hot_bytes));
  RecordProperty("cold_l1_bytes", std::to_string(cold_bytes));
  RecordProperty("cold_compression_ratio",
                 FormatFixed(ratio, 3));
}

}  // namespace
}  // namespace raftkv
