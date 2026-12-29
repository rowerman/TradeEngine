#include "raftkv/storage/version_set.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "raftkv/common/coding.h"
#include "raftkv/common/crc32.h"
#include "raftkv/storage/memtable.h"
#include "raftkv/storage/merging_iterator.h"
#include "raftkv/storage/sstable.h"
#include "raftkv/storage/ts_block.h"
#include "raftkv/storage/ts_key_codec.h"

namespace raftkv {
namespace {

class TempDir {
 public:
  TempDir() {
    char pattern[] = "/tmp/raftkv-version-set-XXXXXX";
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

  const std::string& path() const { return path_; }

 private:
  std::string path_;
};

FileMetaData BuildTable(VersionSet* versions,
                        const std::vector<InternalKey>& keys,
                        uint64_t* file_number_out = nullptr) {
  uint64_t file_number = 0;
  EXPECT_TRUE(versions->NewFileNumber(&file_number).ok());
  const std::string path = versions->TableFileName(file_number);
  SSTableBuilder builder(path);
  for (const InternalKey& key : keys) {
    EXPECT_TRUE(
        builder
            .Add(key, Slice("value-" + std::to_string(key.sequence)))
            .ok());
  }
  EXPECT_TRUE(builder.Finish().ok());

  FileMetaData metadata;
  metadata.file_number = file_number;
  metadata.file_size = std::filesystem::file_size(path);
  metadata.smallest_key = keys.front().user_key;
  metadata.largest_key = keys.back().user_key;
  if (file_number_out != nullptr) {
    *file_number_out = file_number;
  }
  return metadata;
}

std::shared_ptr<MemTable> MakeMemTable(
    const std::vector<InternalKey>& keys) {
  auto table = std::make_shared<MemTable>();
  for (const InternalKey& key : keys) {
    EXPECT_TRUE(
        table
            ->Add(key.sequence, key.type, Slice(key.user_key),
                  Slice(key.type == ValueType::kValue
                            ? "value-" +
                                  std::to_string(key.sequence)
                            : std::string()))
            .ok());
  }
  return table;
}

void Flush(VersionSet* versions,
           const std::vector<InternalKey>& keys,
           const std::string& wal_path = std::string()) {
  auto table = MakeMemTable(keys);
  ASSERT_TRUE(
      versions
          ->MaybeScheduleFlush(FlushRequest{table, wal_path})
          .ok());
  ASSERT_TRUE(versions->WaitForBackgroundWork().ok());
}

FileMetaData BuildTimeTable(VersionSet* versions,
                            const std::vector<InternalKey>& keys,
                            bool has_time_meta,
                            uint64_t max_ts_ns) {
  FileMetaData metadata = BuildTable(versions, keys);
  metadata.has_time_meta = has_time_meta;
  if (has_time_meta) {
    metadata.min_ts_ns = 0;
    metadata.max_ts_ns = max_ts_ns;
    metadata.min_symbol = 1;
    metadata.max_symbol = 1;
  }
  return metadata;
}

void ApplyAdditions(VersionSet* versions,
                    std::vector<FileAddition> additions) {
  VersionEdit edit;
  edit.added_files = std::move(additions);
  ASSERT_TRUE(
      versions->LogAndApply(std::move(edit)).ok());
}

FileMetaData BuildCustomTable(
    VersionSet* versions,
    const std::vector<InternalKey>& keys,
    const std::vector<std::string>& values,
    const SSTableBuilderOptions& options) {
  EXPECT_EQ(keys.size(), values.size());
  EXPECT_FALSE(keys.empty());
  uint64_t file_number = 0;
  EXPECT_TRUE(versions->NewFileNumber(&file_number).ok());
  const std::string path = versions->TableFileName(file_number);
  SSTableBuilder builder(path, options);
  for (size_t i = 0; i < keys.size(); ++i) {
    EXPECT_TRUE(builder.Add(keys[i], Slice(values[i])).ok());
  }
  EXPECT_TRUE(builder.Finish().ok());

  FileMetaData metadata;
  metadata.file_number = file_number;
  metadata.file_size = std::filesystem::file_size(path);
  metadata.smallest_key = keys.front().user_key;
  metadata.largest_key = keys.back().user_key;
  if (options.format_version == 2 ||
      options.compression != BlockCompressionType::kNone ||
      options.enable_ts_columnar) {
    std::unique_ptr<SSTableReader> reader;
    EXPECT_TRUE(
        SSTableReader::Open(path, nullptr, &reader).ok());
    if (reader != nullptr) {
      const SSTableTimeMeta& time_meta = reader->time_meta();
      metadata.has_time_meta = time_meta.has_time_meta;
      metadata.min_ts_ns = time_meta.min_ts_ns;
      metadata.max_ts_ns = time_meta.max_ts_ns;
      metadata.min_symbol = time_meta.min_symbol;
      metadata.max_symbol = time_meta.max_symbol;
      metadata.tier = time_meta.tier;
    }
  }
  return metadata;
}

const FileMetaData* FindFileMeta(const Version& version,
                                 uint64_t file_number) {
  for (uint32_t level = 0; level < kNumLevels; ++level) {
    for (const FileMetaData& metadata : version.levels[level]) {
      if (metadata.file_number == file_number) {
        return &metadata;
      }
    }
  }
  return nullptr;
}

struct RawFileMeta {
  FileMetaData metadata;
  uint8_t time_flag = 0;
};

using RawLevels =
    std::array<std::vector<RawFileMeta>, kNumLevels>;

void AppendTestUint8(std::string* output, uint8_t value) {
  output->push_back(static_cast<char>(value));
}

void AppendTestUint32(std::string* output, uint32_t value) {
  const size_t offset = output->size();
  output->resize(offset + sizeof(value));
  EncodeFixed32(output->data() + offset, value);
}

void AppendTestUint64(std::string* output, uint64_t value) {
  const size_t offset = output->size();
  output->resize(offset + sizeof(value));
  EncodeFixed64(output->data() + offset, value);
}

void AppendTestString(std::string* output,
                      const std::string& value) {
  AppendTestUint32(output, static_cast<uint32_t>(value.size()));
  output->append(value);
}

void AppendTestFileBase(std::string* output,
                        const FileMetaData& metadata) {
  AppendTestUint64(output, metadata.file_number);
  AppendTestUint64(output, metadata.file_size);
  AppendTestString(output, metadata.smallest_key);
  AppendTestString(output, metadata.largest_key);
}

void AppendTestTimeMeta(std::string* output,
                        const FileMetaData& metadata,
                        uint8_t time_flag) {
  AppendTestUint8(output, time_flag);
  AppendTestUint64(output, metadata.min_ts_ns);
  AppendTestUint64(output, metadata.max_ts_ns);
  AppendTestUint32(output, metadata.min_symbol);
  AppendTestUint32(output, metadata.max_symbol);
  AppendTestUint32(output, metadata.tier);
}

std::string BuildSnapshotPayload(
    const RawLevels& levels,
    uint64_t next_file_number,
    uint64_t last_sequence,
    uint64_t ttl_watermark_ns,
    uint32_t format_version) {
  std::string payload;
  AppendTestUint8(&payload, 1);
  AppendTestUint32(&payload, 0x314E414D);
  AppendTestUint32(&payload, format_version);
  AppendTestUint64(&payload, next_file_number);
  AppendTestUint64(&payload, last_sequence);
  if (format_version == 2) {
    AppendTestUint64(&payload, ttl_watermark_ns);
  }
  AppendTestUint32(&payload, kNumLevels);
  for (uint32_t level = 0; level < kNumLevels; ++level) {
    AppendTestUint32(
        &payload,
        static_cast<uint32_t>(levels[level].size()));
    for (const RawFileMeta& file : levels[level]) {
      AppendTestFileBase(&payload, file.metadata);
      if (format_version == 2) {
        AppendTestTimeMeta(&payload, file.metadata,
                           file.time_flag);
      }
    }
  }
  return payload;
}

std::string BuildEditPayload(
    uint64_t next_file_number,
    uint32_t format_version,
    const RawLevels& additions,
    uint8_t has_ttl_watermark_ns = 0,
    uint64_t ttl_watermark_ns = 0,
    uint8_t has_last_sequence = 0,
    uint64_t last_sequence = 0) {
  std::string payload;
  AppendTestUint8(&payload, 2);
  AppendTestUint64(&payload, next_file_number);
  if (format_version == 2) {
    AppendTestUint8(&payload, has_ttl_watermark_ns);
    if (has_ttl_watermark_ns == 1) {
      AppendTestUint64(&payload, ttl_watermark_ns);
    }
  }
  AppendTestUint8(&payload, has_last_sequence);
  if (has_last_sequence == 1) {
    AppendTestUint64(&payload, last_sequence);
  }
  for (uint32_t level = 0; level < kNumLevels; ++level) {
    AppendTestUint32(
        &payload,
        static_cast<uint32_t>(additions[level].size()));
    for (const RawFileMeta& file : additions[level]) {
      AppendTestFileBase(&payload, file.metadata);
      if (format_version == 2) {
        AppendTestTimeMeta(&payload, file.metadata,
                           file.time_flag);
      }
    }
    AppendTestUint32(&payload, 0);
  }
  return payload;
}

std::string FrameTestRecord(const std::string& payload) {
  std::string frame(8 + payload.size(), '\0');
  EncodeFixed32(frame.data(),
                static_cast<uint32_t>(payload.size()));
  EncodeFixed32(frame.data() + 4,
                Crc32(payload.data(), payload.size()));
  if (!payload.empty()) {
    std::memcpy(frame.data() + 8, payload.data(),
                payload.size());
  }
  return frame;
}

std::string ManifestNameForTest(uint64_t number) {
  char buffer[64] = {};
  std::snprintf(buffer, sizeof(buffer),
                "MANIFEST-%06llu",
                static_cast<unsigned long long>(number));
  return buffer;
}

std::string TableNameForTest(uint64_t number) {
  char buffer[64] = {};
  std::snprintf(buffer, sizeof(buffer), "%06llu.sst",
                static_cast<unsigned long long>(number));
  return buffer;
}

FileMetaData WriteTableFile(
    const std::string& directory,
    uint64_t file_number,
    const std::vector<InternalKey>& keys) {
  const std::string path =
      directory + "/" + TableNameForTest(file_number);
  SSTableBuilder builder(path);
  for (const InternalKey& key : keys) {
    EXPECT_TRUE(
        builder
            .Add(key,
                 Slice("value-" +
                       std::to_string(key.sequence)))
            .ok());
  }
  EXPECT_TRUE(builder.Finish().ok());
  FileMetaData metadata;
  metadata.file_number = file_number;
  metadata.file_size = std::filesystem::file_size(path);
  metadata.smallest_key = keys.front().user_key;
  metadata.largest_key = keys.back().user_key;
  return metadata;
}

Status OpenRawManifest(const std::string& directory,
                       uint64_t manifest_number,
                       const std::string& manifest_bytes) {
  const std::string name =
      ManifestNameForTest(manifest_number);
  {
    std::ofstream manifest(
        directory + "/" + name,
        std::ios::binary | std::ios::trunc);
    if (!manifest) {
      return Status::IOError("open test manifest");
    }
    manifest.write(
        manifest_bytes.data(),
        static_cast<std::streamsize>(manifest_bytes.size()));
    if (!manifest.good()) {
      return Status::IOError("write test manifest");
    }
  }
  {
    std::ofstream current(
        directory + "/CURRENT",
        std::ios::binary | std::ios::trunc);
    if (!current) {
      return Status::IOError("open test CURRENT");
    }
    current << name << "\n";
    if (!current.good()) {
      return Status::IOError("write test CURRENT");
    }
  }
  std::unique_ptr<VersionSet> versions;
  return VersionSet::Open(directory, &versions);
}

TEST(VersionSetTest, ValidatesAndAppliesVersionEdits) {
  Version base;
  VersionEdit first;
  first.added_files.push_back(
      FileAddition{0, FileMetaData{1, 10, "a", "b"}});
  first.added_files.push_back(
      FileAddition{0, FileMetaData{2, 10, "c", "d"}});

  Version updated;
  ASSERT_TRUE(ApplyVersionEdit(base, first, &updated).ok());
  ASSERT_EQ(updated.levels[0].size(), 2U);
  EXPECT_EQ(updated.levels[0][0].file_number, 2U);
  EXPECT_EQ(updated.levels[0][1].file_number, 1U);

  VersionEdit second;
  second.deleted_files.push_back(FileDeletion{0, 2});
  second.added_files.push_back(
      FileAddition{1, FileMetaData{3, 20, "a", "d"}});
  Version with_l1;
  ASSERT_TRUE(ApplyVersionEdit(updated, second, &with_l1).ok());
  ASSERT_EQ(with_l1.levels[1].size(), 1U);
  EXPECT_EQ(with_l1.levels[1][0].file_number, 3U);

  Version unchanged = with_l1;
  VersionEdit invalid;
  invalid.added_files.push_back(
      FileAddition{1, FileMetaData{4, 5, "b", "c"}});
  EXPECT_EQ(ApplyVersionEdit(with_l1, invalid, &unchanged).code(),
            Code::kInvalidArgument);
  ASSERT_EQ(unchanged.levels[1].size(), 1U);
  EXPECT_EQ(unchanged.levels[1][0].file_number, 3U);

  Version reverse;
  reverse.levels[0].push_back(
      FileMetaData{1, 1, "a", "a"});
  reverse.levels[0].push_back(
      FileMetaData{2, 1, "b", "b"});
  EXPECT_EQ(ValidateVersion(reverse).code(),
            Code::kInvalidArgument);
}

TEST(VersionSetTest, PersistsEditsAndTruncatesManifestTail) {
  TempDir directory;
  std::unique_ptr<VersionSet> versions;
  ASSERT_TRUE(
      VersionSet::Open(directory.path(), &versions).ok());

  const FileMetaData metadata = BuildTable(
      versions.get(),
      {{"a", 1, ValueType::kValue},
       {"b", 2, ValueType::kValue}});
  VersionEdit edit;
  edit.added_files.push_back(FileAddition{0, metadata});
  edit.has_last_sequence = true;
  edit.last_sequence = 2;
  ASSERT_TRUE(versions->LogAndApply(std::move(edit)).ok());
  EXPECT_EQ(versions->LastSequence(), 2U);

  std::vector<std::string> live_files;
  ASSERT_TRUE(versions->GetLiveFiles(&live_files).ok());
  std::string manifest_name;
  for (const std::string& name : live_files) {
    if (name.rfind("MANIFEST-", 0) == 0) {
      manifest_name = name;
      break;
    }
  }
  ASSERT_FALSE(manifest_name.empty());
  const std::string manifest_path =
      directory.path() + "/" + manifest_name;
  versions.reset();

  {
    std::ofstream output(
        manifest_path, std::ios::binary | std::ios::app);
    output << "tail";
  }
  const uint64_t damaged_size =
      std::filesystem::file_size(manifest_path);

  ASSERT_TRUE(
      VersionSet::Open(directory.path(), &versions).ok());
  const VersionPtr recovered = versions->CurrentVersion();
  ASSERT_NE(recovered, nullptr);
  ASSERT_EQ(recovered->levels[0].size(), 1U);
  EXPECT_EQ(recovered->levels[0][0].file_number,
            metadata.file_number);
  EXPECT_EQ(versions->LastSequence(), 2U);
  EXPECT_LT(std::filesystem::file_size(manifest_path),
            damaged_size);
}

TEST(VersionSetTest, FlushesMemTableAndDeletesWalAfterCommit) {
  TempDir directory;
  const std::string wal_path =
      directory.path() + "/000000.wal";
  {
    std::ofstream wal(wal_path, std::ios::binary);
    wal << "wal";
  }

  std::unique_ptr<VersionSet> versions;
  ASSERT_TRUE(
      VersionSet::Open(directory.path(), &versions).ok());
  Flush(
      versions.get(),
      {{"a", 1, ValueType::kValue},
       {"b", 2, ValueType::kDeletion},
       {"c", 3, ValueType::kValue}},
      wal_path);

  EXPECT_FALSE(std::filesystem::exists(wal_path));
  const VersionPtr current = versions->CurrentVersion();
  ASSERT_EQ(current->levels[0].size(), 1U);
  const FileMetaData metadata = current->levels[0][0];
  EXPECT_EQ(metadata.smallest_key, "a");
  EXPECT_EQ(metadata.largest_key, "c");

  std::unique_ptr<SSTableReader> reader;
  ASSERT_TRUE(
      SSTableReader::Open(
          versions->TableFileName(metadata.file_number),
          nullptr, &reader)
          .ok());
  SSTableLookupResult result;
  ASSERT_TRUE(reader->Get(Slice("a"), &result).ok());
  EXPECT_EQ(result.value, "value-1");
  ASSERT_TRUE(reader->Get(Slice("b"), &result).ok());
  EXPECT_EQ(result.key.type, ValueType::kDeletion);

  versions.reset();
  ASSERT_TRUE(
      VersionSet::Open(directory.path(), &versions).ok());
  EXPECT_EQ(versions->CurrentVersion()->levels[0].size(), 1U);
}

TEST(VersionSetTest, CompactsFourL0FilesAndKeepsOldVersionFiles) {
  TempDir directory;
  std::unique_ptr<VersionSet> versions;
  ASSERT_TRUE(
      VersionSet::Open(directory.path(), &versions).ok());

  Flush(versions.get(),
        {{"b", 1, ValueType::kValue},
         {"d", 2, ValueType::kValue}});
  Flush(versions.get(),
        {{"b", 3, ValueType::kDeletion},
         {"c", 4, ValueType::kValue}});
  Flush(versions.get(),
        {{"a", 5, ValueType::kValue},
         {"d", 6, ValueType::kDeletion}});

  VersionPtr old_version = versions->CurrentVersion();
  ASSERT_EQ(old_version->levels[0].size(), 3U);
  std::vector<std::string> old_paths;
  for (const FileMetaData& metadata : old_version->levels[0]) {
    old_paths.push_back(
        versions->TableFileName(metadata.file_number));
  }

  Flush(versions.get(),
        {{"c", 7, ValueType::kValue},
         {"e", 8, ValueType::kValue}});

  const VersionPtr compacted = versions->CurrentVersion();
  EXPECT_TRUE(compacted->levels[0].empty());
  ASSERT_FALSE(compacted->levels[1].empty());
  for (const std::string& path : old_paths) {
    EXPECT_TRUE(std::filesystem::exists(path));
  }

  bool found_tombstone = false;
  for (const FileMetaData& metadata : compacted->levels[1]) {
    std::unique_ptr<SSTableReader> reader;
    ASSERT_TRUE(
        SSTableReader::Open(
            versions->TableFileName(metadata.file_number),
            nullptr, &reader)
            .ok());
    SSTableLookupResult result;
    if (reader->Get(Slice("b"), &result).ok() &&
        result.key.type == ValueType::kDeletion) {
      found_tombstone = true;
    }
  }
  EXPECT_TRUE(found_tombstone);

  ASSERT_TRUE(versions->WaitForBackgroundWork().ok());
  for (const std::string& path : old_paths) {
    EXPECT_TRUE(std::filesystem::exists(path));
  }
  old_version.reset();
  ASSERT_TRUE(versions->WaitForBackgroundWork().ok());
  for (const std::string& path : old_paths) {
    EXPECT_FALSE(std::filesystem::exists(path));
  }
}

TEST(VersionSetTest, CompactsL1ToL2AfterTenMegabytes) {
  TempDir directory;
  std::unique_ptr<VersionSet> versions;
  ASSERT_TRUE(
      VersionSet::Open(directory.path(), &versions).ok());

  const std::string value(700U * 1024U, 'x');
  uint64_t sequence = 1;
  for (int file = 0; file < 4; ++file) {
    auto table = std::make_shared<MemTable>();
    for (int entry = 0; entry < 4; ++entry) {
      const std::string key =
          "key-" + std::to_string(file * 4 + entry);
      ASSERT_TRUE(
          table->Add(sequence++, ValueType::kValue,
                     Slice(key), Slice(value))
              .ok());
    }
    ASSERT_TRUE(
        versions
            ->MaybeScheduleFlush(FlushRequest{table, ""})
            .ok());
    ASSERT_TRUE(versions->WaitForBackgroundWork().ok());
  }

  const VersionPtr current = versions->CurrentVersion();
  EXPECT_TRUE(current->levels[0].empty());
  EXPECT_FALSE(current->levels[1].empty());
  EXPECT_FALSE(current->levels[2].empty());
}

TEST(VersionSetTest,
     ManifestV2RoundTripPreservesTimeMetaAndTtlWatermark) {
  TempDir directory;
  VersionSetOptions options;
  options.sstable_options.format_version = 2;
  options.sstable_options.tier = 2;
  std::unique_ptr<VersionSet> versions;
  ASSERT_TRUE(
      VersionSet::Open(directory.path(), options, &versions)
          .ok());

  // Flush v2 SSTable 应自动回填时间/标的元数据与 tier。
  const std::string ts_key_a =
      EncodeTsKey(TsKey{5, 100, 1});
  const std::string ts_key_b =
      EncodeTsKey(TsKey{5, 600, 2});
  Flush(versions.get(),
        {InternalKey{ts_key_a, 1, ValueType::kValue},
         InternalKey{ts_key_b, 2, ValueType::kValue}});
  const VersionPtr flushed = versions->CurrentVersion();
  ASSERT_EQ(flushed->levels[0].size(), 1U);
  const FileMetaData flushed_meta = flushed->levels[0][0];
  EXPECT_TRUE(flushed_meta.has_time_meta);
  EXPECT_EQ(flushed_meta.min_ts_ns, 100U);
  EXPECT_EQ(flushed_meta.max_ts_ns, 600U);
  EXPECT_EQ(flushed_meta.min_symbol, 5U);
  EXPECT_EQ(flushed_meta.max_symbol, 5U);
  EXPECT_EQ(flushed_meta.tier, 2U);

  // 显式 LogAndApply 携带完整 v2 字段与 TTL watermark。
  FileMetaData manual = BuildTable(
      versions.get(),
      {{"m1", 10, ValueType::kValue},
       {"m2", 11, ValueType::kValue}});
  manual.has_time_meta = true;
  manual.min_ts_ns = 10;
  manual.max_ts_ns = 20;
  manual.min_symbol = 1;
  manual.max_symbol = 9;
  manual.tier = 4;
  VersionEdit edit;
  edit.added_files.push_back(FileAddition{0, manual});
  edit.has_last_sequence = true;
  edit.last_sequence = 11;
  edit.has_ttl_watermark_ns = true;
  edit.ttl_watermark_ns = 4242;
  ASSERT_TRUE(versions->LogAndApply(std::move(edit)).ok());
  EXPECT_EQ(versions->TtlWatermarkNs(), 4242U);
  versions.reset();

  ASSERT_TRUE(
      VersionSet::Open(directory.path(), options, &versions)
          .ok());
  EXPECT_EQ(versions->LastSequence(), 11U);
  EXPECT_EQ(versions->TtlWatermarkNs(), 4242U);
  const VersionPtr recovered = versions->CurrentVersion();
  ASSERT_EQ(recovered->levels[0].size(), 2U);

  const FileMetaData* flushed_found =
      FindFileMeta(*recovered, flushed_meta.file_number);
  ASSERT_NE(flushed_found, nullptr);
  EXPECT_TRUE(flushed_found->has_time_meta);
  EXPECT_EQ(flushed_found->min_ts_ns, 100U);
  EXPECT_EQ(flushed_found->max_ts_ns, 600U);
  EXPECT_EQ(flushed_found->min_symbol, 5U);
  EXPECT_EQ(flushed_found->max_symbol, 5U);
  EXPECT_EQ(flushed_found->tier, 2U);

  const FileMetaData* manual_found =
      FindFileMeta(*recovered, manual.file_number);
  ASSERT_NE(manual_found, nullptr);
  EXPECT_TRUE(manual_found->has_time_meta);
  EXPECT_EQ(manual_found->min_ts_ns, 10U);
  EXPECT_EQ(manual_found->max_ts_ns, 20U);
  EXPECT_EQ(manual_found->min_symbol, 1U);
  EXPECT_EQ(manual_found->max_symbol, 9U);
  EXPECT_EQ(manual_found->tier, 4U);
  EXPECT_EQ(manual_found->smallest_key, "m1");
  EXPECT_EQ(manual_found->largest_key, "m2");
}

TEST(VersionSetTest, CompactionPreservesMergedV2TimeMetaAcrossReopen) {
  TempDir directory;
  VersionSetOptions options;
  options.sstable_options.format_version = 2;
  options.sstable_options.tier = 3;
  std::unique_ptr<VersionSet> versions;
  ASSERT_TRUE(
      VersionSet::Open(directory.path(), options, &versions)
          .ok());

  struct FlushCase {
    uint32_t symbol;
    uint64_t ts_ns;
    uint64_t sequence;
  };
  const std::array<FlushCase, kL0CompactionTrigger> cases = {{
      {10, 100, 1},
      {2, 5000, 2},
      {7, 50, 3},
      {10, 900, 4},
  }};
  for (const FlushCase& flush_case : cases) {
    const std::string key = EncodeTsKey(
        TsKey{flush_case.symbol, flush_case.ts_ns,
              flush_case.sequence});
    Flush(versions.get(),
          {InternalKey{key, flush_case.sequence,
                       ValueType::kValue}});
  }

  ASSERT_TRUE(versions->WaitForBackgroundWork().ok());
  const VersionPtr compacted = versions->CurrentVersion();
  EXPECT_TRUE(compacted->levels[0].empty());
  ASSERT_EQ(compacted->levels[1].size(), 1U);
  const FileMetaData l1_meta = compacted->levels[1][0];
  EXPECT_TRUE(l1_meta.has_time_meta);
  EXPECT_EQ(l1_meta.min_ts_ns, 50U);
  EXPECT_EQ(l1_meta.max_ts_ns, 5000U);
  EXPECT_EQ(l1_meta.min_symbol, 2U);
  EXPECT_EQ(l1_meta.max_symbol, 10U);
  EXPECT_EQ(l1_meta.tier, 3U);

  versions.reset();
  ASSERT_TRUE(
      VersionSet::Open(directory.path(), options, &versions)
          .ok());
  const VersionPtr reopened = versions->CurrentVersion();
  EXPECT_TRUE(reopened->levels[0].empty());
  ASSERT_EQ(reopened->levels[1].size(), 1U);
  const FileMetaData& recovered_meta = reopened->levels[1][0];
  EXPECT_EQ(recovered_meta.file_number, l1_meta.file_number);
  EXPECT_TRUE(recovered_meta.has_time_meta);
  EXPECT_EQ(recovered_meta.min_ts_ns, 50U);
  EXPECT_EQ(recovered_meta.max_ts_ns, 5000U);
  EXPECT_EQ(recovered_meta.min_symbol, 2U);
  EXPECT_EQ(recovered_meta.max_symbol, 10U);
  EXPECT_EQ(recovered_meta.tier, 3U);
  EXPECT_EQ(recovered_meta.smallest_key, l1_meta.smallest_key);
  EXPECT_EQ(recovered_meta.largest_key, l1_meta.largest_key);
}

TEST(VersionSetTest, ValidateDirectoryIsReadOnlyForV1Manifest) {
  TempDir directory;
  const FileMetaData file1 = WriteTableFile(
      directory.path(), 1,
      {{"a", 1, ValueType::kValue},
       {"b", 2, ValueType::kValue}});
  const FileMetaData file2 = WriteTableFile(
      directory.path(), 2,
      {{"c", 3, ValueType::kValue},
       {"d", 4, ValueType::kValue}});

  RawLevels snapshot_levels;
  snapshot_levels[0].push_back(RawFileMeta{file1, 0});
  RawLevels edit_additions;
  edit_additions[0].push_back(RawFileMeta{file2, 0});
  const std::string manifest_bytes =
      FrameTestRecord(
          BuildSnapshotPayload(snapshot_levels, 3, 5, 0, 1)) +
      FrameTestRecord(
          BuildEditPayload(4, 1, edit_additions, 0, 0, 1, 7));
  const std::string manifest_name = ManifestNameForTest(3);
  {
    std::ofstream manifest(
        directory.path() + "/" + manifest_name,
        std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(manifest.good());
    manifest.write(
        manifest_bytes.data(),
        static_cast<std::streamsize>(manifest_bytes.size()));
    ASSERT_TRUE(manifest.good());
  }
  {
    std::ofstream current(
        directory.path() + "/CURRENT",
        std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(current.good());
    current << manifest_name << "\n";
    ASSERT_TRUE(current.good());
  }

  ASSERT_TRUE(
      VersionSet::ValidateDirectory(directory.path()).ok());

  std::ifstream current_file(directory.path() + "/CURRENT");
  const std::string current_contents(
      (std::istreambuf_iterator<char>(current_file)),
      std::istreambuf_iterator<char>());
  EXPECT_EQ(current_contents, "MANIFEST-000003\n");
  EXPECT_TRUE(std::filesystem::exists(
      directory.path() + "/MANIFEST-000003"));
  EXPECT_FALSE(std::filesystem::exists(
      directory.path() + "/MANIFEST-000004"));
  int regular_files = 0;
  for (const std::filesystem::directory_entry& entry :
       std::filesystem::directory_iterator(directory.path())) {
    if (entry.is_regular_file()) {
      ++regular_files;
    }
  }
  EXPECT_EQ(regular_files, 4);
}

TEST(VersionSetTest, FlushNonTsKeysInV2ClearsTimeMetaAndKeepsTier) {
  TempDir directory;
  VersionSetOptions options;
  options.sstable_options.format_version = 2;
  options.sstable_options.tier = 5;
  std::unique_ptr<VersionSet> versions;
  ASSERT_TRUE(
      VersionSet::Open(directory.path(), options, &versions)
          .ok());

  Flush(versions.get(),
        {{"a", 1, ValueType::kValue},
         {"b", 2, ValueType::kValue}});
  const VersionPtr current = versions->CurrentVersion();
  ASSERT_EQ(current->levels[0].size(), 1U);
  const FileMetaData& metadata = current->levels[0][0];
  EXPECT_FALSE(metadata.has_time_meta);
  EXPECT_EQ(metadata.min_ts_ns, 0U);
  EXPECT_EQ(metadata.max_ts_ns, 0U);
  EXPECT_EQ(metadata.min_symbol, 0U);
  EXPECT_EQ(metadata.max_symbol, 0U);
  EXPECT_EQ(metadata.tier, 5U);
}

TEST(VersionSetTest, BackwardCompatibleV1ManifestUpgradesToV2) {
  TempDir directory;
  const FileMetaData file1 = WriteTableFile(
      directory.path(), 1,
      {{"a", 1, ValueType::kValue},
       {"b", 2, ValueType::kValue}});
  const FileMetaData file2 = WriteTableFile(
      directory.path(), 2,
      {{"c", 3, ValueType::kValue},
       {"d", 4, ValueType::kValue}});

  RawLevels snapshot_levels;
  snapshot_levels[0].push_back(RawFileMeta{file1, 0});
  const std::string snapshot_payload =
      BuildSnapshotPayload(snapshot_levels, 3, 5, 0, 1);
  RawLevels edit_additions;
  edit_additions[0].push_back(RawFileMeta{file2, 0});
  const std::string edit_payload =
      BuildEditPayload(4, 1, edit_additions, 0, 0, 1, 7);
  const std::string manifest_bytes =
      FrameTestRecord(snapshot_payload) +
      FrameTestRecord(edit_payload);
  ASSERT_TRUE(
      OpenRawManifest(directory.path(), 3, manifest_bytes)
          .ok());

  std::unique_ptr<VersionSet> versions;
  ASSERT_TRUE(
      VersionSet::Open(directory.path(), &versions).ok());
  EXPECT_EQ(versions->LastSequence(), 7U);
  EXPECT_EQ(versions->TtlWatermarkNs(), 0U);
  const VersionPtr recovered = versions->CurrentVersion();
  ASSERT_EQ(recovered->levels[0].size(), 2U);
  EXPECT_EQ(recovered->levels[0][0].file_number, 2U);
  EXPECT_EQ(recovered->levels[0][1].file_number, 1U);
  for (const FileMetaData& metadata :
       recovered->levels[0]) {
    EXPECT_FALSE(metadata.has_time_meta);
    EXPECT_EQ(metadata.min_ts_ns, 0U);
    EXPECT_EQ(metadata.max_ts_ns, 0U);
    EXPECT_EQ(metadata.min_symbol, 0U);
    EXPECT_EQ(metadata.max_symbol, 0U);
    EXPECT_EQ(metadata.tier, 0U);
  }

  // 恢复时必须原子切换到新的 v2 MANIFEST，并清理旧 v1 文件。
  std::ifstream current_file(
      directory.path() + "/CURRENT");
  const std::string current_contents(
      (std::istreambuf_iterator<char>(current_file)),
      std::istreambuf_iterator<char>());
  EXPECT_EQ(current_contents, "MANIFEST-000004\n");
  EXPECT_TRUE(std::filesystem::exists(
      directory.path() + "/MANIFEST-000004"));
  EXPECT_FALSE(std::filesystem::exists(
      directory.path() + "/MANIFEST-000003"));

  // 向已升级目录追加 v2 编辑，重启后应完整保留。
  FileMetaData added = BuildTable(
      versions.get(),
      {{"e", 8, ValueType::kValue},
       {"f", 9, ValueType::kValue}});
  added.has_time_meta = true;
  added.min_ts_ns = 1000;
  added.max_ts_ns = 2000;
  added.min_symbol = 3;
  added.max_symbol = 8;
  added.tier = 1;
  VersionEdit edit;
  edit.added_files.push_back(FileAddition{0, added});
  edit.has_last_sequence = true;
  edit.last_sequence = 9;
  edit.has_ttl_watermark_ns = true;
  edit.ttl_watermark_ns = 999;
  ASSERT_TRUE(versions->LogAndApply(std::move(edit)).ok());
  EXPECT_EQ(versions->TtlWatermarkNs(), 999U);
  versions.reset();

  ASSERT_TRUE(
      VersionSet::Open(directory.path(), &versions).ok());
  EXPECT_EQ(versions->LastSequence(), 9U);
  EXPECT_EQ(versions->TtlWatermarkNs(), 999U);
  const VersionPtr reopened = versions->CurrentVersion();
  ASSERT_EQ(reopened->levels[0].size(), 3U);

  const FileMetaData* added_found =
      FindFileMeta(*reopened, added.file_number);
  ASSERT_NE(added_found, nullptr);
  EXPECT_TRUE(added_found->has_time_meta);
  EXPECT_EQ(added_found->min_ts_ns, 1000U);
  EXPECT_EQ(added_found->max_ts_ns, 2000U);
  EXPECT_EQ(added_found->min_symbol, 3U);
  EXPECT_EQ(added_found->max_symbol, 8U);
  EXPECT_EQ(added_found->tier, 1U);

  for (uint64_t number : {uint64_t{1}, uint64_t{2}}) {
    const FileMetaData* old_found =
        FindFileMeta(*reopened, number);
    ASSERT_NE(old_found, nullptr);
    EXPECT_FALSE(old_found->has_time_meta);
    EXPECT_EQ(old_found->tier, 0U);
  }
}

TEST(VersionSetTest, RejectsCorruptedManifestV2) {
  auto open_raw = [](const std::string& manifest_bytes) {
    TempDir directory;
    return OpenRawManifest(
        directory.path(), 1, manifest_bytes);
  };

  RawLevels empty_levels;
  const std::string valid_snapshot =
      BuildSnapshotPayload(empty_levels, 10, 0, 0, 2);
  EXPECT_TRUE(
      open_raw(FrameTestRecord(valid_snapshot)).ok());

  // 不支持的格式版本。
  EXPECT_EQ(
      open_raw(FrameTestRecord(BuildSnapshotPayload(
                    empty_levels, 10, 0, 0, 3)))
          .code(),
      Code::kCorruption);

  FileMetaData base;
  base.file_number = 1;
  base.file_size = 10;
  base.smallest_key = "a";
  base.largest_key = "b";
  base.has_time_meta = true;
  base.min_ts_ns = 100;
  base.max_ts_ns = 200;
  base.min_symbol = 1;
  base.max_symbol = 2;

  {
    // 非法 has_time_meta 标志（>1）。
    RawLevels levels;
    levels[0].push_back(RawFileMeta{base, 2});
    EXPECT_EQ(
        open_raw(FrameTestRecord(
                      BuildSnapshotPayload(levels, 10, 0, 0, 2)))
            .code(),
        Code::kCorruption);
  }
  {
    // min_ts_ns > max_ts_ns。
    RawLevels levels;
    FileMetaData metadata = base;
    metadata.min_ts_ns = 300;
    levels[0].push_back(RawFileMeta{metadata, 1});
    EXPECT_EQ(
        open_raw(FrameTestRecord(
                      BuildSnapshotPayload(levels, 10, 0, 0, 2)))
            .code(),
        Code::kCorruption);
  }
  {
    // min_symbol > max_symbol。
    RawLevels levels;
    FileMetaData metadata = base;
    metadata.min_symbol = 5;
    metadata.max_symbol = 2;
    levels[0].push_back(RawFileMeta{metadata, 1});
    EXPECT_EQ(
        open_raw(FrameTestRecord(
                      BuildSnapshotPayload(levels, 10, 0, 0, 2)))
            .code(),
        Code::kCorruption);
  }
  {
    // 截断的 v2 快照 ttl_watermark_ns。
    const std::string truncated =
        valid_snapshot.substr(0, 30);
    EXPECT_EQ(
        open_raw(FrameTestRecord(truncated)).code(),
        Code::kCorruption);
  }
  {
    // 截断的 v2 编辑 has_ttl_watermark_ns 标志。
    RawLevels no_additions;
    std::string edit = BuildEditPayload(
        10, 2, no_additions, 0, 0, 0, 0);
    edit.resize(9);
    EXPECT_EQ(
        open_raw(FrameTestRecord(valid_snapshot) +
                 FrameTestRecord(edit))
            .code(),
        Code::kCorruption);
  }
  {
    // 截断的 v2 编辑 ttl_watermark_ns 值。
    RawLevels no_additions;
    std::string edit = BuildEditPayload(
        10, 2, no_additions, 1, 123, 0, 0);
    edit.resize(14);
    EXPECT_EQ(
        open_raw(FrameTestRecord(valid_snapshot) +
                 FrameTestRecord(edit))
            .code(),
        Code::kCorruption);
  }
  {
    // 截断的文件时间元数据。
    RawLevels levels;
    FileMetaData metadata = base;
    metadata.tier = 1;
    levels[0].push_back(RawFileMeta{metadata, 1});
    const std::string snapshot =
        BuildSnapshotPayload(levels, 10, 0, 0, 2);
    const std::string truncated =
        snapshot.substr(0, snapshot.size() - 17);
    EXPECT_EQ(
        open_raw(FrameTestRecord(truncated)).code(),
        Code::kCorruption);
  }
  {
    // 非法 has_ttl_watermark_ns 标志（>1）。
    RawLevels no_additions;
    const std::string edit = BuildEditPayload(
        10, 2, no_additions, 2, 0, 0, 0);
    EXPECT_EQ(
        open_raw(FrameTestRecord(valid_snapshot) +
                 FrameTestRecord(edit))
            .code(),
        Code::kCorruption);
  }
  {
    // TTL watermark 回退。
    const std::string snapshot =
        BuildSnapshotPayload(empty_levels, 10, 0, 100, 2);
    RawLevels no_additions;
    const std::string edit = BuildEditPayload(
        10, 2, no_additions, 1, 50, 0, 0);
    EXPECT_EQ(
        open_raw(FrameTestRecord(snapshot) +
                 FrameTestRecord(edit))
            .code(),
        Code::kCorruption);
  }
  {
    // 快照尾部多余字节。
    std::string trailing = valid_snapshot;
    trailing.push_back('\0');
    EXPECT_EQ(
        open_raw(FrameTestRecord(trailing)).code(),
        Code::kCorruption);
  }
  {
    // 编辑记录尾部多余字节。
    RawLevels no_additions;
    std::string edit = BuildEditPayload(
        10, 2, no_additions, 0, 0, 0, 0);
    edit.push_back('\0');
    EXPECT_EQ(
        open_raw(FrameTestRecord(valid_snapshot) +
                 FrameTestRecord(edit))
            .code(),
        Code::kCorruption);
  }
}

TEST(VersionSetTest, RejectsBackwardsTtlWatermarkInLogAndApply) {
  TempDir directory;
  std::unique_ptr<VersionSet> versions;
  ASSERT_TRUE(
      VersionSet::Open(directory.path(), &versions).ok());

  VersionEdit edit;
  edit.has_ttl_watermark_ns = true;
  edit.ttl_watermark_ns = 100;
  ASSERT_TRUE(versions->LogAndApply(std::move(edit)).ok());
  EXPECT_EQ(versions->TtlWatermarkNs(), 100U);

  VersionEdit backwards;
  backwards.has_ttl_watermark_ns = true;
  backwards.ttl_watermark_ns = 99;
  EXPECT_EQ(
      versions->LogAndApply(std::move(backwards)).code(),
      Code::kInvalidArgument);
  EXPECT_EQ(versions->TtlWatermarkNs(), 100U);

  VersionEdit equal;
  equal.has_ttl_watermark_ns = true;
  equal.ttl_watermark_ns = 100;
  EXPECT_TRUE(versions->LogAndApply(std::move(equal)).ok());
  EXPECT_EQ(versions->TtlWatermarkNs(), 100U);

  VersionEdit forward;
  forward.has_ttl_watermark_ns = true;
  forward.ttl_watermark_ns = 200;
  EXPECT_TRUE(versions->LogAndApply(std::move(forward)).ok());
  EXPECT_EQ(versions->TtlWatermarkNs(), 200U);
  versions.reset();

  ASSERT_TRUE(
      VersionSet::Open(directory.path(), &versions).ok());
  EXPECT_EQ(versions->TtlWatermarkNs(), 200U);
}

TEST(VersionSetTest,
     TtlEvictionKeepsExpiredTombstoneOverLiveL2Overlap) {
  TempDir directory;
  VersionSetOptions options;
  options.ttl_ns = 1000;
  std::unique_ptr<VersionSet> versions;
  ASSERT_TRUE(
      VersionSet::Open(directory.path(), options, &versions)
          .ok());

  FileMetaData l2_live = BuildTimeTable(
      versions.get(),
      {{"a", 1, ValueType::kValue},
       {"c", 2, ValueType::kValue}},
      true, 5000);
  FileMetaData l0_tombstone = BuildTimeTable(
      versions.get(),
      {{"b", 3, ValueType::kDeletion}},
      true, 100);
  ApplyAdditions(versions.get(),
                 {FileAddition{2, l2_live},
                  FileAddition{0, l0_tombstone}});

  ASSERT_TRUE(versions->AdvanceTtlWatermark(2000).ok());
  ASSERT_TRUE(versions->WaitForBackgroundWork().ok());

  const VersionPtr current = versions->CurrentVersion();
  ASSERT_EQ(current->levels[0].size(), 1U);
  EXPECT_EQ(current->levels[0][0].file_number,
            l0_tombstone.file_number);
  ASSERT_EQ(current->levels[2].size(), 1U);
  EXPECT_EQ(current->levels[2][0].file_number,
            l2_live.file_number);
}

TEST(VersionSetTest,
     TtlEvictionKeepsExpiredTombstoneOverV1Overlap) {
  TempDir directory;
  VersionSetOptions options;
  options.ttl_ns = 1000;
  std::unique_ptr<VersionSet> versions;
  ASSERT_TRUE(
      VersionSet::Open(directory.path(), options, &versions)
          .ok());

  FileMetaData l2_v1 = BuildTimeTable(
      versions.get(),
      {{"a", 1, ValueType::kValue},
       {"c", 2, ValueType::kValue}},
      false, 0);
  FileMetaData l0_tombstone = BuildTimeTable(
      versions.get(),
      {{"b", 3, ValueType::kDeletion}},
      true, 100);
  ApplyAdditions(versions.get(),
                 {FileAddition{2, l2_v1},
                  FileAddition{0, l0_tombstone}});

  ASSERT_TRUE(versions->AdvanceTtlWatermark(2000).ok());
  ASSERT_TRUE(versions->WaitForBackgroundWork().ok());

  const VersionPtr current = versions->CurrentVersion();
  ASSERT_EQ(current->levels[0].size(), 1U);
  EXPECT_EQ(current->levels[0][0].file_number,
            l0_tombstone.file_number);
  ASSERT_EQ(current->levels[2].size(), 1U);
  EXPECT_EQ(current->levels[2][0].file_number,
            l2_v1.file_number);
}

TEST(VersionSetTest,
     TtlEvictionKeepsExpiredChainBlockedByLiveL2) {
  TempDir directory;
  VersionSetOptions options;
  options.ttl_ns = 1000;
  std::unique_ptr<VersionSet> versions;
  ASSERT_TRUE(
      VersionSet::Open(directory.path(), options, &versions)
          .ok());

  FileMetaData l2_live = BuildTimeTable(
      versions.get(),
      {{"d", 1, ValueType::kValue}},
      true, 5000);
  FileMetaData l1_expired = BuildTimeTable(
      versions.get(),
      {{"a", 3, ValueType::kValue},
       {"d", 4, ValueType::kValue}},
      true, 200);
  FileMetaData l0_tombstone = BuildTimeTable(
      versions.get(),
      {{"a", 5, ValueType::kDeletion}},
      true, 100);
  ApplyAdditions(versions.get(),
                 {FileAddition{2, l2_live},
                  FileAddition{1, l1_expired},
                  FileAddition{0, l0_tombstone}});

  ASSERT_TRUE(versions->AdvanceTtlWatermark(2000).ok());
  ASSERT_TRUE(versions->WaitForBackgroundWork().ok());

  const VersionPtr current = versions->CurrentVersion();
  ASSERT_EQ(current->levels[0].size(), 1U);
  ASSERT_EQ(current->levels[1].size(), 1U);
  ASSERT_EQ(current->levels[2].size(), 1U);
}

TEST(VersionSetTest,
     TtlEvictionDeletesExpiredChainAtomically) {
  TempDir directory;
  VersionSetOptions options;
  options.ttl_ns = 1000;
  std::unique_ptr<VersionSet> versions;
  ASSERT_TRUE(
      VersionSet::Open(directory.path(), options, &versions)
          .ok());

  FileMetaData l1_expired = BuildTimeTable(
      versions.get(),
      {{"a", 1, ValueType::kValue},
       {"c", 2, ValueType::kValue}},
      true, 200);
  FileMetaData l0_tombstone = BuildTimeTable(
      versions.get(),
      {{"b", 3, ValueType::kDeletion}},
      true, 100);
  ApplyAdditions(versions.get(),
                 {FileAddition{1, l1_expired},
                  FileAddition{0, l0_tombstone}});

  ASSERT_TRUE(versions->AdvanceTtlWatermark(2000).ok());
  ASSERT_TRUE(versions->WaitForBackgroundWork().ok());

  const VersionPtr current = versions->CurrentVersion();
  EXPECT_TRUE(current->levels[0].empty());
  EXPECT_TRUE(current->levels[1].empty());
}

TEST(VersionSetTest,
     TtlEvictionKeepsNewerExpiredL0OverOlderLiveL0) {
  TempDir directory;
  VersionSetOptions options;
  options.ttl_ns = 1000;
  std::unique_ptr<VersionSet> versions;
  ASSERT_TRUE(
      VersionSet::Open(directory.path(), options, &versions)
          .ok());

  FileMetaData l0_old_live = BuildTimeTable(
      versions.get(),
      {{"a", 1, ValueType::kValue},
       {"c", 2, ValueType::kValue}},
      true, 5000);
  FileMetaData l0_new_tombstone = BuildTimeTable(
      versions.get(),
      {{"b", 3, ValueType::kDeletion}},
      true, 100);
  ASSERT_GT(l0_new_tombstone.file_number,
            l0_old_live.file_number);
  ApplyAdditions(versions.get(),
                 {FileAddition{0, l0_old_live},
                  FileAddition{0, l0_new_tombstone}});

  ASSERT_TRUE(versions->AdvanceTtlWatermark(2000).ok());
  ASSERT_TRUE(versions->WaitForBackgroundWork().ok());

  const VersionPtr current = versions->CurrentVersion();
  ASSERT_EQ(current->levels[0].size(), 2U);
  EXPECT_NE(FindFileMeta(*current,
                         l0_old_live.file_number),
            nullptr);
  EXPECT_NE(FindFileMeta(*current,
                         l0_new_tombstone.file_number),
            nullptr);
}

TEST(VersionSetTest,
     TtlEvictionAvoidsUnsignedOverflow) {
  TempDir directory;
  VersionSetOptions options;
  options.ttl_ns = UINT64_MAX;
  std::unique_ptr<VersionSet> versions;
  ASSERT_TRUE(
      VersionSet::Open(directory.path(), options, &versions)
          .ok());

  FileMetaData file = BuildTimeTable(
      versions.get(),
      {{"a", 1, ValueType::kValue}},
      true, 1);
  ApplyAdditions(versions.get(),
                 {FileAddition{0, file}});

  ASSERT_TRUE(versions->AdvanceTtlWatermark(1000).ok());
  ASSERT_TRUE(versions->WaitForBackgroundWork().ok());

  const VersionPtr current = versions->CurrentVersion();
  ASSERT_EQ(current->levels[0].size(), 1U);
  EXPECT_EQ(current->levels[0][0].file_number,
            file.file_number);
}

TEST(VersionSetTest,
     TtlEvictionNeverEvictsFileWithoutTimeMeta) {
  TempDir directory;
  VersionSetOptions options;
  options.ttl_ns = 100;
  std::unique_ptr<VersionSet> versions;
  ASSERT_TRUE(
      VersionSet::Open(directory.path(), options, &versions)
          .ok());

  FileMetaData file = BuildTimeTable(
      versions.get(),
      {{"a", 1, ValueType::kValue}},
      false, 0);
  ApplyAdditions(versions.get(),
                 {FileAddition{0, file}});

  ASSERT_TRUE(
      versions->AdvanceTtlWatermark(1000000000).ok());
  ASSERT_TRUE(versions->WaitForBackgroundWork().ok());

  const VersionPtr current = versions->CurrentVersion();
  ASSERT_EQ(current->levels[0].size(), 1U);
  EXPECT_EQ(current->levels[0][0].file_number,
            file.file_number);
}

TEST(VersionSetTest,
     TtlEvictionEvictsExpiredL0WithDisjointLiveL2) {
  TempDir directory;
  VersionSetOptions options;
  options.ttl_ns = 1000;
  std::unique_ptr<VersionSet> versions;
  ASSERT_TRUE(
      VersionSet::Open(directory.path(), options, &versions)
          .ok());

  FileMetaData l2_live = BuildTimeTable(
      versions.get(),
      {{"z", 1, ValueType::kValue}},
      true, 5000);
  FileMetaData l0_tombstone = BuildTimeTable(
      versions.get(),
      {{"a", 2, ValueType::kDeletion}},
      true, 100);
  ApplyAdditions(versions.get(),
                 {FileAddition{2, l2_live},
                  FileAddition{0, l0_tombstone}});

  ASSERT_TRUE(versions->AdvanceTtlWatermark(2000).ok());
  ASSERT_TRUE(versions->WaitForBackgroundWork().ok());

  const VersionPtr current = versions->CurrentVersion();
  EXPECT_TRUE(current->levels[0].empty());
  ASSERT_EQ(current->levels[2].size(), 1U);
  EXPECT_EQ(current->levels[2][0].file_number,
            l2_live.file_number);
}

TEST(VersionSetTest,
     TtlEvictionUsesStrictExpirationBoundary) {
  TempDir directory;
  VersionSetOptions options;
  options.ttl_ns = 100;
  std::unique_ptr<VersionSet> versions;
  ASSERT_TRUE(
      VersionSet::Open(directory.path(), options, &versions)
          .ok());

  FileMetaData file = BuildTimeTable(
      versions.get(),
      {{"a", 1, ValueType::kValue}},
      true, 1000);
  ApplyAdditions(versions.get(),
                 {FileAddition{0, file}});

  ASSERT_TRUE(versions->AdvanceTtlWatermark(1100).ok());
  ASSERT_TRUE(versions->WaitForBackgroundWork().ok());
  {
    const VersionPtr current = versions->CurrentVersion();
    ASSERT_EQ(current->levels[0].size(), 1U);
    EXPECT_EQ(current->levels[0][0].file_number,
              file.file_number);
  }

  ASSERT_TRUE(versions->AdvanceTtlWatermark(1101).ok());
  ASSERT_TRUE(versions->WaitForBackgroundWork().ok());
  const VersionPtr current = versions->CurrentVersion();
  EXPECT_TRUE(current->levels[0].empty());
}

TEST(VersionSetTest,
     AdvanceTtlWatermarkRejectsBackwardsMovement) {
  TempDir directory;
  VersionSetOptions options;
  options.ttl_ns = 100;
  std::unique_ptr<VersionSet> versions;
  ASSERT_TRUE(
      VersionSet::Open(directory.path(), options, &versions)
          .ok());

  ASSERT_TRUE(versions->AdvanceTtlWatermark(100).ok());
  EXPECT_EQ(versions->AdvanceTtlWatermark(99).code(),
            Code::kInvalidArgument);
  EXPECT_EQ(versions->TtlWatermarkNs(), 100U);
  ASSERT_TRUE(versions->WaitForBackgroundWork().ok());
}

TEST(VersionSetTest,
     TieredCompactionHotToColdImprovesCompressionAndPreservesData) {
  TempDir directory;
  VersionSetOptions options;
  options.enable_tiered_compaction = true;
  options.cold_tier_min_level = 1;
  options.cold_compression = BlockCompressionType::kMiniLz4;
  options.cold_enable_ts_columnar = true;
  options.sstable_options.format_version = 2;
  options.sstable_options.compression = BlockCompressionType::kNone;
  options.sstable_options.enable_ts_columnar = false;
  std::unique_ptr<VersionSet> versions;
  ASSERT_TRUE(
      VersionSet::Open(directory.path(), options, &versions)
          .ok());

  constexpr uint32_t kSymbol = 7;
  constexpr size_t kEntriesPerFile = 300;
  std::vector<std::pair<std::string, std::string>> expected;
  expected.reserve(
      static_cast<size_t>(kL0CompactionTrigger) * kEntriesPerFile);
  uint64_t sequence = 1;

  auto generate_batch =
      [&](int file_index, std::vector<InternalKey>* keys,
          std::vector<std::string>* values) {
        keys->clear();
        values->clear();
        for (size_t i = 0; i < kEntriesPerFile; ++i) {
          const uint64_t ts =
              (static_cast<uint64_t>(file_index) *
                   kEntriesPerFile +
               i + 1) *
              1000000ULL;
          const std::string key = EncodeTsKey(
              TsKey{kSymbol, ts, sequence});
          TickValue tick;
          tick.price =
              100.25 + static_cast<double>(i % 8) * 0.25;
          tick.bid = tick.price - 0.01;
          tick.ask = tick.price + 0.01;
          tick.volume = 1000 + static_cast<int64_t>(i);
          const std::string value = EncodeTickValue(tick);
          keys->push_back(InternalKey{
              key, sequence, ValueType::kValue});
          values->push_back(value);
          expected.emplace_back(key, value);
          ++sequence;
        }
      };

  // 前 3 次 Flush 验证热层文件为低延迟无压缩模式（tier=0）。
  for (int file = 0; file < 3; ++file) {
    std::vector<InternalKey> keys;
    std::vector<std::string> values;
    generate_batch(file, &keys, &values);
    auto table = std::make_shared<MemTable>();
    for (size_t i = 0; i < keys.size(); ++i) {
      ASSERT_TRUE(
          table
              ->Add(keys[i].sequence, keys[i].type,
                    Slice(keys[i].user_key), Slice(values[i]))
              .ok());
    }
    ASSERT_TRUE(
        versions
            ->MaybeScheduleFlush(FlushRequest{table, ""})
            .ok());
    ASSERT_TRUE(versions->WaitForBackgroundWork().ok());
  }
  const VersionPtr l0_before = versions->CurrentVersion();
  ASSERT_EQ(l0_before->levels[0].size(), 3U);
  for (const FileMetaData& metadata :
       l0_before->levels[0]) {
    EXPECT_EQ(metadata.tier, 0U);
    EXPECT_TRUE(metadata.has_time_meta);
  }

  // 第 4 个热层文件显式写入，便于在触发 Compaction 前精确统计
  // 全部 4 个热层文件的磁盘字节数。
  SSTableBuilderOptions hot_options;
  hot_options.format_version = 2;
  hot_options.tier = 0;
  hot_options.compression = BlockCompressionType::kNone;
  hot_options.enable_ts_columnar = false;
  std::vector<InternalKey> fourth_keys;
  std::vector<std::string> fourth_values;
  generate_batch(3, &fourth_keys, &fourth_values);
  ApplyAdditions(
      versions.get(),
      {FileAddition{0, BuildCustomTable(versions.get(),
                                        fourth_keys,
                                        fourth_values,
                                        hot_options)}});

  const VersionPtr l0 = versions->CurrentVersion();
  ASSERT_EQ(l0->levels[0].size(), kL0CompactionTrigger);
  uint64_t total_hot_bytes = 0;
  for (const FileMetaData& metadata : l0->levels[0]) {
    EXPECT_EQ(metadata.tier, 0U);
    EXPECT_TRUE(metadata.has_time_meta);
    total_hot_bytes += metadata.file_size;
  }
  ASSERT_GT(total_hot_bytes, 0U);

  ASSERT_TRUE(versions->MaybeScheduleCompaction().ok());
  ASSERT_TRUE(versions->WaitForBackgroundWork().ok());

  const VersionPtr compacted = versions->CurrentVersion();
  EXPECT_TRUE(compacted->levels[0].empty());
  ASSERT_FALSE(compacted->levels[1].empty());
  uint64_t total_cold_bytes = 0;
  for (const FileMetaData& metadata :
       compacted->levels[1]) {
    EXPECT_EQ(metadata.tier, 1U);
    EXPECT_TRUE(metadata.has_time_meta);
    total_cold_bytes += metadata.file_size;
  }
  ASSERT_GT(total_cold_bytes, 0U);
  EXPECT_LT(total_cold_bytes * 100U, total_hot_bytes * 60U);

  auto verify_cold_readers = [&](const Version& version) {
    std::map<std::string, std::string> collected;
    uint64_t bytes = 0;
    for (const FileMetaData& metadata :
         version.levels[1]) {
      EXPECT_EQ(metadata.tier, 1U);
      EXPECT_TRUE(metadata.has_time_meta);
      bytes += metadata.file_size;
      std::unique_ptr<SSTableReader> reader;
      ASSERT_TRUE(
          SSTableReader::Open(
              versions->TableFileName(metadata.file_number),
              nullptr, &reader)
              .ok());
      EXPECT_EQ(reader->format_version(), 2U);
      EXPECT_TRUE(reader->time_meta().has_time_meta);
      EXPECT_EQ(reader->time_meta().tier, 1U);
      auto iterator = reader->NewIterator();
      for (iterator->SeekToFirst(); iterator->Valid();
           iterator->Next()) {
        ASSERT_EQ(iterator->key().type, ValueType::kValue);
        collected[iterator->key().user_key] =
            iterator->value().ToString();
      }
      ASSERT_TRUE(iterator->status().ok());
    }
    EXPECT_EQ(bytes, total_cold_bytes);
    ASSERT_EQ(collected.size(), expected.size());
    for (const auto& entry : expected) {
      auto found = collected.find(entry.first);
      ASSERT_NE(found, collected.end());
      EXPECT_EQ(found->second, entry.second);
    }
  };
  verify_cold_readers(*compacted);

  versions.reset();
  ASSERT_TRUE(
      VersionSet::Open(directory.path(), options, &versions)
          .ok());
  const VersionPtr reopened = versions->CurrentVersion();
  EXPECT_TRUE(reopened->levels[0].empty());
  ASSERT_EQ(reopened->levels[1].size(),
            compacted->levels[1].size());
  verify_cold_readers(*reopened);
}

TEST(VersionSetTest,
     TieredCompactionKeepsHotL1AndUpgradesColdL2) {
  TempDir directory;
  VersionSetOptions options;
  options.enable_tiered_compaction = true;
  options.cold_tier_min_level = 2;
  options.cold_compression = BlockCompressionType::kMiniLz4;
  options.cold_enable_ts_columnar = true;
  options.sstable_options.format_version = 1;
  std::unique_ptr<VersionSet> versions;
  ASSERT_TRUE(
      VersionSet::Open(directory.path(), options, &versions)
          .ok());

  SSTableBuilderOptions hot_options;
  std::vector<std::pair<std::string, std::string>> expected;
  uint64_t sequence = 1;
  auto add_hot_file = [&](int file_index, size_t entries,
                          size_t value_size) {
    std::vector<InternalKey> keys;
    std::vector<std::string> values;
    for (size_t j = 0; j < entries; ++j) {
      const uint64_t ts =
          (static_cast<uint64_t>(file_index) * entries +
           j + 1) *
          1000000ULL;
      const std::string key =
          EncodeTsKey(TsKey{9, ts, sequence});
      std::string value;
      if (value_size == 0) {
        value = "hot-" + std::to_string(sequence);
      } else {
        value.assign(
            value_size,
            static_cast<char>('a' + (file_index % 26)));
      }
      keys.push_back(InternalKey{
          key, sequence, ValueType::kValue});
      values.push_back(value);
      expected.emplace_back(key, value);
      ++sequence;
    }
    ApplyAdditions(
        versions.get(),
        {FileAddition{
            0, BuildCustomTable(versions.get(), keys, values,
                                hot_options)}});
  };

  // 小体积文件 L0 -> L1：保持 v1 热层（tier=0，无压缩）。
  for (int file = 0; file < 4; ++file) {
    add_hot_file(file, 4, 0);
  }
  ASSERT_TRUE(versions->MaybeScheduleCompaction().ok());
  ASSERT_TRUE(versions->WaitForBackgroundWork().ok());
  const VersionPtr l1_hot = versions->CurrentVersion();
  EXPECT_TRUE(l1_hot->levels[0].empty());
  ASSERT_FALSE(l1_hot->levels[1].empty());
  for (const FileMetaData& metadata :
       l1_hot->levels[1]) {
    EXPECT_EQ(metadata.tier, 0U);
    std::unique_ptr<SSTableReader> reader;
    ASSERT_TRUE(
        SSTableReader::Open(
            versions->TableFileName(metadata.file_number),
            nullptr, &reader)
            .ok());
    EXPECT_EQ(reader->format_version(), 1U);
  }

  // 追加超过 L1 容量上限的数据，触发 L1 -> L2：
  // 热层 v1 文件在 L2 升级为 v2 冷层压缩文件。
  for (int file = 4; file < 8; ++file) {
    add_hot_file(file, 4, 700U * 1024U);
  }
  ASSERT_TRUE(versions->MaybeScheduleCompaction().ok());
  ASSERT_TRUE(versions->WaitForBackgroundWork().ok());

  const VersionPtr after = versions->CurrentVersion();
  EXPECT_TRUE(after->levels[0].empty());
  ASSERT_FALSE(after->levels[1].empty());
  ASSERT_FALSE(after->levels[2].empty());
  for (const FileMetaData& metadata :
       after->levels[1]) {
    EXPECT_EQ(metadata.tier, 0U);
    std::unique_ptr<SSTableReader> reader;
    ASSERT_TRUE(
        SSTableReader::Open(
            versions->TableFileName(metadata.file_number),
            nullptr, &reader)
            .ok());
    EXPECT_EQ(reader->format_version(), 1U);
  }
  for (const FileMetaData& metadata :
       after->levels[2]) {
    EXPECT_EQ(metadata.tier, 1U);
    std::unique_ptr<SSTableReader> reader;
    ASSERT_TRUE(
        SSTableReader::Open(
            versions->TableFileName(metadata.file_number),
            nullptr, &reader)
            .ok());
    EXPECT_EQ(reader->format_version(), 2U);
    EXPECT_EQ(reader->time_meta().tier, 1U);
    EXPECT_TRUE(reader->time_meta().has_time_meta);
  }

  std::map<std::string, std::string> collected;
  for (uint32_t level : {1U, 2U}) {
    for (const FileMetaData& metadata :
         after->levels[level]) {
      std::unique_ptr<SSTableReader> reader;
      ASSERT_TRUE(
          SSTableReader::Open(
              versions->TableFileName(metadata.file_number),
              nullptr, &reader)
              .ok());
      auto iterator = reader->NewIterator();
      for (iterator->SeekToFirst(); iterator->Valid();
           iterator->Next()) {
        collected[iterator->key().user_key] =
            iterator->value().ToString();
      }
      ASSERT_TRUE(iterator->status().ok());
    }
  }
  ASSERT_EQ(collected.size(), expected.size());
  for (const auto& entry : expected) {
    auto found = collected.find(entry.first);
    ASSERT_NE(found, collected.end());
    EXPECT_EQ(found->second, entry.second);
  }
}

TEST(VersionSetTest,
     TieredCompactionColdNonTsAndTombstonesPreserveExactEntries) {
  TempDir directory;
  VersionSetOptions options;
  options.enable_tiered_compaction = true;
  options.cold_tier_min_level = 1;
  options.cold_compression = BlockCompressionType::kMiniLz4;
  options.cold_enable_ts_columnar = true;
  options.sstable_options.format_version = 2;
  options.sstable_options.compression = BlockCompressionType::kNone;
  options.sstable_options.enable_ts_columnar = false;
  std::unique_ptr<VersionSet> versions;
  ASSERT_TRUE(
      VersionSet::Open(directory.path(), options, &versions)
          .ok());

  SSTableBuilderOptions hot_options;
  hot_options.format_version = 2;
  hot_options.tier = 0;
  hot_options.compression = BlockCompressionType::kNone;
  hot_options.enable_ts_columnar = false;

  struct ExpectedEntry {
    ValueType type;
    std::string value;
  };
  std::map<std::string, ExpectedEntry> expected;
  uint64_t sequence = 1;
  for (int file = 0;
       file < static_cast<int>(kL0CompactionTrigger);
       ++file) {
    std::vector<InternalKey> keys;
    std::vector<std::string> values;
    for (int j = 0; j < 4; ++j) {
      const uint32_t index =
          static_cast<uint32_t>(file * 4 + j);
      std::string key = "non-ts-";
      key.push_back(static_cast<char>('a' + index));
      const bool tombstone = (index % 3 == 1);
      const ValueType type =
          tombstone ? ValueType::kDeletion
                    : ValueType::kValue;
      const std::string value =
          tombstone ? std::string()
                    : "value-" + std::to_string(sequence);
      keys.push_back(
          InternalKey{key, sequence, type});
      values.push_back(value);
      expected[key] = ExpectedEntry{type, value};
      ++sequence;
    }
    ApplyAdditions(
        versions.get(),
        {FileAddition{
            0, BuildCustomTable(versions.get(), keys, values,
                                hot_options)}});
  }
  ASSERT_TRUE(versions->MaybeScheduleCompaction().ok());
  ASSERT_TRUE(versions->WaitForBackgroundWork().ok());

  const VersionPtr compacted = versions->CurrentVersion();
  EXPECT_TRUE(compacted->levels[0].empty());
  ASSERT_FALSE(compacted->levels[1].empty());
  std::map<std::string, ExpectedEntry> collected;
  bool saw_tombstone = false;
  for (const FileMetaData& metadata :
       compacted->levels[1]) {
    EXPECT_EQ(metadata.tier, 1U);
    EXPECT_FALSE(metadata.has_time_meta);
    std::unique_ptr<SSTableReader> reader;
    ASSERT_TRUE(
        SSTableReader::Open(
            versions->TableFileName(metadata.file_number),
            nullptr, &reader)
            .ok());
    EXPECT_EQ(reader->format_version(), 2U);
    EXPECT_FALSE(reader->time_meta().has_time_meta);
    EXPECT_EQ(reader->time_meta().tier, 1U);
    auto iterator = reader->NewIterator();
    for (iterator->SeekToFirst(); iterator->Valid();
         iterator->Next()) {
      const InternalKey& key = iterator->key();
      collected[key.user_key] =
          ExpectedEntry{key.type,
                        iterator->value().ToString()};
      if (key.type == ValueType::kDeletion) {
        saw_tombstone = true;
      }
    }
    ASSERT_TRUE(iterator->status().ok());
  }
  EXPECT_TRUE(saw_tombstone);
  ASSERT_EQ(collected.size(), expected.size());
  for (const auto& entry : expected) {
    auto found = collected.find(entry.first);
    ASSERT_NE(found, collected.end());
    EXPECT_EQ(found->second.type, entry.second.type);
    EXPECT_EQ(found->second.value, entry.second.value);
  }
}

TEST(VersionSetTest, RejectsInvalidTieredCompactionOptions) {
  {
    TempDir directory;
    VersionSetOptions options;
    options.enable_tiered_compaction = true;
    options.cold_tier_min_level = 0;
    std::unique_ptr<VersionSet> versions;
    EXPECT_EQ(
        VersionSet::Open(directory.path(), options, &versions)
            .code(),
        Code::kInvalidArgument);
  }
  {
    TempDir directory;
    VersionSetOptions options;
    options.enable_tiered_compaction = true;
    options.cold_tier_min_level = kNumLevels;
    std::unique_ptr<VersionSet> versions;
    EXPECT_EQ(
        VersionSet::Open(directory.path(), options, &versions)
            .code(),
        Code::kInvalidArgument);
  }
  {
    TempDir directory;
    VersionSetOptions options;
    options.enable_tiered_compaction = true;
    options.cold_compression =
        static_cast<BlockCompressionType>(9);
    std::unique_ptr<VersionSet> versions;
    EXPECT_EQ(
        VersionSet::Open(directory.path(), options, &versions)
            .code(),
        Code::kInvalidArgument);
  }
  {
    TempDir directory;
    VersionSetOptions options;
    options.enable_tiered_compaction = true;
    options.cold_compression =
        BlockCompressionType::kTsColumnar;
    std::unique_ptr<VersionSet> versions;
    EXPECT_EQ(
        VersionSet::Open(directory.path(), options, &versions)
            .code(),
        Code::kInvalidArgument);
  }
  {
    TempDir directory;
    VersionSetOptions options;
    options.enable_tiered_compaction = false;
    options.cold_compression =
        static_cast<BlockCompressionType>(9);
    std::unique_ptr<VersionSet> versions;
    EXPECT_EQ(
        VersionSet::Open(directory.path(), options, &versions)
            .code(),
        Code::kInvalidArgument);
  }
  {
    TempDir directory;
    VersionSetOptions options;
    options.enable_tiered_compaction = false;
    options.cold_tier_min_level = 0;
    std::unique_ptr<VersionSet> versions;
    EXPECT_TRUE(
        VersionSet::Open(directory.path(), options, &versions)
            .ok());
  }
}

}  // namespace
}  // namespace raftkv
