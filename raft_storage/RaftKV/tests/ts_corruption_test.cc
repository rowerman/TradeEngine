#include "raftkv/storage/sstable.h"
#include "raftkv/storage/version_set.h"

#include <gtest/gtest.h>

#include <unistd.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "raftkv/common/coding.h"
#include "raftkv/common/crc32.h"
#include "raftkv/raft/snapshot_bundle.h"
#include "raftkv/storage/internal_key.h"
#include "raftkv/storage/memtable.h"
#include "raftkv/storage/ts_block.h"
#include "raftkv/storage/ts_key_codec.h"

namespace raftkv {
namespace {

namespace fs = std::filesystem;

class TempDir {
 public:
  TempDir() {
    char pattern[] = "/tmp/raftkv-ts-corruption-XXXXXX";
    const char* created = ::mkdtemp(pattern);
    if (created == nullptr) {
      throw std::runtime_error("mkdtemp failed");
    }
    path_ = created;
  }

  ~TempDir() {
    std::error_code error;
    fs::remove_all(path_, error);
  }

  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  const std::string& path() const { return path_; }

  std::string Path(const std::string& name) const {
    return path_ + "/" + name;
  }

 private:
  std::string path_;
};

bool WriteFile(const std::string& path, const std::string& data) {
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  if (!output.is_open()) {
    return false;
  }
  output.write(data.data(), static_cast<std::streamsize>(data.size()));
  return output.good();
}

std::string ReadFile(const std::string& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input.is_open()) {
    return std::string();
  }
  return std::string(
      std::istreambuf_iterator<char>(input),
      std::istreambuf_iterator<char>());
}

bool CopyDirectoryRecursive(const fs::path& source,
                            const fs::path& destination) {
  std::error_code error;
  fs::create_directories(destination, error);
  if (error) {
    return false;
  }
  for (fs::recursive_directory_iterator iterator(source, error), end;
       !error && iterator != end; iterator.increment(error)) {
    if (!iterator->is_regular_file()) {
      continue;
    }
    const fs::path relative =
        fs::relative(iterator->path(), source, error);
    if (error) {
      return false;
    }
    const fs::path target = destination / relative;
    fs::create_directories(target.parent_path(), error);
    if (error) {
      return false;
    }
    fs::copy_file(iterator->path(), target,
                  fs::copy_options::overwrite_existing, error);
    if (error) {
      return false;
    }
  }
  return !error;
}

std::string WithFlippedBit(std::string bytes, size_t offset,
                           uint8_t mask = 0x01U) {
  if (offset < bytes.size()) {
    const uint8_t original =
        static_cast<uint8_t>(static_cast<unsigned char>(bytes[offset]));
    bytes[offset] = static_cast<char>(original ^ mask);
  }
  return bytes;
}

struct TickRecordTest {
  std::string key;
  uint64_t sequence = 0;
  std::string value;
};

std::vector<TickRecordTest> GenerateTickRecords(size_t count,
                                                uint32_t symbols,
                                                uint64_t base_ts_ns) {
  std::vector<TickRecordTest> records;
  records.reserve(count);
  for (size_t index = 0; index < count; ++index) {
    const uint32_t symbol =
        static_cast<uint32_t>(index % symbols);
    const uint64_t ts_ns =
        base_ts_ns +
        static_cast<uint64_t>(index / symbols) * 1000000ULL +
        static_cast<uint64_t>(symbol) * 1000ULL;
    const uint64_t sequence =
        static_cast<uint64_t>(index) + 1ULL;

    TsKey ts_key;
    ts_key.symbol_id = symbol;
    ts_key.bucket_ts_ns = ts_ns;
    ts_key.seq = sequence;

    TickValue tick;
    tick.price =
        100.0 + static_cast<double>((index * 7U) % 100U) / 4.0;
    tick.bid = tick.price - 0.01;
    tick.ask = tick.price + 0.01;
    tick.volume = static_cast<int64_t>(1000 + index * 3U);

    TickRecordTest record;
    record.key = EncodeTsKey(ts_key);
    record.sequence = sequence;
    record.value = EncodeTickValue(tick);
    records.push_back(std::move(record));
  }
  std::sort(
      records.begin(), records.end(),
      [](const TickRecordTest& lhs, const TickRecordTest& rhs) {
        const InternalKey left{lhs.key, lhs.sequence, ValueType::kValue};
        const InternalKey right{rhs.key, rhs.sequence, ValueType::kValue};
        return CompareInternalKeys(left, right) < 0;
      });
  return records;
}

bool AddRecordsToMemTable(MemTable* table,
                          const std::vector<TickRecordTest>& records,
                          size_t begin,
                          size_t end) {
  if (table == nullptr || begin > end || end > records.size()) {
    return false;
  }
  std::vector<const TickRecordTest*> ordered;
  ordered.reserve(end - begin);
  for (size_t i = begin; i < end; ++i) {
    ordered.push_back(&records[i]);
  }
  std::sort(
      ordered.begin(), ordered.end(),
      [](const TickRecordTest* lhs, const TickRecordTest* rhs) {
        return lhs->sequence < rhs->sequence;
      });
  for (const TickRecordTest* record : ordered) {
    if (!table
             ->Add(record->sequence, ValueType::kValue,
                   Slice(record->key), Slice(record->value))
             .ok()) {
      return false;
    }
  }
  return true;
}

bool BuildV2TickSSTable(const std::string& path,
                        size_t record_count,
                        size_t block_size,
                        std::vector<TickRecordTest>* records_out) {
  std::vector<TickRecordTest> records =
      GenerateTickRecords(record_count, 4, 1700000000000000000ULL);
  SSTableBuilderOptions options;
  options.format_version = 2;
  options.compression = BlockCompressionType::kMiniLz4;
  options.enable_ts_columnar = true;
  options.block_size = block_size;
  SSTableBuilder builder(path, options);
  for (const TickRecordTest& record : records) {
    const InternalKey key{
        record.key, record.sequence, ValueType::kValue};
    if (!builder.Add(key, Slice(record.value)).ok()) {
      return false;
    }
  }
  if (!builder.Finish().ok()) {
    return false;
  }
  if (records_out != nullptr) {
    *records_out = std::move(records);
  }
  return true;
}

struct V2FooterFields {
  uint64_t filter_offset = 0;
  uint64_t filter_size = 0;
  uint64_t index_offset = 0;
  uint64_t index_size = 0;
  uint64_t entry_count = 0;
  uint64_t meta_offset = 0;
  uint64_t meta_size = 0;
};

bool ReadV2Footer(const std::string& file, V2FooterFields* footer) {
  if (file.size() < kSSTableFooterSizeV2) {
    return false;
  }
  const char* base =
      file.data() + file.size() - kSSTableFooterSizeV2;
  if (DecodeFixed64(base + 64) != kSSTableMagicV2) {
    return false;
  }
  footer->filter_offset = DecodeFixed64(base);
  footer->filter_size = DecodeFixed64(base + 8);
  footer->index_offset = DecodeFixed64(base + 16);
  footer->index_size = DecodeFixed64(base + 24);
  footer->entry_count = DecodeFixed64(base + 32);
  footer->meta_offset = DecodeFixed64(base + 40);
  footer->meta_size = DecodeFixed64(base + 48);
  return true;
}

struct IndexBlockInfo {
  std::string last_user_key;
  uint64_t block_offset = 0;
  uint32_t block_size = 0;
};

bool ParseV2Index(const std::string& file,
                  const V2FooterFields& footer,
                  std::vector<IndexBlockInfo>* entries) {
  if (footer.index_offset > file.size() ||
      footer.index_size > file.size() - footer.index_offset ||
      footer.index_size < kSSTableBlockTrailerSize) {
    return false;
  }
  const size_t block_offset =
      static_cast<size_t>(footer.index_offset);
  const size_t block_size =
      static_cast<size_t>(footer.index_size);
  const char* block = file.data() + block_offset;
  const uint32_t word =
      DecodeFixed32(block + block_size - kSSTableBlockTrailerSize);
  const uint32_t stored_size = word & 0x7FFFFFFFU;
  if ((word & 0x80000000U) != 0 ||
      stored_size != block_size - kSSTableBlockTrailerSize) {
    return false;
  }

  entries->clear();
  size_t position = 0;
  constexpr size_t kFixedSize =
      sizeof(uint32_t) + sizeof(uint64_t) + sizeof(uint8_t) +
      sizeof(uint64_t) + sizeof(uint32_t);
  while (position < stored_size) {
    if (stored_size - position < kFixedSize) {
      return false;
    }
    const char* data = block + position;
    const uint32_t key_size = DecodeFixed32(data);
    if (stored_size - position - kFixedSize < key_size) {
      return false;
    }
    const char* tail = data + sizeof(uint32_t) + key_size;
    IndexBlockInfo info;
    info.last_user_key.assign(data + sizeof(uint32_t), key_size);
    info.block_offset = DecodeFixed64(
        tail + sizeof(uint64_t) + sizeof(uint8_t));
    info.block_size = DecodeFixed32(
        tail + sizeof(uint64_t) + sizeof(uint8_t) + sizeof(uint64_t));
    entries->push_back(std::move(info));
    position += kFixedSize + key_size;
  }
  return true;
}

bool V2BlockIsCompressed(const std::string& file,
                         const IndexBlockInfo& block) {
  if (block.block_offset > file.size() ||
      block.block_size > file.size() - block.block_offset ||
      block.block_size < kSSTableBlockTrailerSize) {
    return false;
  }
  const size_t trailer_offset =
      static_cast<size_t>(block.block_offset) +
      block.block_size - kSSTableBlockTrailerSize;
  const uint32_t word = DecodeFixed32(file.data() + trailer_offset);
  return (word & 0x80000000U) != 0;
}

TEST(TsCorruptionTest,
     SSTableV2FooterBlockFlipAndTruncationSweep) {
  TempDir directory;
  const std::string base_path = directory.Path("valid.sst");
  std::vector<TickRecordTest> records;
  ASSERT_TRUE(
      BuildV2TickSSTable(base_path, 80, 1024, &records));
  const std::string original = ReadFile(base_path);
  ASSERT_FALSE(original.empty());

  V2FooterFields footer;
  ASSERT_TRUE(ReadV2Footer(original, &footer));
  ASSERT_GT(footer.meta_size, 0U);
  ASSERT_GT(footer.filter_size, 0U);

  std::vector<IndexBlockInfo> blocks;
  ASSERT_TRUE(ParseV2Index(original, footer, &blocks));
  ASSERT_GE(blocks.size(), 2U);
  bool any_compressed = false;
  for (const IndexBlockInfo& block : blocks) {
    if (V2BlockIsCompressed(original, block)) {
      any_compressed = true;
      break;
    }
  }
  EXPECT_TRUE(any_compressed);

  const size_t footer_offset =
      original.size() - kSSTableFooterSizeV2;

  std::unique_ptr<SSTableReader> reader;
  ASSERT_TRUE(SSTableReader::Open(base_path, nullptr, &reader).ok());
  EXPECT_EQ(reader->format_version(), 2U);
  reader.reset();

  // 末尾 72B Footer 逐字节单比特翻转。
  for (size_t offset = footer_offset;
       offset < original.size(); ++offset) {
    const std::string path = directory.Path("footer-flip.sst");
    ASSERT_TRUE(
        WriteFile(path, WithFlippedBit(original, offset)));
    reader.reset();
    const Status status =
        SSTableReader::Open(path, nullptr, &reader);
    EXPECT_EQ(status.code(), Code::kCorruption)
        << "footer byte " << (offset - footer_offset);
    EXPECT_EQ(reader, nullptr);
  }

  // 时间元数据块负载与 Trailer 单比特翻转。
  const size_t meta_offset =
      static_cast<size_t>(footer.meta_offset);
  const size_t meta_end =
      meta_offset + static_cast<size_t>(footer.meta_size);
  ASSERT_LE(meta_end, footer_offset);
  const size_t meta_positions[] = {
      meta_offset,
      meta_end - kSSTableBlockTrailerSize,
      meta_end - 1,
  };
  for (size_t offset : meta_positions) {
    const std::string path = directory.Path("meta-flip.sst");
    ASSERT_TRUE(
        WriteFile(path, WithFlippedBit(original, offset)));
    reader.reset();
    const Status status =
        SSTableReader::Open(path, nullptr, &reader);
    EXPECT_EQ(status.code(), Code::kCorruption)
        << "meta byte " << offset;
    EXPECT_EQ(reader, nullptr);
  }

  // 压缩/列式数据块负载与 Trailer 单比特翻转。
  auto expect_data_block_corruption =
      [&](const std::string& label, const IndexBlockInfo& block,
          size_t offset) {
        const std::string path = directory.Path("data-flip.sst");
        EXPECT_TRUE(
            WriteFile(path, WithFlippedBit(original, offset)));
        std::unique_ptr<SSTableReader> mutated_reader;
        const Status open_status =
            SSTableReader::Open(path, nullptr, &mutated_reader);
        if (!open_status.ok()) {
          EXPECT_EQ(open_status.code(), Code::kCorruption) << label;
          return;
        }
        EXPECT_EQ(mutated_reader->format_version(), 2U);
        SSTableLookupResult lookup;
        const Status get_status = mutated_reader->Get(
            Slice(block.last_user_key), &lookup);
        EXPECT_EQ(get_status.code(), Code::kCorruption)
            << label << " Get: " << get_status.ToString();
        auto iterator = mutated_reader->NewIterator();
        iterator->SeekToFirst();
        while (iterator->Valid()) {
          iterator->Next();
        }
        EXPECT_EQ(iterator->status().code(), Code::kCorruption)
            << label << " iter: " << iterator->status().ToString();
      };

  const IndexBlockInfo& first_block = blocks.front();
  const IndexBlockInfo& last_block = blocks.back();
  const size_t first_offset =
      static_cast<size_t>(first_block.block_offset);
  const size_t first_size =
      static_cast<size_t>(first_block.block_size);
  const size_t last_offset =
      static_cast<size_t>(last_block.block_offset);
  const size_t last_size =
      static_cast<size_t>(last_block.block_size);
  expect_data_block_corruption(
      "first-payload", first_block, first_offset + first_size / 2U);
  expect_data_block_corruption(
      "first-trailer-word", first_block,
      first_offset + first_size - kSSTableBlockTrailerSize);
  expect_data_block_corruption(
      "first-trailer-crc", first_block,
      first_offset + first_size - 1U);
  expect_data_block_corruption(
      "last-payload", last_block, last_offset + last_size / 2U);
  expect_data_block_corruption(
      "last-trailer-word", last_block,
      last_offset + last_size - kSSTableBlockTrailerSize);
  expect_data_block_corruption(
      "last-trailer-crc", last_block,
      last_offset + last_size - 1U);

  // 多偏移截断。
  const std::vector<std::pair<std::string, size_t>> truncations = {
      {"trunc-0", 0},
      {"trunc-7", 7},
      {"trunc-47", 47},
      {"trunc-71", 71},
      {"trunc-footer-minus-1", footer_offset - 1U},
      {"trunc-mid-data-block", first_offset + first_size / 2U},
      {"trunc-meta-plus-1", meta_offset + 1U},
  };
  for (const auto& truncation : truncations) {
    const std::string path =
        directory.Path(truncation.first + ".sst");
    ASSERT_TRUE(WriteFile(
        path, original.substr(0, truncation.second)));
    reader.reset();
    const Status status =
        SSTableReader::Open(path, nullptr, &reader);
    EXPECT_EQ(status.code(), Code::kCorruption)
        << truncation.first;
    EXPECT_EQ(reader, nullptr);
  }
}

TEST(TsCorruptionTest,
     SSTableV2RejectsDecompressionBombUncompressedSize) {
  TempDir directory;
  const std::string base_path = directory.Path("valid.sst");
  ASSERT_TRUE(
      BuildV2TickSSTable(base_path, 60, 1024, nullptr));
  const std::string original = ReadFile(base_path);
  ASSERT_FALSE(original.empty());

  V2FooterFields footer;
  ASSERT_TRUE(ReadV2Footer(original, &footer));
  std::vector<IndexBlockInfo> blocks;
  ASSERT_TRUE(ParseV2Index(original, footer, &blocks));
  ASSERT_FALSE(blocks.empty());

  const IndexBlockInfo first = blocks.front();
  ASSERT_GE(first.block_size,
            kSSTableBlockCompressionHeaderSize +
                kSSTableBlockTrailerSize);
  const size_t stored_size =
      first.block_size - kSSTableBlockTrailerSize;

  const uint32_t bomb_sizes[] = {
      static_cast<uint32_t>(kSSTableMaxBlockSize + 1U),
      std::numeric_limits<uint32_t>::max(),
  };
  for (uint32_t bomb_size : bomb_sizes) {
    // 保持块长度不变，重写 5B 压缩头、负载与合法 Crc32c Trailer。
    std::string bomb_block(
        static_cast<size_t>(first.block_size), '\0');
    bomb_block[0] = static_cast<char>(
        static_cast<uint8_t>(BlockCompressionType::kMiniLz4));
    EncodeFixed32(bomb_block.data() + 1, bomb_size);
    for (size_t i = kSSTableBlockCompressionHeaderSize;
         i < stored_size; ++i) {
      bomb_block[i] = static_cast<char>(0xA5);
    }
    const uint32_t word =
        0x80000000U | static_cast<uint32_t>(stored_size);
    EncodeFixed32(bomb_block.data() + stored_size, word);
    EncodeFixed32(
        bomb_block.data() + stored_size + sizeof(uint32_t),
        Crc32c(bomb_block.data(), stored_size));

    std::string mutated = original;
    std::memcpy(
        mutated.data() + static_cast<size_t>(first.block_offset),
        bomb_block.data(), bomb_block.size());
    const std::string path = directory.Path("bomb.sst");
    ASSERT_TRUE(WriteFile(path, mutated));

    std::unique_ptr<SSTableReader> reader;
    const Status open_status =
        SSTableReader::Open(path, nullptr, &reader);
    ASSERT_TRUE(open_status.ok()) << open_status.ToString();

    SSTableLookupResult result;
    const Status get_status =
        reader->Get(Slice(first.last_user_key), &result);
    EXPECT_EQ(get_status.code(), Code::kCorruption)
        << "bomb size " << bomb_size << ": "
        << get_status.ToString();

    auto iterator = reader->NewIterator();
    iterator->SeekToFirst();
    EXPECT_FALSE(iterator->status().ok());
    EXPECT_EQ(iterator->status().code(), Code::kCorruption)
        << "bomb size " << bomb_size;
    EXPECT_FALSE(iterator->Valid());
  }
}

TEST(TsCorruptionTest,
     ManifestV2SnapshotFlipTruncationAndCurrentCorruption) {
  TempDir directory;
  const std::string base_directory = directory.Path("base");
  VersionSetOptions options;
  options.sstable_options.format_version = 2;
  options.sstable_options.compression =
      BlockCompressionType::kMiniLz4;
  options.sstable_options.enable_ts_columnar = true;

  std::unique_ptr<VersionSet> versions;
  ASSERT_TRUE(
      VersionSet::Open(base_directory, options, &versions).ok());

  const std::vector<TickRecordTest> records =
      GenerateTickRecords(8, 2, 1700000000000000000ULL);
  auto memtable = std::make_shared<MemTable>();
  ASSERT_TRUE(
      AddRecordsToMemTable(memtable.get(), records, 0, records.size()));
  ASSERT_TRUE(
      versions
          ->MaybeScheduleFlush(FlushRequest{memtable, ""})
          .ok());
  ASSERT_TRUE(versions->WaitForBackgroundWork().ok());
  ASSERT_TRUE(versions->AdvanceTtlWatermark(123456789ULL).ok());
  ASSERT_TRUE(versions->WaitForBackgroundWork().ok());
  EXPECT_EQ(versions->TtlWatermarkNs(), 123456789ULL);
  versions.reset();

  const std::string current_path =
      base_directory + "/CURRENT";
  std::string current_contents = ReadFile(current_path);
  ASSERT_FALSE(current_contents.empty());
  ASSERT_EQ(current_contents.back(), '\n');
  current_contents.pop_back();
  const std::string manifest_name = current_contents;
  ASSERT_EQ(manifest_name.compare(0, 9, "MANIFEST-"), 0);

  const std::string manifest_path =
      base_directory + "/" + manifest_name;
  const std::string manifest = ReadFile(manifest_path);
  ASSERT_GT(manifest.size(), 16U);
  const uint32_t snapshot_size =
      DecodeFixed32(manifest.data());
  ASSERT_GT(snapshot_size, 0U);
  ASSERT_LE(
      static_cast<size_t>(snapshot_size) + 8U, manifest.size());
  ASSERT_EQ(
      static_cast<uint8_t>(
          static_cast<unsigned char>(manifest[8])),
      1U);

  auto expect_open_code =
      [&](const std::string& name,
          const std::string& manifest_mutation,
          const std::string& current_mutation,
          bool has_manifest_mutation,
          bool has_current_mutation,
          Code expected_code) {
        const std::string copy = directory.Path("copy-" + name);
        ASSERT_TRUE(
            CopyDirectoryRecursive(base_directory, copy));
        if (has_manifest_mutation) {
          ASSERT_TRUE(WriteFile(
              copy + "/" + manifest_name, manifest_mutation));
        }
        if (has_current_mutation) {
          ASSERT_TRUE(
              WriteFile(copy + "/CURRENT", current_mutation));
        }
        std::unique_ptr<VersionSet> opened;
        const Status status =
            VersionSet::Open(copy, options, &opened);
        EXPECT_EQ(status.code(), expected_code)
            << name << ": " << status.ToString();
        EXPECT_EQ(opened, nullptr);
      };

  // 活跃 MANIFEST 的 snapshot 帧头/CRC/负载单比特翻转。
  expect_open_code(
      "manifest-frame-size",
      WithFlippedBit(manifest, 3, 0x80U), std::string(), true,
      false, Code::kCorruption);
  expect_open_code(
      "manifest-frame-crc",
      WithFlippedBit(manifest, 4), std::string(), true, false,
      Code::kCorruption);
  expect_open_code(
      "manifest-payload-header",
      WithFlippedBit(manifest, 9), std::string(), true, false,
      Code::kCorruption);
  expect_open_code(
      "manifest-payload-mid",
      WithFlippedBit(
          manifest, 8U + static_cast<size_t>(snapshot_size) / 2U),
      std::string(), true, false, Code::kCorruption);

  // 截断在 snapshot 记录内部必须报错（不同于可忽略的尾部截断）。
  expect_open_code(
      "manifest-trunc-snapshot-mid",
      manifest.substr(
          0, 8U + static_cast<size_t>(snapshot_size) / 2U),
      std::string(), true, false, Code::kCorruption);
  expect_open_code(
      "manifest-trunc-header",
      manifest.substr(0, 1), std::string(), true, false,
      Code::kCorruption);

  // CURRENT 截断与内容损坏。
  expect_open_code(
      "current-empty", std::string(), std::string(), false, true,
      Code::kCorruption);
  expect_open_code(
      "current-truncated", std::string(),
      current_contents.substr(0, current_contents.size() / 2U),
      false, true, Code::kCorruption);
  expect_open_code(
      "current-garbage", std::string(), "not-a-manifest\n",
      false, true, Code::kCorruption);
  expect_open_code(
      "current-missing-manifest", std::string(),
      "MANIFEST-999999\n", false, true, Code::kIOError);
}

void AppendU8(std::string* output, uint8_t value) {
  output->push_back(static_cast<char>(value));
}

void AppendU32(std::string* output, uint32_t value) {
  char buffer[sizeof(uint32_t)];
  EncodeFixed32(buffer, value);
  output->append(buffer, sizeof(buffer));
}

void AppendU64(std::string* output, uint64_t value) {
  char buffer[sizeof(uint64_t)];
  EncodeFixed64(buffer, value);
  output->append(buffer, sizeof(buffer));
}

bool ReadU32At(const std::string& bytes, size_t offset,
               uint32_t* value) {
  if (offset > bytes.size() ||
      bytes.size() - offset < sizeof(uint32_t)) {
    return false;
  }
  *value = DecodeFixed32(bytes.data() + offset);
  return true;
}

bool ReadU64At(const std::string& bytes, size_t offset,
               uint64_t* value) {
  if (offset > bytes.size() ||
      bytes.size() - offset < sizeof(uint64_t)) {
    return false;
  }
  *value = DecodeFixed64(bytes.data() + offset);
  return true;
}

struct V2BundleLayout {
  size_t version_offset = 8;
  size_t compressed_header_offset = 0;
  size_t compressed_payload_offset = 0;
  size_t compressed_payload_size = 0;
  size_t compressed_crc_offset = 0;
  size_t file_crc_offset = 0;
  size_t footer_offset = 0;
  bool has_compressed_chunk = false;
  bool has_file_crc = false;
};

bool ParseV2BundleLayout(const std::string& bytes,
                         V2BundleLayout* layout) {
  if (bytes.size() < 16U ||
      bytes.compare(0, 8, "RFTSNP01") != 0) {
    return false;
  }
  uint32_t version = 0;
  uint32_t file_count = 0;
  if (!ReadU32At(bytes, 8, &version) || version != 2U ||
      !ReadU32At(bytes, 12, &file_count)) {
    return false;
  }
  size_t offset = 16;
  for (uint32_t file_index = 0; file_index < file_count;
       ++file_index) {
    uint32_t path_size = 0;
    if (!ReadU32At(bytes, offset, &path_size)) {
      return false;
    }
    offset += sizeof(uint32_t);
    if (path_size > bytes.size() - offset) {
      return false;
    }
    offset += path_size;
    uint64_t original_size = 0;
    uint32_t chunk_count = 0;
    if (!ReadU64At(bytes, offset, &original_size)) {
      return false;
    }
    (void)original_size;
    offset += sizeof(uint64_t);
    if (!ReadU32At(bytes, offset, &chunk_count)) {
      return false;
    }
    offset += sizeof(uint32_t);
    for (uint32_t chunk_index = 0; chunk_index < chunk_count;
         ++chunk_index) {
      const size_t header_offset = offset;
      if (offset >= bytes.size()) {
        return false;
      }
      const uint8_t codec =
          static_cast<uint8_t>(
              static_cast<unsigned char>(bytes[offset]));
      offset += 1;
      uint32_t raw_size = 0;
      uint32_t stored_size = 0;
      if (!ReadU32At(bytes, offset, &raw_size)) {
        return false;
      }
      (void)raw_size;
      offset += sizeof(uint32_t);
      if (!ReadU32At(bytes, offset, &stored_size)) {
        return false;
      }
      offset += sizeof(uint32_t);
      if (stored_size > bytes.size() - offset) {
        return false;
      }
      const size_t payload_offset = offset;
      offset += stored_size;
      if (offset > bytes.size() ||
          bytes.size() - offset < sizeof(uint32_t)) {
        return false;
      }
      const size_t crc_offset = offset;
      offset += sizeof(uint32_t);
      if (codec == 1U && !layout->has_compressed_chunk) {
        layout->has_compressed_chunk = true;
        layout->compressed_header_offset = header_offset;
        layout->compressed_payload_offset = payload_offset;
        layout->compressed_payload_size = stored_size;
        layout->compressed_crc_offset = crc_offset;
      }
    }
    if (!layout->has_file_crc) {
      layout->file_crc_offset = offset;
      layout->has_file_crc = true;
    }
    if (offset > bytes.size() ||
        bytes.size() - offset < sizeof(uint32_t)) {
      return false;
    }
    offset += sizeof(uint32_t);
  }
  layout->footer_offset = offset;
  if (bytes.size() - offset != 8U ||
      bytes.compare(offset, 8, "RFTSEND1") != 0) {
    return false;
  }
  return true;
}

void ExpectBundleCorruption(const fs::path& root,
                            const std::string& case_name,
                            const std::string& bytes,
                            int* counter) {
  const fs::path bundle = root / ("bundle-" + case_name);
  EXPECT_TRUE(WriteFile(bundle.string(), bytes))
      << case_name;

  uint64_t serialized_size = 0;
  const Status validate =
      ValidateSnapshotBundle(bundle.string(), &serialized_size);
  EXPECT_EQ(validate.code(), Code::kCorruption)
      << case_name << " validate: " << validate.ToString();

  const int index = (*counter)++;
  const fs::path dest_empty =
      root / ("dest-empty-" + std::to_string(index));
  std::error_code error;
  EXPECT_TRUE(fs::create_directories(dest_empty, error));
  if (error) {
    return;
  }
  const Status unpack_empty =
      UnpackSnapshotDirectory(bundle.string(), dest_empty.string());
  EXPECT_EQ(unpack_empty.code(), Code::kCorruption)
      << case_name << " empty-dest: " << unpack_empty.ToString();
  error.clear();
  const bool empty_after = fs::is_empty(dest_empty, error);
  EXPECT_EQ(error.value(), 0) << case_name;
  EXPECT_TRUE(empty_after) << case_name;

  const fs::path dest_missing =
      root / ("dest-missing-" + std::to_string(index));
  const Status unpack_missing = UnpackSnapshotDirectory(
      bundle.string(), dest_missing.string());
  EXPECT_EQ(unpack_missing.code(), Code::kCorruption)
      << case_name << " missing-dest: " << unpack_missing.ToString();
  EXPECT_FALSE(fs::exists(dest_missing)) << case_name;

  // 失败后不得遗留 staging 临时目录。
  const std::string staging_prefix =
      dest_empty.filename().string() + ".tmp.";
  error.clear();
  for (fs::directory_iterator iterator(root, error), end;
       !error && iterator != end; iterator.increment(error)) {
    const std::string name =
        iterator->path().filename().string();
    if (name.size() >= staging_prefix.size() &&
        name.compare(0, staging_prefix.size(), staging_prefix) ==
            0) {
      ADD_FAILURE() << case_name
                    << " left staging directory " << name;
    }
  }
  EXPECT_EQ(error.value(), 0) << case_name;
}

std::string BuildRawSizeBombBundle(uint32_t declared_raw_size) {
  std::string bundle;
  bundle.append("RFTSNP01", 8);
  AppendU32(&bundle, 2);
  AppendU32(&bundle, 1);
  const std::string path = "bomb.bin";
  AppendU32(&bundle, static_cast<uint32_t>(path.size()));
  bundle.append(path);
  AppendU64(&bundle, 1);
  AppendU32(&bundle, 1);
  AppendU8(&bundle, 1);
  AppendU32(&bundle, declared_raw_size);
  const std::string payload(16, '\x5A');
  AppendU32(&bundle, static_cast<uint32_t>(payload.size()));
  bundle.append(payload);
  AppendU32(
      &bundle,
      Crc32c(payload.data(), payload.size()));
  AppendU32(&bundle, 0);
  bundle.append("RFTSEND1", 8);
  return bundle;
}

TEST(TsCorruptionTest,
     SnapshotBundleV2FlipTruncationAndRawSizeBomb) {
  TempDir directory;
  const fs::path source = directory.Path("source");
  ASSERT_TRUE(fs::create_directories(source / "nested"));

  std::string repetitive;
  repetitive.reserve(150U * 1024U);
  while (repetitive.size() < 150U * 1024U) {
    repetitive +=
        "symbol=7,ts=1700000000000000000,price=100.25,"
        "bid=100.24,ask=100.26,volume=1000\n";
  }
  repetitive.resize(150U * 1024U);

  std::string binary(2048, '\0');
  uint32_t state = 0x12345678U;
  for (size_t i = 0; i < binary.size(); ++i) {
    state = state * 1664525U + 1013904223U;
    binary[i] = static_cast<char>((state >> 24U) & 0xFFU);
  }
  ASSERT_TRUE(WriteFile(
      (source / "a_repetitive.bin").string(), repetitive));
  ASSERT_TRUE(WriteFile(
      (source / "nested" / "blob.bin").string(), binary));

  const std::string bundle_path = directory.Path("valid.bundle");
  ASSERT_TRUE(
      PackSnapshotDirectory(source.string(), bundle_path).ok());
  const std::string original = ReadFile(bundle_path);
  ASSERT_FALSE(original.empty());
  uint64_t serialized_size = 0;
  ASSERT_TRUE(
      ValidateSnapshotBundle(bundle_path, &serialized_size).ok());
  EXPECT_EQ(serialized_size, original.size());

  V2BundleLayout layout;
  ASSERT_TRUE(ParseV2BundleLayout(original, &layout));
  ASSERT_TRUE(layout.has_compressed_chunk);
  ASSERT_TRUE(layout.has_file_crc);

  const fs::path cases = directory.Path("cases");
  ASSERT_TRUE(fs::create_directories(cases));
  int counter = 0;

  ExpectBundleCorruption(
      cases, "magic", WithFlippedBit(original, 0), &counter);
  ExpectBundleCorruption(
      cases, "version",
      WithFlippedBit(original, layout.version_offset), &counter);
  ExpectBundleCorruption(
      cases, "chunk-codec",
      WithFlippedBit(original,
                     layout.compressed_header_offset),
      &counter);
  ExpectBundleCorruption(
      cases, "chunk-raw-size",
      WithFlippedBit(original,
                     layout.compressed_header_offset + 1),
      &counter);
  ExpectBundleCorruption(
      cases, "chunk-payload",
      WithFlippedBit(
          original,
          layout.compressed_payload_offset +
              layout.compressed_payload_size / 2U),
      &counter);
  ExpectBundleCorruption(
      cases, "chunk-crc",
      WithFlippedBit(original, layout.compressed_crc_offset),
      &counter);
  ExpectBundleCorruption(
      cases, "file-crc",
      WithFlippedBit(original, layout.file_crc_offset),
      &counter);
  ExpectBundleCorruption(
      cases, "footer",
      WithFlippedBit(original, layout.footer_offset), &counter);

  // 多偏移截断。
  ExpectBundleCorruption(
      cases, "trunc-0", original.substr(0, 0), &counter);
  ExpectBundleCorruption(
      cases, "trunc-8", original.substr(0, 8), &counter);
  ExpectBundleCorruption(
      cases, "trunc-15", original.substr(0, 15), &counter);
  ExpectBundleCorruption(
      cases, "trunc-mid-chunk",
      original.substr(
          0,
          layout.compressed_payload_offset +
              layout.compressed_payload_size / 2U),
      &counter);
  ExpectBundleCorruption(
      cases, "trunc-size-minus-1",
      original.substr(0, original.size() - 1U), &counter);

  // 64KB 上限 +1 的解压炸弹块（chunk CRC 合法）。
  ExpectBundleCorruption(
      cases, "bomb-raw-size-64k-plus-1",
      BuildRawSizeBombBundle(
          static_cast<uint32_t>(64U * 1024U + 1U)),
      &counter);
  ExpectBundleCorruption(
      cases, "bomb-raw-size-max",
      BuildRawSizeBombBundle(
          std::numeric_limits<uint32_t>::max()),
      &counter);
}

bool BuildTickTable(uint64_t file_number,
                    const std::string& path,
                    const SSTableBuilderOptions& options,
                    const std::vector<TickRecordTest>& records,
                    size_t begin,
                    size_t end,
                    FileMetaData* metadata) {
  if (begin >= end || end > records.size() ||
      metadata == nullptr) {
    return false;
  }
  SSTableBuilder builder(path, options);
  for (size_t i = begin; i < end; ++i) {
    const InternalKey key{
        records[i].key, records[i].sequence, ValueType::kValue};
    if (!builder.Add(key, Slice(records[i].value)).ok()) {
      return false;
    }
  }
  if (!builder.Finish().ok()) {
    return false;
  }
  std::error_code error;
  const uintmax_t file_size = fs::file_size(path, error);
  if (error || file_size == 0) {
    return false;
  }

  FileMetaData meta;
  meta.file_number = file_number;
  meta.file_size = static_cast<uint64_t>(file_size);
  meta.smallest_key = records[begin].key;
  meta.largest_key = records[end - 1].key;
  if (options.format_version == 2 ||
      options.compression != BlockCompressionType::kNone ||
      options.enable_ts_columnar) {
    std::unique_ptr<SSTableReader> reader;
    if (!SSTableReader::Open(path, nullptr, &reader).ok()) {
      return false;
    }
    const SSTableTimeMeta& time_meta = reader->time_meta();
    meta.has_time_meta = time_meta.has_time_meta;
    meta.min_ts_ns = time_meta.min_ts_ns;
    meta.max_ts_ns = time_meta.max_ts_ns;
    meta.min_symbol = time_meta.min_symbol;
    meta.max_symbol = time_meta.max_symbol;
    meta.tier = time_meta.tier;
  }
  *metadata = std::move(meta);
  return true;
}

bool FlushTickRecords(VersionSet* versions,
                      const std::vector<TickRecordTest>& records,
                      size_t begin,
                      size_t end) {
  auto table = std::make_shared<MemTable>();
  if (!AddRecordsToMemTable(table.get(), records, begin, end)) {
    return false;
  }
  if (!versions
           ->MaybeScheduleFlush(FlushRequest{table, ""})
           .ok()) {
    return false;
  }
  return versions->WaitForBackgroundWork().ok();
}

TEST(TsCorruptionTest,
     MixedV1V2CompactionUpgradePreservesEntriesAcrossReopen) {
  TempDir directory;
  const std::string db_directory =
      directory.Path("mixed-db");

  VersionSetOptions options;
  options.sstable_options.format_version = 2;
  options.sstable_options.compression =
      BlockCompressionType::kMiniLz4;
  options.sstable_options.enable_ts_columnar = true;
  options.enable_tiered_compaction = true;
  options.cold_tier_min_level = 1;
  options.cold_compression = BlockCompressionType::kMiniLz4;
  options.cold_enable_ts_columnar = true;

  std::unique_ptr<VersionSet> versions;
  ASSERT_TRUE(
      VersionSet::Open(db_directory, options, &versions).ok());

  const std::vector<TickRecordTest> records =
      GenerateTickRecords(64, 4, 1700000000000000000ULL);
  ASSERT_EQ(records.size(), 64U);
  const size_t group_size = records.size() / 4U;

  // v1 SSTable（format_version=1, kNone）通过 VersionEdit 加入 L0。
  SSTableBuilderOptions v1_options;
  v1_options.format_version = 1;
  v1_options.compression = BlockCompressionType::kNone;
  v1_options.enable_ts_columnar = false;
  uint64_t v1_file_number = 0;
  ASSERT_TRUE(versions->NewFileNumber(&v1_file_number).ok());
  FileMetaData v1_metadata;
  ASSERT_TRUE(BuildTickTable(
      v1_file_number, versions->TableFileName(v1_file_number),
      v1_options, records, 0, group_size, &v1_metadata));
  EXPECT_FALSE(v1_metadata.has_time_meta);
  {
    std::unique_ptr<SSTableReader> v1_reader;
    ASSERT_TRUE(
        SSTableReader::Open(
            versions->TableFileName(v1_file_number), nullptr,
            &v1_reader)
            .ok());
    EXPECT_EQ(v1_reader->format_version(), 1U);
  }
  VersionEdit v1_edit;
  v1_edit.added_files.push_back(FileAddition{0, v1_metadata});
  ASSERT_TRUE(versions->LogAndApply(std::move(v1_edit)).ok());

  // v2 SSTable（format_version=2, kMiniLz4, ts columnar）加入 L0。
  SSTableBuilderOptions v2_options;
  v2_options.format_version = 2;
  v2_options.compression = BlockCompressionType::kMiniLz4;
  v2_options.enable_ts_columnar = true;
  uint64_t v2_file_number = 0;
  ASSERT_TRUE(versions->NewFileNumber(&v2_file_number).ok());
  FileMetaData v2_metadata;
  ASSERT_TRUE(BuildTickTable(
      v2_file_number, versions->TableFileName(v2_file_number),
      v2_options, records, group_size, group_size * 2U,
      &v2_metadata));
  EXPECT_TRUE(v2_metadata.has_time_meta);
  {
    std::unique_ptr<SSTableReader> v2_reader;
    ASSERT_TRUE(
        SSTableReader::Open(
            versions->TableFileName(v2_file_number), nullptr,
            &v2_reader)
            .ok());
    EXPECT_EQ(v2_reader->format_version(), 2U);
  }
  VersionEdit v2_edit;
  v2_edit.added_files.push_back(FileAddition{0, v2_metadata});
  ASSERT_TRUE(versions->LogAndApply(std::move(v2_edit)).ok());

  // 两次 Flush 使 L0 达到 4 个文件并触发 L0->L1 冷层压缩。
  ASSERT_TRUE(FlushTickRecords(
      versions.get(), records, group_size * 2U,
      group_size * 3U));
  ASSERT_TRUE(FlushTickRecords(
      versions.get(), records, group_size * 3U,
      group_size * 4U));
  ASSERT_TRUE(versions->MaybeScheduleCompaction().ok());
  ASSERT_TRUE(versions->WaitForBackgroundWork().ok());

  const VersionPtr compacted = versions->CurrentVersion();
  ASSERT_NE(compacted, nullptr);
  EXPECT_TRUE(compacted->levels[0].empty());
  ASSERT_FALSE(compacted->levels[1].empty());
  for (const FileMetaData& metadata : compacted->levels[1]) {
    EXPECT_EQ(metadata.tier, 1U);
    EXPECT_TRUE(metadata.has_time_meta);
  }

  const auto verify_cold_entries = [&](const VersionSet& set) {
    std::map<std::string, std::pair<uint64_t, std::string>> collected;
    const VersionPtr version = set.CurrentVersion();
    ASSERT_NE(version, nullptr);
    EXPECT_TRUE(version->levels[0].empty());
    ASSERT_FALSE(version->levels[1].empty());
    for (const FileMetaData& metadata : version->levels[1]) {
      EXPECT_EQ(metadata.tier, 1U);
      EXPECT_TRUE(metadata.has_time_meta);
      std::unique_ptr<SSTableReader> reader;
      ASSERT_TRUE(
          SSTableReader::Open(
              set.TableFileName(metadata.file_number), nullptr,
              &reader)
              .ok());
      EXPECT_EQ(reader->format_version(), 2U);
      EXPECT_TRUE(reader->time_meta().has_time_meta);
      EXPECT_EQ(reader->time_meta().tier, 1U);
      auto iterator = reader->NewIterator();
      for (iterator->SeekToFirst(); iterator->Valid();
           iterator->Next()) {
        ASSERT_EQ(iterator->key().type, ValueType::kValue);
        const auto inserted = collected.emplace(
            iterator->key().user_key,
            std::make_pair(iterator->key().sequence,
                           iterator->value().ToString()));
        EXPECT_TRUE(inserted.second);
      }
      ASSERT_TRUE(iterator->status().ok());
    }
    ASSERT_EQ(collected.size(), records.size());
    for (const TickRecordTest& record : records) {
      const auto found = collected.find(record.key);
      ASSERT_NE(found, collected.end());
      EXPECT_EQ(found->second.first, record.sequence);
      EXPECT_EQ(found->second.second, record.value);
    }
  };

  verify_cold_entries(*versions);
  versions.reset();

  ASSERT_TRUE(
      VersionSet::Open(db_directory, options, &versions).ok());
  verify_cold_entries(*versions);
}

}  // namespace
}  // namespace raftkv
