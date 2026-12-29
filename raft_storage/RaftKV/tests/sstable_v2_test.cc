#include "raftkv/storage/sstable.h"

#include <gtest/gtest.h>

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "raftkv/common/coding.h"
#include "raftkv/common/crc32.h"
#include "raftkv/storage/lru_cache.h"
#include "raftkv/storage/ts_block.h"
#include "raftkv/storage/ts_key_codec.h"

namespace raftkv {
namespace {

class TempDir {
 public:
  TempDir() {
    char pattern[] = "/tmp/raftkv-sstable-v2-XXXXXX";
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

struct V2Handle {
  uint64_t offset = 0;
  uint32_t size = 0;
};

struct V2FooterFields {
  uint64_t filter_offset = 0;
  uint64_t filter_size = 0;
  uint64_t index_offset = 0;
  uint64_t index_size = 0;
  uint64_t entry_count = 0;
  uint64_t meta_offset = 0;
  uint64_t meta_size = 0;
};

std::string ReadFile(const std::string& path) {
  std::ifstream input(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(input),
                     std::istreambuf_iterator<char>());
}

bool WriteFile(const std::string& path, const std::string& data) {
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  if (!output) {
    return false;
  }
  output.write(data.data(), static_cast<std::streamsize>(data.size()));
  return output.good();
}

bool MutateByte(const std::string& path, uint64_t offset,
                unsigned char mask) {
  const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
  if (fd < 0) {
    return false;
  }
  unsigned char value = 0;
  bool ok = ::pread(fd, &value, sizeof(value),
                    static_cast<off_t>(offset)) ==
            static_cast<ssize_t>(sizeof(value));
  value ^= mask;
  ok = ok &&
       ::pwrite(fd, &value, sizeof(value),
                static_cast<off_t>(offset)) ==
           static_cast<ssize_t>(sizeof(value));
  ::close(fd);
  return ok;
}

V2FooterFields ParseV2Footer(const std::string& file) {
  V2FooterFields fields;
  if (file.size() < kSSTableFooterSizeV2) {
    return fields;
  }
  const char* footer =
      file.data() + (file.size() - kSSTableFooterSizeV2);
  fields.filter_offset = DecodeFixed64(footer);
  fields.filter_size = DecodeFixed64(footer + 8);
  fields.index_offset = DecodeFixed64(footer + 16);
  fields.index_size = DecodeFixed64(footer + 24);
  fields.entry_count = DecodeFixed64(footer + 32);
  fields.meta_offset = DecodeFixed64(footer + 40);
  fields.meta_size = DecodeFixed64(footer + 48);
  return fields;
}

std::vector<V2Handle> ReadV2IndexHandles(const std::string& file,
                                         const V2FooterFields& footer) {
  std::vector<V2Handle> handles;
  if (footer.index_size < kSSTableBlockTrailerSize ||
      footer.index_offset > file.size() ||
      footer.index_size > file.size() - footer.index_offset) {
    return handles;
  }
  const size_t payload_size = static_cast<size_t>(footer.index_size) -
                              kSSTableBlockTrailerSize;
  const char* payload = file.data() + footer.index_offset;
  constexpr size_t kFixedSize = 4 + 8 + 1 + 8 + 4;
  size_t position = 0;
  while (position < payload_size) {
    if (payload_size - position < kFixedSize) {
      return {};
    }
    const uint32_t key_size =
        DecodeFixed32(payload + position);
    if (payload_size - position - kFixedSize < key_size) {
      return {};
    }
    const char* handle_pos =
        payload + position + 4 + key_size + 8 + 1;
    V2Handle handle;
    handle.offset = DecodeFixed64(handle_pos);
    handle.size = DecodeFixed32(handle_pos + sizeof(uint64_t));
    handles.push_back(handle);
    position += kFixedSize + key_size;
  }
  return handles;
}

bool ReadV2BlockCompression(const std::string& file,
                            const V2Handle& handle,
                            bool* compressed, uint8_t* type) {
  if (handle.size < kSSTableBlockTrailerSize ||
      handle.offset > file.size() ||
      handle.size > file.size() - handle.offset) {
    return false;
  }
  const char* block = file.data() + handle.offset;
  const size_t trailer_offset =
      static_cast<size_t>(handle.size) - kSSTableBlockTrailerSize;
  const uint32_t word = DecodeFixed32(block + trailer_offset);
  *compressed = (word & 0x80000000U) != 0;
  *type = *compressed
              ? static_cast<uint8_t>(
                    static_cast<unsigned char>(block[0]))
              : static_cast<uint8_t>(BlockCompressionType::kNone);
  return true;
}

std::string KeyFor(int i) {
  std::string digits = std::to_string(i);
  return "key-" + std::string(10 - digits.size(), '0') + digits;
}

std::string ValueFor(int i) {
  return "value-" + std::to_string(i);
}

InternalKey MakeTickKey(int i, uint32_t symbol, uint64_t base_ts) {
  TsKey ts_key;
  ts_key.symbol_id = symbol;
  ts_key.bucket_ts_ns =
      base_ts + static_cast<uint64_t>(i) * 1000000ULL;
  ts_key.seq = static_cast<uint64_t>(i) + 1;
  InternalKey key;
  key.user_key = EncodeTsKey(ts_key);
  key.sequence = static_cast<uint64_t>(i) + 1000;
  key.type = ValueType::kValue;
  return key;
}

std::string TickValueFor(int i) {
  TickValue tick;
  tick.price = 100.0 + static_cast<double>(i) * 0.01;
  tick.bid = tick.price - 0.005;
  tick.ask = tick.price + 0.005;
  tick.volume = static_cast<int64_t>(i) * 100;
  return EncodeTickValue(tick);
}

TEST(SSTableV2Test, ReadsV1Compatibly) {
  TempDir directory;
  const std::string path = directory.Path("v1.sst");
  constexpr int kEntryCount = 200;

  SSTableBuilder builder(path, 256);
  for (int i = 0; i < kEntryCount; ++i) {
    ASSERT_TRUE(builder
                    .Add(InternalKey{KeyFor(i),
                                     static_cast<uint64_t>(i + 1),
                                     ValueType::kValue},
                         Slice(ValueFor(i)))
                    .ok());
  }
  ASSERT_TRUE(builder.Finish().ok());

  const std::string file = ReadFile(path);
  ASSERT_GE(file.size(), kSSTableFooterSize);
  EXPECT_EQ(DecodeFixed64(file.data() + file.size() - 8),
            kSSTableMagicV1);

  auto cache = std::make_shared<LRUCache>(1U * 1024U * 1024U);
  std::unique_ptr<SSTableReader> reader;
  ASSERT_TRUE(SSTableReader::Open(path, cache, &reader).ok());
  EXPECT_EQ(reader->format_version(), 1U);
  EXPECT_FALSE(reader->time_meta().has_time_meta);
  EXPECT_EQ(reader->time_meta().min_ts_ns, 0U);
  EXPECT_EQ(reader->time_meta().max_ts_ns, 0U);
  EXPECT_EQ(reader->time_meta().min_symbol, 0U);
  EXPECT_EQ(reader->time_meta().max_symbol, 0U);
  EXPECT_EQ(reader->time_meta().tier, 0U);
  EXPECT_EQ(reader->EntryCount(),
            static_cast<uint64_t>(kEntryCount));

  for (int i = 0; i < kEntryCount; ++i) {
    SSTableLookupResult result;
    const Status status = reader->Get(Slice(KeyFor(i)), &result);
    ASSERT_TRUE(status.ok()) << status.ToString();
    EXPECT_EQ(result.key.user_key, KeyFor(i));
    EXPECT_EQ(result.key.sequence, static_cast<uint64_t>(i + 1));
    EXPECT_EQ(result.key.type, ValueType::kValue);
    EXPECT_EQ(result.value, ValueFor(i));
  }

  auto iterator = reader->NewIterator();
  iterator->SeekToFirst();
  for (int i = 0; i < kEntryCount; ++i) {
    ASSERT_TRUE(iterator->Valid()) << i;
    EXPECT_EQ(iterator->key().user_key, KeyFor(i));
    EXPECT_EQ(iterator->key().sequence,
              static_cast<uint64_t>(i + 1));
    EXPECT_EQ(iterator->key().type, ValueType::kValue);
    EXPECT_EQ(iterator->value().ToString(), ValueFor(i));
    iterator->Next();
  }
  EXPECT_FALSE(iterator->Valid());
  EXPECT_TRUE(iterator->status().ok());
}

TEST(SSTableV2Test, V2NoneRoundTrip) {
  TempDir directory;
  const std::string path = directory.Path("v2-none.sst");
  constexpr int kEntryCount = 300;

  SSTableBuilderOptions options;
  options.format_version = 2;
  options.block_size = 256;
  options.tier = 7;
  SSTableBuilder builder(path, options);
  for (int i = 0; i < kEntryCount; ++i) {
    ASSERT_TRUE(builder
                    .Add(InternalKey{KeyFor(i),
                                     static_cast<uint64_t>(i + 1),
                                     ValueType::kValue},
                         Slice(ValueFor(i)))
                    .ok());
  }
  ASSERT_TRUE(builder.Finish().ok());

  const std::string file = ReadFile(path);
  ASSERT_GE(file.size(), kSSTableFooterSizeV2);
  EXPECT_EQ(DecodeFixed64(file.data() + file.size() - 8),
            kSSTableMagicV2);
  const V2FooterFields footer = ParseV2Footer(file);
  EXPECT_EQ(footer.entry_count,
            static_cast<uint64_t>(kEntryCount));
  EXPECT_GT(footer.meta_size, 0U);

  auto cache = std::make_shared<LRUCache>(1U * 1024U * 1024U);
  std::unique_ptr<SSTableReader> reader;
  ASSERT_TRUE(SSTableReader::Open(path, cache, &reader).ok());
  EXPECT_EQ(reader->format_version(), 2U);
  EXPECT_FALSE(reader->time_meta().has_time_meta);
  EXPECT_EQ(reader->time_meta().tier, 7U);

  for (int i = 0; i < kEntryCount; ++i) {
    SSTableLookupResult result;
    const Status status = reader->Get(Slice(KeyFor(i)), &result);
    ASSERT_TRUE(status.ok()) << status.ToString();
    EXPECT_EQ(result.key.user_key, KeyFor(i));
    EXPECT_EQ(result.key.sequence, static_cast<uint64_t>(i + 1));
    EXPECT_EQ(result.value, ValueFor(i));
  }
  auto iterator = reader->NewIterator();
  iterator->SeekToFirst();
  for (int i = 0; i < kEntryCount; ++i) {
    ASSERT_TRUE(iterator->Valid()) << i;
    EXPECT_EQ(iterator->key().user_key, KeyFor(i));
    EXPECT_EQ(iterator->key().sequence,
              static_cast<uint64_t>(i + 1));
    EXPECT_EQ(iterator->value().ToString(), ValueFor(i));
    iterator->Next();
  }
  EXPECT_FALSE(iterator->Valid());
  EXPECT_TRUE(iterator->status().ok());
}

TEST(SSTableV2Test, V2MiniLz4CompressesRepetitiveData) {
  TempDir directory;
  const std::string v1_path = directory.Path("v1-repetitive.sst");
  const std::string v2_path = directory.Path("v2-repetitive.sst");
  constexpr int kEntryCount = 400;

  SSTableBuilder v1_builder(v1_path, 1024);
  SSTableBuilderOptions options;
  options.format_version = 2;
  options.block_size = 1024;
  options.compression = BlockCompressionType::kMiniLz4;
  SSTableBuilder v2_builder(v2_path, options);
  for (int i = 0; i < kEntryCount; ++i) {
    const std::string value(300, 'a');
    const InternalKey key{KeyFor(i),
                          static_cast<uint64_t>(i + 1),
                          ValueType::kValue};
    ASSERT_TRUE(v1_builder.Add(key, Slice(value)).ok());
    ASSERT_TRUE(v2_builder.Add(key, Slice(value)).ok());
  }
  ASSERT_TRUE(v1_builder.Finish().ok());
  ASSERT_TRUE(v2_builder.Finish().ok());

  const std::string v1_file = ReadFile(v1_path);
  const std::string v2_file = ReadFile(v2_path);
  EXPECT_LT(v2_file.size(), v1_file.size());

  const V2FooterFields footer = ParseV2Footer(v2_file);
  const std::vector<V2Handle> handles =
      ReadV2IndexHandles(v2_file, footer);
  ASSERT_FALSE(handles.empty());
  bool compressed = false;
  uint8_t type = 0;
  ASSERT_TRUE(ReadV2BlockCompression(v2_file, handles[0],
                                     &compressed, &type));
  EXPECT_TRUE(compressed);
  EXPECT_EQ(type,
            static_cast<uint8_t>(BlockCompressionType::kMiniLz4));

  auto cache = std::make_shared<LRUCache>(1U * 1024U * 1024U);
  std::unique_ptr<SSTableReader> reader;
  ASSERT_TRUE(SSTableReader::Open(v2_path, cache, &reader).ok());
  EXPECT_EQ(reader->format_version(), 2U);
  for (int i = 0; i < kEntryCount; ++i) {
    SSTableLookupResult result;
    const Status status = reader->Get(Slice(KeyFor(i)), &result);
    ASSERT_TRUE(status.ok()) << status.ToString();
    EXPECT_EQ(result.key.sequence, static_cast<uint64_t>(i + 1));
    EXPECT_EQ(result.value, std::string(300, 'a'));
  }
  auto iterator = reader->NewIterator();
  iterator->SeekToFirst();
  for (int i = 0; i < kEntryCount; ++i) {
    ASSERT_TRUE(iterator->Valid()) << i;
    EXPECT_EQ(iterator->key().user_key, KeyFor(i));
    EXPECT_EQ(iterator->key().sequence,
              static_cast<uint64_t>(i + 1));
    EXPECT_EQ(iterator->value().ToString(),
              std::string(300, 'a'));
    iterator->Next();
  }
  EXPECT_FALSE(iterator->Valid());
  EXPECT_TRUE(iterator->status().ok());
}

TEST(SSTableV2Test, V2MiniLz4RandomFallsBackToNone) {
  TempDir directory;
  const std::string path = directory.Path("v2-random.sst");
  constexpr int kEntryCount = 64;
  constexpr size_t kKeySize = 16;
  constexpr size_t kValueSize = 8192;

  std::mt19937 random(0x5A17C0DEU);
  std::uniform_int_distribution<int> byte_distribution(0, 255);
  std::vector<std::string> keys(static_cast<size_t>(kEntryCount));
  for (std::string& key : keys) {
    key.resize(kKeySize);
    for (size_t j = 0; j < kKeySize; ++j) {
      key[j] = static_cast<char>(byte_distribution(random));
    }
  }
  std::sort(keys.begin(), keys.end());
  for (size_t i = 1; i < keys.size(); ++i) {
    ASSERT_NE(keys[i - 1], keys[i]);
  }
  std::vector<std::string> values;
  values.reserve(static_cast<size_t>(kEntryCount));

  // 每块只放一条随机记录，避免块头结构被压缩后干扰回退判定。
  SSTableBuilderOptions options;
  options.format_version = 2;
  options.block_size = 64;
  options.compression = BlockCompressionType::kMiniLz4;
  SSTableBuilder builder(path, options);
  for (int i = 0; i < kEntryCount; ++i) {
    std::string value(kValueSize, '\0');
    for (size_t j = 0; j < kValueSize; ++j) {
      value[j] =
          static_cast<char>(byte_distribution(random));
    }
    values.push_back(value);
    ASSERT_TRUE(builder
                    .Add(InternalKey{keys[static_cast<size_t>(i)],
                                     static_cast<uint64_t>(i + 1),
                                     ValueType::kValue},
                         Slice(value))
                    .ok());
  }
  ASSERT_TRUE(builder.Finish().ok());

  const std::string file = ReadFile(path);
  const V2FooterFields footer = ParseV2Footer(file);
  const std::vector<V2Handle> handles =
      ReadV2IndexHandles(file, footer);
  EXPECT_EQ(handles.size(), static_cast<size_t>(kEntryCount));
  for (const V2Handle& handle : handles) {
    bool compressed = true;
    uint8_t type = 0;
    ASSERT_TRUE(ReadV2BlockCompression(file, handle, &compressed,
                                       &type));
    EXPECT_FALSE(compressed);
    EXPECT_EQ(type,
              static_cast<uint8_t>(BlockCompressionType::kNone));
  }

  auto cache = std::make_shared<LRUCache>(1U * 1024U * 1024U);
  std::unique_ptr<SSTableReader> reader;
  ASSERT_TRUE(SSTableReader::Open(path, cache, &reader).ok());
  EXPECT_EQ(reader->format_version(), 2U);
  for (int i = 0; i < kEntryCount; ++i) {
    const size_t index = static_cast<size_t>(i);
    SSTableLookupResult result;
    const Status status =
        reader->Get(Slice(keys[index]), &result);
    ASSERT_TRUE(status.ok()) << status.ToString();
    EXPECT_EQ(result.key.user_key, keys[index]);
    EXPECT_EQ(result.key.sequence, static_cast<uint64_t>(i + 1));
    EXPECT_EQ(result.value, values[index]);
  }
  auto iterator = reader->NewIterator();
  iterator->SeekToFirst();
  for (int i = 0; i < kEntryCount; ++i) {
    const size_t index = static_cast<size_t>(i);
    ASSERT_TRUE(iterator->Valid()) << i;
    EXPECT_EQ(iterator->key().user_key, keys[index]);
    EXPECT_EQ(iterator->key().sequence,
              static_cast<uint64_t>(i + 1));
    EXPECT_EQ(iterator->value().ToString(), values[index]);
    iterator->Next();
  }
  EXPECT_FALSE(iterator->Valid());
  EXPECT_TRUE(iterator->status().ok());
}

TEST(SSTableV2Test, V2TsColumnarRoundTripAndTimeMeta) {
  TempDir directory;
  const std::string v1_path = directory.Path("ticks-v1.sst");
  const std::string v2_path = directory.Path("ticks-v2.sst");
  constexpr int kEntryCount = 1000;
  constexpr uint32_t kSymbol = 42;
  constexpr uint64_t kBaseTs = 1700000000000000000ULL;

  SSTableBuilderOptions v1_options;
  SSTableBuilderOptions v2_options;
  v2_options.format_version = 2;
  v2_options.enable_ts_columnar = true;
  v2_options.tier = 3;
  SSTableBuilder v1_builder(v1_path, v1_options);
  SSTableBuilder v2_builder(v2_path, v2_options);
  for (int i = 0; i < kEntryCount; ++i) {
    const InternalKey key = MakeTickKey(i, kSymbol, kBaseTs);
    const std::string value = TickValueFor(i);
    ASSERT_TRUE(v1_builder.Add(key, Slice(value)).ok());
    ASSERT_TRUE(v2_builder.Add(key, Slice(value)).ok());
  }
  ASSERT_TRUE(v1_builder.Finish().ok());
  ASSERT_TRUE(v2_builder.Finish().ok());

  const std::string v1_file = ReadFile(v1_path);
  const std::string v2_file = ReadFile(v2_path);
  EXPECT_LT(v2_file.size() * 4, v1_file.size() * 3);

  const V2FooterFields footer = ParseV2Footer(v2_file);
  const std::vector<V2Handle> handles =
      ReadV2IndexHandles(v2_file, footer);
  ASSERT_FALSE(handles.empty());
  bool compressed = false;
  uint8_t type = 0;
  ASSERT_TRUE(ReadV2BlockCompression(v2_file, handles[0],
                                     &compressed, &type));
  EXPECT_TRUE(compressed);
  EXPECT_EQ(type,
            static_cast<uint8_t>(BlockCompressionType::kTsColumnar));

  auto cache = std::make_shared<LRUCache>(1U * 1024U * 1024U);
  std::unique_ptr<SSTableReader> reader;
  ASSERT_TRUE(SSTableReader::Open(v2_path, cache, &reader).ok());
  EXPECT_EQ(reader->format_version(), 2U);
  EXPECT_EQ(reader->EntryCount(),
            static_cast<uint64_t>(kEntryCount));
  const SSTableTimeMeta& meta = reader->time_meta();
  EXPECT_TRUE(meta.has_time_meta);
  EXPECT_EQ(meta.min_ts_ns, kBaseTs);
  EXPECT_EQ(meta.max_ts_ns,
            kBaseTs +
                static_cast<uint64_t>(kEntryCount - 1) * 1000000ULL);
  EXPECT_EQ(meta.min_symbol, kSymbol);
  EXPECT_EQ(meta.max_symbol, kSymbol);
  EXPECT_EQ(meta.tier, 3U);

  for (int i = 0; i < kEntryCount; ++i) {
    const InternalKey expected_key = MakeTickKey(i, kSymbol, kBaseTs);
    const std::string expected_value = TickValueFor(i);
    SSTableLookupResult result;
    const Status status =
        reader->Get(Slice(expected_key.user_key), &result);
    ASSERT_TRUE(status.ok()) << status.ToString();
    EXPECT_EQ(result.key.user_key, expected_key.user_key);
    EXPECT_EQ(result.key.sequence, expected_key.sequence);
    EXPECT_EQ(result.key.type, ValueType::kValue);
    EXPECT_EQ(result.value, expected_value);
    TickValue decoded;
    ASSERT_TRUE(
        DecodeTickValue(Slice(result.value), &decoded).ok());
    TickValue expected_tick;
    ASSERT_TRUE(
        DecodeTickValue(Slice(expected_value), &expected_tick).ok());
    EXPECT_EQ(decoded.price, expected_tick.price);
    EXPECT_EQ(decoded.bid, expected_tick.bid);
    EXPECT_EQ(decoded.ask, expected_tick.ask);
    EXPECT_EQ(decoded.volume, expected_tick.volume);
  }

  auto iterator = reader->NewIterator();
  iterator->SeekToFirst();
  for (int i = 0; i < kEntryCount; ++i) {
    const InternalKey expected_key = MakeTickKey(i, kSymbol, kBaseTs);
    const std::string expected_value = TickValueFor(i);
    ASSERT_TRUE(iterator->Valid()) << i;
    EXPECT_EQ(iterator->key().user_key, expected_key.user_key);
    EXPECT_EQ(iterator->key().sequence, expected_key.sequence);
    EXPECT_EQ(iterator->key().type, ValueType::kValue);
    EXPECT_EQ(iterator->value().ToString(), expected_value);
    iterator->Next();
  }
  EXPECT_FALSE(iterator->Valid());
  EXPECT_TRUE(iterator->status().ok());
}

TEST(SSTableV2Test, TsColumnarFallsBackForTombstone) {
  TempDir directory;
  const std::string path = directory.Path("ticks-tombstone.sst");
  constexpr uint32_t kSymbol = 9;
  constexpr uint64_t kBaseTs = 1700000000000000000ULL;

  SSTableBuilderOptions options;
  options.format_version = 2;
  options.block_size = 64U * 1024U;
  options.enable_ts_columnar = true;
  options.compression = BlockCompressionType::kNone;
  SSTableBuilder builder(path, options);

  std::vector<InternalKey> keys;
  std::vector<std::string> values;
  for (int i = 0; i < 30; ++i) {
    const InternalKey key = MakeTickKey(i, kSymbol, kBaseTs);
    const std::string value = TickValueFor(i);
    ASSERT_TRUE(builder.Add(key, Slice(value)).ok());
    keys.push_back(key);
    values.push_back(value);
  }
  InternalKey tombstone = MakeTickKey(30, kSymbol, kBaseTs);
  tombstone.type = ValueType::kDeletion;
  ASSERT_TRUE(builder.Add(tombstone, Slice("ignored")).ok());
  keys.push_back(tombstone);
  values.emplace_back();
  for (int i = 31; i < 61; ++i) {
    const InternalKey key = MakeTickKey(i, kSymbol, kBaseTs);
    const std::string value = TickValueFor(i);
    ASSERT_TRUE(builder.Add(key, Slice(value)).ok());
    keys.push_back(key);
    values.push_back(value);
  }
  ASSERT_TRUE(builder.Finish().ok());

  const std::string file = ReadFile(path);
  const V2FooterFields footer = ParseV2Footer(file);
  const std::vector<V2Handle> handles =
      ReadV2IndexHandles(file, footer);
  ASSERT_EQ(handles.size(), 1U);
  bool compressed = false;
  uint8_t type = 0;
  ASSERT_TRUE(ReadV2BlockCompression(file, handles[0],
                                     &compressed, &type));
  EXPECT_FALSE(compressed);
  EXPECT_EQ(type,
            static_cast<uint8_t>(BlockCompressionType::kNone));

  std::unique_ptr<SSTableReader> reader;
  ASSERT_TRUE(SSTableReader::Open(path, nullptr, &reader).ok());
  EXPECT_EQ(reader->EntryCount(), keys.size());
  EXPECT_TRUE(reader->time_meta().has_time_meta);

  SSTableLookupResult result;
  const Status tombstone_status =
      reader->Get(Slice(tombstone.user_key), &result);
  ASSERT_TRUE(tombstone_status.ok()) << tombstone_status.ToString();
  EXPECT_EQ(result.key.type, ValueType::kDeletion);
  EXPECT_EQ(result.key.sequence, tombstone.sequence);
  EXPECT_TRUE(result.value.empty());

  auto iterator = reader->NewIterator();
  iterator->SeekToFirst();
  for (size_t i = 0; i < keys.size(); ++i) {
    ASSERT_TRUE(iterator->Valid()) << i;
    EXPECT_EQ(iterator->key().user_key, keys[i].user_key);
    EXPECT_EQ(iterator->key().sequence, keys[i].sequence);
    EXPECT_EQ(iterator->key().type, keys[i].type);
    EXPECT_EQ(iterator->value().ToString(), values[i]);
    iterator->Next();
  }
  EXPECT_FALSE(iterator->Valid());
  EXPECT_TRUE(iterator->status().ok());
}

TEST(SSTableV2Test, TsColumnarFallsBackForNonTickEntry) {
  TempDir directory;
  const std::string path = directory.Path("ticks-nontick.sst");
  constexpr uint32_t kSymbol = 5;
  constexpr uint64_t kBaseTs = 1700000000000000000ULL;

  SSTableBuilderOptions options;
  options.format_version = 2;
  options.block_size = 64U * 1024U;
  options.enable_ts_columnar = true;
  options.compression = BlockCompressionType::kMiniLz4;
  SSTableBuilder builder(path, options);

  std::vector<InternalKey> keys;
  std::vector<std::string> values;
  for (int i = 0; i < 20; ++i) {
    const InternalKey key = MakeTickKey(i, kSymbol, kBaseTs);
    const std::string value = TickValueFor(i);
    ASSERT_TRUE(builder.Add(key, Slice(value)).ok());
    keys.push_back(key);
    values.push_back(value);
  }
  // 合法 TsKey 但 value 非 32B TickValue，应触发列式回退并保证无损。
  const InternalKey short_ts_key = MakeTickKey(20, kSymbol, kBaseTs);
  const std::string short_ts_value = "non-tick-ts-value";
  ASSERT_TRUE(builder.Add(short_ts_key, Slice(short_ts_value)).ok());
  keys.push_back(short_ts_key);
  values.push_back(short_ts_value);
  const InternalKey plain_key{"zzz-non-tick", 77, ValueType::kValue};
  const std::string plain_value = "plain-value";
  ASSERT_TRUE(builder.Add(plain_key, Slice(plain_value)).ok());
  keys.push_back(plain_key);
  values.push_back(plain_value);
  ASSERT_TRUE(builder.Finish().ok());

  std::unique_ptr<SSTableReader> reader;
  ASSERT_TRUE(SSTableReader::Open(path, nullptr, &reader).ok());
  EXPECT_EQ(reader->EntryCount(), keys.size());
  EXPECT_FALSE(reader->time_meta().has_time_meta);

  SSTableLookupResult result;
  ASSERT_TRUE(reader->Get(Slice(plain_key.user_key), &result).ok());
  EXPECT_EQ(result.key.sequence, plain_key.sequence);
  EXPECT_EQ(result.value, plain_value);

  auto iterator = reader->NewIterator();
  iterator->SeekToFirst();
  for (size_t i = 0; i < keys.size(); ++i) {
    ASSERT_TRUE(iterator->Valid()) << i;
    EXPECT_EQ(iterator->key().user_key, keys[i].user_key);
    EXPECT_EQ(iterator->key().sequence, keys[i].sequence);
    EXPECT_EQ(iterator->key().type, ValueType::kValue);
    EXPECT_EQ(iterator->value().ToString(), values[i]);
    iterator->Next();
  }
  EXPECT_FALSE(iterator->Valid());
  EXPECT_TRUE(iterator->status().ok());

  // 空 v2 SSTable 往返校验。
  const std::string empty_path = directory.Path("empty-v2.sst");
  SSTableBuilder empty_builder(empty_path, options);
  ASSERT_TRUE(empty_builder.Finish().ok());
  std::unique_ptr<SSTableReader> empty_reader;
  ASSERT_TRUE(
      SSTableReader::Open(empty_path, nullptr, &empty_reader).ok());
  EXPECT_EQ(empty_reader->format_version(), 2U);
  EXPECT_EQ(empty_reader->EntryCount(), 0U);
  EXPECT_FALSE(empty_reader->time_meta().has_time_meta);
  EXPECT_EQ(empty_reader->Get(Slice("missing"), &result).code(),
            Code::kNotFound);
  auto empty_iterator = empty_reader->NewIterator();
  empty_iterator->SeekToFirst();
  EXPECT_FALSE(empty_iterator->Valid());
  EXPECT_TRUE(empty_iterator->status().ok());
}

TEST(SSTableV2Test, DetectsV2CorruptionCases) {
  TempDir directory;
  const std::string original = directory.Path("v2-original.sst");
  constexpr int kEntryCount = 200;

  SSTableBuilderOptions options;
  options.format_version = 2;
  options.block_size = 512;
  options.compression = BlockCompressionType::kMiniLz4;
  SSTableBuilder builder(original, options);
  for (int i = 0; i < kEntryCount; ++i) {
    const std::string value(200, 'a');
    ASSERT_TRUE(builder
                    .Add(InternalKey{KeyFor(i),
                                     static_cast<uint64_t>(i + 1),
                                     ValueType::kValue},
                         Slice(value))
                    .ok());
  }
  ASSERT_TRUE(builder.Finish().ok());

  const std::string file = ReadFile(original);
  ASSERT_GE(file.size(), kSSTableFooterSizeV2);
  EXPECT_EQ(DecodeFixed64(file.data() + file.size() - 8),
            kSSTableMagicV2);
  const V2FooterFields footer = ParseV2Footer(file);
  const std::vector<V2Handle> handles =
      ReadV2IndexHandles(file, footer);
  ASSERT_FALSE(handles.empty());

  bool first_compressed = false;
  uint8_t first_type = 0;
  ASSERT_TRUE(ReadV2BlockCompression(file, handles[0],
                                     &first_compressed, &first_type));
  ASSERT_TRUE(first_compressed);
  EXPECT_EQ(first_type,
            static_cast<uint8_t>(BlockCompressionType::kMiniLz4));

  // Footer 单比特翻转。
  const std::string footer_path = directory.Path("bad-footer.sst");
  ASSERT_TRUE(WriteFile(footer_path, file));
  ASSERT_TRUE(MutateByte(
      footer_path,
      file.size() - kSSTableFooterSizeV2 + 1, 0x01));
  std::unique_ptr<SSTableReader> reader;
  EXPECT_EQ(SSTableReader::Open(footer_path, nullptr, &reader).code(),
            Code::kCorruption);

  const std::string magic_path = directory.Path("bad-magic.sst");
  ASSERT_TRUE(WriteFile(magic_path, file));
  ASSERT_TRUE(MutateByte(magic_path, file.size() - 1, 0x01));
  EXPECT_EQ(SSTableReader::Open(magic_path, nullptr, &reader).code(),
            Code::kCorruption);

  // Data block 单比特翻转（读取时触发 Crc32c 校验失败）。
  const std::string data_path = directory.Path("bad-data.sst");
  ASSERT_TRUE(WriteFile(data_path, file));
  ASSERT_TRUE(MutateByte(data_path, handles[0].offset + 2, 0x01));
  ASSERT_TRUE(SSTableReader::Open(data_path, nullptr, &reader).ok());
  SSTableLookupResult result;
  EXPECT_EQ(reader->Get(Slice(KeyFor(0)), &result).code(),
            Code::kCorruption);

  // 压缩头 uncompressed_size 解压炸弹，重算 Crc32c 以绕过校验。
  const std::string bomb_path = directory.Path("bomb.sst");
  std::string bomb_file = file;
  const size_t stored_size =
      static_cast<size_t>(handles[0].size) - kSSTableBlockTrailerSize;
  const size_t block_offset = static_cast<size_t>(handles[0].offset);
  char size_buf[sizeof(uint32_t)];
  EncodeFixed32(size_buf,
                static_cast<uint32_t>(kSSTableMaxBlockSize + 1));
  std::memcpy(&bomb_file[block_offset + 1], size_buf,
              sizeof(size_buf));
  char crc_buf[sizeof(uint32_t)];
  EncodeFixed32(crc_buf,
                Crc32c(bomb_file.data() + block_offset,
                       stored_size));
  std::memcpy(&bomb_file[block_offset + stored_size +
                         sizeof(uint32_t)],
              crc_buf, sizeof(crc_buf));
  ASSERT_TRUE(WriteFile(bomb_path, bomb_file));
  ASSERT_TRUE(SSTableReader::Open(bomb_path, nullptr, &reader).ok());
  const Status bomb_status = reader->Get(Slice(KeyFor(0)), &result);
  EXPECT_EQ(bomb_status.code(), Code::kCorruption);
  EXPECT_NE(bomb_status.message().find("uncompressed"), std::string::npos)
      << bomb_status.ToString();

  // Meta 块单比特翻转。
  ASSERT_GT(footer.meta_size, 0U);
  const std::string meta_path = directory.Path("bad-meta.sst");
  ASSERT_TRUE(WriteFile(meta_path, file));
  ASSERT_TRUE(MutateByte(meta_path, footer.meta_offset, 0x01));
  EXPECT_EQ(SSTableReader::Open(meta_path, nullptr, &reader).code(),
            Code::kCorruption);

  // 截断文件。
  const std::string trunc_path = directory.Path("truncated.sst");
  ASSERT_TRUE(WriteFile(trunc_path, file));
  std::error_code ec;
  std::filesystem::resize_file(trunc_path, file.size() - 10, ec);
  ASSERT_FALSE(ec);
  EXPECT_EQ(SSTableReader::Open(trunc_path, nullptr, &reader).code(),
            Code::kCorruption);

  const std::string tiny_path = directory.Path("tiny.sst");
  ASSERT_TRUE(WriteFile(tiny_path, file));
  std::filesystem::resize_file(tiny_path, 8, ec);
  ASSERT_FALSE(ec);
  EXPECT_EQ(SSTableReader::Open(tiny_path, nullptr, &reader).code(),
            Code::kCorruption);
}

}  // namespace
}  // namespace raftkv
