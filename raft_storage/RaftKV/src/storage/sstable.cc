#include "raftkv/storage/sstable.h"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include "raftkv/common/coding.h"
#include "raftkv/common/crc32.h"
#include "raftkv/common/mini_lz4.h"
#include "raftkv/storage/bloom_filter.h"
#include "raftkv/storage/lru_cache.h"
#include "raftkv/storage/ts_block.h"

namespace raftkv {
namespace {

constexpr uint8_t kCachedBlockFormatRaw = 0;
constexpr uint8_t kCachedBlockFormatTsColumnar = 1;
constexpr size_t kSSTableTimeMetaPayloadSize = 33;
constexpr uint32_t kCompressedFlagMask = 0x80000000U;
constexpr uint32_t kBlockSizeMask = 0x7FFFFFFFU;
constexpr size_t kSSTableV2MaxBlockFileSize =
    kSSTableMaxBlockSize + kSSTableBlockCompressionHeaderSize +
    kSSTableBlockTrailerSize;

struct BlockHandle {
  uint64_t offset = 0;
  uint32_t size = 0;
};

struct IndexEntry {
  InternalKey last_key;
  BlockHandle block;
};

struct BlockEntry {
  InternalKey key;
  std::string value;
};

struct Footer {
  uint64_t filter_offset = 0;
  uint64_t filter_size = 0;
  uint64_t index_offset = 0;
  uint64_t index_size = 0;
  uint64_t entry_count = 0;
  uint64_t meta_offset = 0;
  uint64_t meta_size = 0;
};

Status MakeSSTableIoError(const char* operation) {
  return Status::IOError(
      std::string(operation) + ": " + std::strerror(errno));
}

bool RangeFits(uint64_t offset, uint64_t size, uint64_t limit) {
  return offset <= limit && size <= limit - offset;
}

Status AppendBlock(Slice payload, std::string* output) {
  if (output == nullptr) {
    return Status::InvalidArgument("sstable block output is null");
  }
  if (payload.size() > kSSTableMaxBlockSize ||
      payload.size() > std::numeric_limits<uint32_t>::max()) {
    return Status::InvalidArgument("sstable block is too large");
  }

  std::string block(kSSTableBlockTrailerSize + payload.size(), '\0');
  if (!payload.empty()) {
    std::memcpy(block.data(), payload.data(), payload.size());
  }
  char* trailer = block.data() + payload.size();
  EncodeFixed32(trailer, static_cast<uint32_t>(payload.size()));
  EncodeFixed32(trailer + sizeof(uint32_t),
                Crc32(payload.data(), payload.size()));
  output->swap(block);
  return Status::OK();
}

Status DecodeBlock(Slice block, std::string* payload) {
  if (payload == nullptr) {
    return Status::InvalidArgument("sstable block payload is null");
  }
  if (block.size() < kSSTableBlockTrailerSize) {
    return Status::Corruption("truncated sstable block trailer");
  }

  const size_t trailer_offset =
      block.size() - kSSTableBlockTrailerSize;
  const uint32_t declared_size =
      DecodeFixed32(block.data() + trailer_offset);
  if (declared_size != trailer_offset ||
      declared_size > kSSTableMaxBlockSize) {
    return Status::Corruption("invalid sstable block size");
  }
  const uint32_t expected_checksum =
      DecodeFixed32(block.data() + trailer_offset +
                    sizeof(uint32_t));
  const uint32_t actual_checksum =
      Crc32(block.data(), trailer_offset);
  if (actual_checksum != expected_checksum) {
    return Status::Corruption("sstable block checksum mismatch");
  }

  payload->assign(block.data(), trailer_offset);
  return Status::OK();
}

// 封装 v2 Block：stored_payload + 8B Trailer(word0 标志/大小 + Crc32c)。
Status EncodeBlockV2(Slice stored_payload, bool compressed,
                     std::string* output) {
  if (output == nullptr) {
    return Status::InvalidArgument("sstable block output is null");
  }
  const size_t max_stored_size =
      kSSTableMaxBlockSize + kSSTableBlockCompressionHeaderSize;
  if (stored_payload.size() > max_stored_size) {
    return Status::InvalidArgument("sstable block is too large");
  }

  std::string block(kSSTableBlockTrailerSize + stored_payload.size(), '\0');
  if (!stored_payload.empty()) {
    std::memcpy(block.data(), stored_payload.data(), stored_payload.size());
  }
  char* trailer = block.data() + stored_payload.size();
  // 最高位标记压缩标志，低 31 位保存 stored_payload 字节数。
  uint32_t word = static_cast<uint32_t>(stored_payload.size());
  if (compressed) {
    word |= kCompressedFlagMask;
  }
  EncodeFixed32(trailer, word);
  EncodeFixed32(trailer + sizeof(uint32_t),
                Crc32c(stored_payload.data(), stored_payload.size()));
  output->swap(block);
  return Status::OK();
}

// 以给定压缩负载写出 v2 Block，形如 [1B 类型 + 4B 原始大小] + 压缩数据。
Status AppendBlockV2Compressed(Slice raw_payload,
                               BlockCompressionType compression,
                               Slice compressed_payload,
                               std::string* output) {
  if (output == nullptr) {
    return Status::InvalidArgument("sstable block output is null");
  }
  if (raw_payload.size() > kSSTableMaxBlockSize ||
      raw_payload.size() > std::numeric_limits<uint32_t>::max()) {
    return Status::InvalidArgument("sstable block is too large");
  }
  if (compression != BlockCompressionType::kMiniLz4 &&
      compression != BlockCompressionType::kTsColumnar) {
    return Status::InvalidArgument(
        "invalid compressed sstable block type");
  }
  if (compressed_payload.size() > kSSTableMaxBlockSize) {
    return Status::InvalidArgument("sstable compressed block is too large");
  }

  std::string stored;
  stored.reserve(kSSTableBlockCompressionHeaderSize +
                 compressed_payload.size());
  stored.push_back(
      static_cast<char>(static_cast<uint8_t>(compression)));
  char size_buf[sizeof(uint32_t)];
  EncodeFixed32(size_buf, static_cast<uint32_t>(raw_payload.size()));
  stored.append(size_buf, sizeof(size_buf));
  stored.append(compressed_payload.data(), compressed_payload.size());
  return EncodeBlockV2(Slice(stored), true, output);
}

// 按压缩策略写出 v2 Block；kMiniLz4 压缩无收益时自动回退 kNone。
Status AppendBlockV2(Slice raw_payload, BlockCompressionType compression,
                     std::string* output) {
  if (output == nullptr) {
    return Status::InvalidArgument("sstable block output is null");
  }
  if (raw_payload.size() > kSSTableMaxBlockSize) {
    return Status::InvalidArgument("sstable block is too large");
  }
  if (compression == BlockCompressionType::kNone) {
    return EncodeBlockV2(raw_payload, false, output);
  }
  if (compression != BlockCompressionType::kMiniLz4) {
    return Status::InvalidArgument(
        "unsupported sstable block compression type");
  }

  std::string compressed;
  bool did_compress = false;
  Status status = MiniLz4CompressOrNone(
      raw_payload, &compressed, &did_compress, kSSTableMaxBlockSize);
  if (!status.ok()) {
    return status;
  }
  if (!did_compress) {
    return EncodeBlockV2(raw_payload, false, output);
  }
  return AppendBlockV2Compressed(raw_payload,
                                 BlockCompressionType::kMiniLz4,
                                 Slice(compressed), output);
}

// 严格解码 v2 Block；is_ts_columnar 为 true 时 payload 为列式块字节。
Status DecodeBlockV2(Slice block, std::string* payload,
                     bool* is_ts_columnar) {
  if (payload == nullptr || is_ts_columnar == nullptr) {
    return Status::InvalidArgument("sstable block output is null");
  }
  if (block.size() < kSSTableBlockTrailerSize) {
    return Status::Corruption("truncated sstable block trailer");
  }

  const size_t trailer_offset = block.size() - kSSTableBlockTrailerSize;
  const uint32_t word = DecodeFixed32(block.data() + trailer_offset);
  const bool compressed = (word & kCompressedFlagMask) != 0;
  const uint32_t declared_size = word & kBlockSizeMask;
  const size_t max_stored_size =
      kSSTableMaxBlockSize + kSSTableBlockCompressionHeaderSize;
  if (declared_size != trailer_offset ||
      declared_size > max_stored_size) {
    return Status::Corruption("invalid sstable block size");
  }

  // 先校验 Crc32c，再解读压缩头，防止损坏数据触发解压路径。
  const uint32_t expected_checksum =
      DecodeFixed32(block.data() + trailer_offset + sizeof(uint32_t));
  const uint32_t actual_checksum =
      Crc32c(block.data(), trailer_offset);
  if (actual_checksum != expected_checksum) {
    return Status::Corruption("sstable block checksum mismatch");
  }

  const Slice stored(block.data(), trailer_offset);
  if (!compressed) {
    if (stored.size() > kSSTableMaxBlockSize) {
      return Status::Corruption("invalid sstable block size");
    }
    std::string raw(stored.data(), stored.size());
    payload->swap(raw);
    *is_ts_columnar = false;
    return Status::OK();
  }

  if (stored.size() < kSSTableBlockCompressionHeaderSize) {
    return Status::Corruption(
        "truncated sstable block compression header");
  }
  const uint8_t raw_type =
      static_cast<uint8_t>(static_cast<unsigned char>(stored.data()[0]));
  if (!IsValidBlockCompressionType(raw_type) ||
      raw_type == static_cast<uint8_t>(BlockCompressionType::kNone)) {
    return Status::Corruption("invalid sstable block compression type");
  }
  const uint32_t uncompressed_size = DecodeFixed32(stored.data() + 1);
  // 在解压前限制原始大小，防止构造解压炸弹 OOM。
  if (uncompressed_size > kSSTableMaxBlockSize) {
    return Status::Corruption(
        "sstable block uncompressed size exceeds limit");
  }
  const Slice compressed_bytes(stored.data() +
                                   kSSTableBlockCompressionHeaderSize,
                               stored.size() -
                                   kSSTableBlockCompressionHeaderSize);
  if (raw_type ==
      static_cast<uint8_t>(BlockCompressionType::kMiniLz4)) {
    std::string raw;
    Status status = MiniLz4Decompress(
        compressed_bytes, uncompressed_size, &raw, kSSTableMaxBlockSize);
    if (!status.ok()) {
      return Status::Corruption(status.message());
    }
    if (raw.size() != uncompressed_size) {
      return Status::Corruption(
          "sstable block decompressed size mismatch");
    }
    payload->swap(raw);
    *is_ts_columnar = false;
    return Status::OK();
  }

  // kTsColumnar 在 DecodeDataBlock 阶段由 TsBlockReader 解码。
  std::string ts_payload(compressed_bytes.data(),
                         compressed_bytes.size());
  payload->swap(ts_payload);
  *is_ts_columnar = true;
  return Status::OK();
}

size_t SharedPrefixLength(Slice lhs, Slice rhs) {
  const size_t limit = std::min(lhs.size(), rhs.size());
  size_t shared = 0;
  while (shared < limit && lhs.data()[shared] == rhs.data()[shared]) {
    ++shared;
  }
  return shared;
}

Status EncodeDataEntry(const InternalKey& key, Slice value,
                       Slice previous_user_key,
                       std::string* output) {
  if (output == nullptr) {
    return Status::InvalidArgument("sstable entry output is null");
  }
  if (!IsValidValueType(key.type) ||
      key.sequence == kMaxSequenceNumber) {
    return Status::InvalidArgument("invalid sstable internal key");
  }
  if (key.user_key.size() > std::numeric_limits<uint32_t>::max()) {
    return Status::InvalidArgument("sstable user key is too large");
  }

  const size_t value_size =
      key.type == ValueType::kValue ? value.size() : 0;
  if (value_size > std::numeric_limits<uint32_t>::max()) {
    return Status::InvalidArgument("sstable value is too large");
  }

  const size_t shared = SharedPrefixLength(
      previous_user_key, Slice(key.user_key));
  const size_t unshared = key.user_key.size() - shared;
  if (shared > std::numeric_limits<uint32_t>::max() ||
      unshared > std::numeric_limits<uint32_t>::max()) {
    return Status::InvalidArgument("sstable key prefix is too large");
  }

  constexpr size_t kEntryFixedSize =
      sizeof(uint32_t) * 3 + sizeof(uint64_t) + sizeof(uint8_t);
  const size_t entry_size =
      kEntryFixedSize + unshared + value_size;
  if (entry_size > kSSTableMaxBlockSize) {
    return Status::InvalidArgument("sstable entry is too large");
  }

  std::string entry(entry_size, '\0');
  char* current = entry.data();
  EncodeFixed32(current, static_cast<uint32_t>(shared));
  current += sizeof(uint32_t);
  EncodeFixed32(current, static_cast<uint32_t>(unshared));
  current += sizeof(uint32_t);
  EncodeFixed32(current, static_cast<uint32_t>(value_size));
  current += sizeof(uint32_t);
  EncodeFixed64(current, key.sequence);
  current += sizeof(uint64_t);
  *current++ = static_cast<char>(key.type);
  if (unshared != 0) {
    std::memcpy(current, key.user_key.data() + shared, unshared);
    current += unshared;
  }
  if (value_size != 0) {
    std::memcpy(current, value.data(), value_size);
  }
  output->swap(entry);
  return Status::OK();
}

Status DecodeDataPayload(Slice payload,
                         std::vector<BlockEntry>* entries) {
  if (entries == nullptr) {
    return Status::InvalidArgument("sstable entries output is null");
  }

  std::vector<BlockEntry> decoded;
  Slice remaining = payload;
  std::string previous_user_key;
  InternalKey previous_internal_key;
  bool has_previous = false;
  while (!remaining.empty()) {
    constexpr size_t kEntryFixedSize =
        sizeof(uint32_t) * 3 + sizeof(uint64_t) + sizeof(uint8_t);
    if (remaining.size() < kEntryFixedSize) {
      return Status::Corruption("truncated sstable data entry");
    }

    const uint32_t shared = DecodeFixed32(remaining.data());
    const uint32_t unshared =
        DecodeFixed32(remaining.data() + 4);
    const uint32_t value_size =
        DecodeFixed32(remaining.data() + 8);
    const uint64_t sequence =
        DecodeFixed64(remaining.data() + 12);
    const ValueType type = static_cast<ValueType>(
        static_cast<unsigned char>(remaining.data()[20]));
    if (!IsValidValueType(type) ||
        sequence == kMaxSequenceNumber ||
        shared > previous_user_key.size()) {
      return Status::Corruption("invalid sstable data entry header");
    }

    const size_t body_size =
        static_cast<size_t>(unshared) + value_size;
    if (remaining.size() - kEntryFixedSize < body_size) {
      return Status::Corruption("truncated sstable data entry body");
    }

    std::string user_key = previous_user_key.substr(0, shared);
    user_key.append(remaining.data() + kEntryFixedSize, unshared);
    BlockEntry entry;
    entry.key.user_key = std::move(user_key);
    entry.key.sequence = sequence;
    entry.key.type = type;
    entry.value.assign(
        remaining.data() + kEntryFixedSize + unshared, value_size);

    if (has_previous &&
        CompareInternalKeys(previous_internal_key, entry.key) >= 0) {
      return Status::Corruption(
          "sstable data entries are not strictly ordered");
    }

    previous_user_key = entry.key.user_key;
    previous_internal_key = entry.key;
    has_previous = true;
    decoded.push_back(std::move(entry));
    remaining = Slice(
        remaining.data() + kEntryFixedSize + body_size,
        remaining.size() - kEntryFixedSize - body_size);
  }
  entries->swap(decoded);
  return Status::OK();
}

Status EncodeIndexEntry(const IndexEntry& entry,
                        std::string* output) {
  if (output == nullptr) {
    return Status::InvalidArgument("sstable index output is null");
  }
  if (!IsValidValueType(entry.last_key.type) ||
      entry.last_key.sequence == kMaxSequenceNumber ||
      entry.last_key.user_key.size() >
          std::numeric_limits<uint32_t>::max()) {
    return Status::InvalidArgument("invalid sstable index entry");
  }

  constexpr size_t kFixedSize =
      sizeof(uint32_t) + sizeof(uint64_t) + sizeof(uint8_t) +
      sizeof(uint64_t) + sizeof(uint32_t);
  std::string encoded(
      kFixedSize + entry.last_key.user_key.size(), '\0');
  char* current = encoded.data();
  EncodeFixed32(current,
                static_cast<uint32_t>(entry.last_key.user_key.size()));
  current += sizeof(uint32_t);
  std::memcpy(current, entry.last_key.user_key.data(),
              entry.last_key.user_key.size());
  current += entry.last_key.user_key.size();
  EncodeFixed64(current, entry.last_key.sequence);
  current += sizeof(uint64_t);
  *current++ = static_cast<char>(entry.last_key.type);
  EncodeFixed64(current, entry.block.offset);
  current += sizeof(uint64_t);
  EncodeFixed32(current, entry.block.size);
  output->swap(encoded);
  return Status::OK();
}

Status DecodeIndexBlock(Slice payload, uint64_t max_block_file_size,
                        std::vector<IndexEntry>* entries) {
  if (entries == nullptr) {
    return Status::InvalidArgument("sstable index entries output is null");
  }

  std::vector<IndexEntry> decoded;
  Slice remaining = payload;
  bool has_previous = false;
  while (!remaining.empty()) {
    constexpr size_t kFixedSize =
        sizeof(uint32_t) + sizeof(uint64_t) + sizeof(uint8_t) +
        sizeof(uint64_t) + sizeof(uint32_t);
    if (remaining.size() < kFixedSize) {
      return Status::Corruption("truncated sstable index entry");
    }

    const uint32_t user_key_size = DecodeFixed32(remaining.data());
    if (remaining.size() - kFixedSize < user_key_size) {
      return Status::Corruption("truncated sstable index user key");
    }

    const char* key_data = remaining.data() + sizeof(uint32_t);
    IndexEntry entry;
    entry.last_key.user_key.assign(key_data, user_key_size);
    entry.last_key.sequence =
        DecodeFixed64(key_data + user_key_size);
    entry.last_key.type = static_cast<ValueType>(
        static_cast<unsigned char>(
            key_data[user_key_size + sizeof(uint64_t)]));
    entry.block.offset = DecodeFixed64(
        key_data + user_key_size + sizeof(uint64_t) +
        sizeof(uint8_t));
    entry.block.size = DecodeFixed32(
        key_data + user_key_size + sizeof(uint64_t) +
        sizeof(uint8_t) + sizeof(uint64_t));

    if (!IsValidValueType(entry.last_key.type) ||
        entry.last_key.sequence == kMaxSequenceNumber ||
        entry.block.size < kSSTableBlockTrailerSize ||
        entry.block.size > max_block_file_size) {
      return Status::Corruption("invalid sstable index entry");
    }
    if (has_previous &&
        CompareInternalKeys(decoded.back().last_key,
                            entry.last_key) >= 0) {
      return Status::Corruption(
          "sstable index entries are not strictly ordered");
    }

    const size_t consumed = kFixedSize + user_key_size;
    remaining = Slice(remaining.data() + consumed,
                      remaining.size() - consumed);
    decoded.push_back(std::move(entry));
    has_previous = true;
  }
  entries->swap(decoded);
  return Status::OK();
}

Status EncodeFooter(const Footer& footer, std::string* output) {
  if (output == nullptr) {
    return Status::InvalidArgument("sstable footer output is null");
  }
  std::string encoded(kSSTableFooterSize, '\0');
  char* current = encoded.data();
  EncodeFixed64(current, footer.filter_offset);
  current += sizeof(uint64_t);
  EncodeFixed64(current, footer.filter_size);
  current += sizeof(uint64_t);
  EncodeFixed64(current, footer.index_offset);
  current += sizeof(uint64_t);
  EncodeFixed64(current, footer.index_size);
  current += sizeof(uint64_t);
  EncodeFixed64(current, footer.entry_count);
  current += sizeof(uint64_t);
  EncodeFixed64(current, kSSTableMagic);
  output->swap(encoded);
  return Status::OK();
}

Status DecodeFooter(Slice encoded, Footer* footer) {
  if (footer == nullptr) {
    return Status::InvalidArgument("sstable footer is null");
  }
  if (encoded.size() != kSSTableFooterSize) {
    return Status::Corruption("invalid sstable footer size");
  }

  Footer decoded;
  decoded.filter_offset = DecodeFixed64(encoded.data());
  decoded.filter_size = DecodeFixed64(encoded.data() + 8);
  decoded.index_offset = DecodeFixed64(encoded.data() + 16);
  decoded.index_size = DecodeFixed64(encoded.data() + 24);
  decoded.entry_count = DecodeFixed64(encoded.data() + 32);
  if (DecodeFixed64(encoded.data() + 40) != kSSTableMagic) {
    return Status::Corruption("invalid sstable magic");
  }
  *footer = decoded;
  return Status::OK();
}

// 编码 v2 72B Footer：前 56B 字段 + 8B Crc32c(高 32 位为 0) + 8B V2 Magic。
Status EncodeFooterV2(const Footer& footer, std::string* output) {
  if (output == nullptr) {
    return Status::InvalidArgument("sstable footer output is null");
  }
  std::string encoded(kSSTableFooterSizeV2, '\0');
  char* current = encoded.data();
  EncodeFixed64(current, footer.filter_offset);
  current += sizeof(uint64_t);
  EncodeFixed64(current, footer.filter_size);
  current += sizeof(uint64_t);
  EncodeFixed64(current, footer.index_offset);
  current += sizeof(uint64_t);
  EncodeFixed64(current, footer.index_size);
  current += sizeof(uint64_t);
  EncodeFixed64(current, footer.entry_count);
  current += sizeof(uint64_t);
  EncodeFixed64(current, footer.meta_offset);
  current += sizeof(uint64_t);
  EncodeFixed64(current, footer.meta_size);
  current += sizeof(uint64_t);
  // Crc32c 覆盖前 56B，高 32 位固定写 0。
  EncodeFixed32(current,
                Crc32c(encoded.data(), 56));
  current += sizeof(uint32_t);
  EncodeFixed32(current, 0);
  current += sizeof(uint32_t);
  EncodeFixed64(current, kSSTableMagicV2);
  output->swap(encoded);
  return Status::OK();
}

// 解码并校验 v2 72B Footer。
Status DecodeFooterV2(Slice encoded, Footer* footer) {
  if (footer == nullptr) {
    return Status::InvalidArgument("sstable footer is null");
  }
  if (encoded.size() != kSSTableFooterSizeV2) {
    return Status::Corruption("invalid sstable footer size");
  }
  if (DecodeFixed64(encoded.data() + 64) != kSSTableMagicV2) {
    return Status::Corruption("invalid sstable magic");
  }
  const uint32_t stored_crc = DecodeFixed32(encoded.data() + 56);
  if (DecodeFixed32(encoded.data() + 60) != 0) {
    return Status::Corruption("invalid sstable footer checksum");
  }
  if (Crc32c(encoded.data(), 56) != stored_crc) {
    return Status::Corruption("sstable footer checksum mismatch");
  }

  Footer decoded;
  decoded.filter_offset = DecodeFixed64(encoded.data());
  decoded.filter_size = DecodeFixed64(encoded.data() + 8);
  decoded.index_offset = DecodeFixed64(encoded.data() + 16);
  decoded.index_size = DecodeFixed64(encoded.data() + 24);
  decoded.entry_count = DecodeFixed64(encoded.data() + 32);
  decoded.meta_offset = DecodeFixed64(encoded.data() + 40);
  decoded.meta_size = DecodeFixed64(encoded.data() + 48);
  *footer = decoded;
  return Status::OK();
}

// 将 SSTableTimeMeta 编码为定长 33B 扩展块负载。
Status EncodeTimeMeta(const SSTableTimeMeta& meta,
                      std::string* output) {
  if (output == nullptr) {
    return Status::InvalidArgument("sstable time meta output is null");
  }
  std::string encoded(kSSTableTimeMetaPayloadSize, '\0');
  char* data = encoded.data();
  data[0] = meta.has_time_meta ? 1 : 0;
  EncodeFixed64(data + 1, meta.min_ts_ns);
  EncodeFixed64(data + 9, meta.max_ts_ns);
  EncodeFixed32(data + 17, meta.min_symbol);
  EncodeFixed32(data + 21, meta.max_symbol);
  EncodeFixed32(data + 25, meta.tier);
  EncodeFixed32(data + 29, 0);
  output->swap(encoded);
  return Status::OK();
}

// 严格解码定长 33B 的 SSTableTimeMeta 扩展块。
Status DecodeTimeMeta(Slice payload, SSTableTimeMeta* meta) {
  if (meta == nullptr) {
    return Status::InvalidArgument("sstable time meta is null");
  }
  if (payload.size() != kSSTableTimeMetaPayloadSize) {
    return Status::Corruption("invalid sstable time meta size");
  }
  const char* data = payload.data();
  const uint8_t has_flag =
      static_cast<uint8_t>(static_cast<unsigned char>(data[0]));
  if (has_flag > 1 || DecodeFixed32(data + 29) != 0) {
    return Status::Corruption("invalid sstable time meta header");
  }
  SSTableTimeMeta decoded;
  decoded.has_time_meta = has_flag == 1;
  decoded.min_ts_ns = DecodeFixed64(data + 1);
  decoded.max_ts_ns = DecodeFixed64(data + 9);
  decoded.min_symbol = DecodeFixed32(data + 17);
  decoded.max_symbol = DecodeFixed32(data + 21);
  decoded.tier = DecodeFixed32(data + 25);
  if (decoded.has_time_meta &&
      (decoded.min_ts_ns > decoded.max_ts_ns ||
       decoded.min_symbol > decoded.max_symbol)) {
    return Status::Corruption("invalid sstable time meta range");
  }
  *meta = decoded;
  return Status::OK();
}

}  // namespace

struct SSTableBuilder::Impl {
  Impl(std::string file_path, SSTableBuilderOptions options)
      : path(std::move(file_path)),
        block_size(options.block_size),
        enable_bloom_filter(options.enable_bloom_filter),
        format_version(options.format_version),
        compression(options.compression),
        enable_ts_columnar(options.enable_ts_columnar),
        ts_key_prefix(std::move(options.ts_key_prefix)),
        tier(options.tier),
        use_v2(options.format_version == 2 ||
               options.compression != BlockCompressionType::kNone ||
               options.enable_ts_columnar),
        ts_block_builder(Slice(ts_key_prefix)) {}

  ~Impl() {
    if (fd >= 0) {
      ::close(fd);
    }
  }

  Status OpenIfNeeded() {
    if (fd >= 0) {
      return Status::OK();
    }
    if (path.empty()) {
      return Status::InvalidArgument("sstable path is empty");
    }
    if (format_version != 1 && format_version != 2) {
      return Status::InvalidArgument("invalid sstable format version");
    }
    if (!IsValidBlockCompressionType(
            static_cast<uint8_t>(compression))) {
      return Status::InvalidArgument(
          "invalid sstable block compression type");
    }
    if (block_size == 0 || block_size > kSSTableMaxBlockSize) {
      return Status::InvalidArgument("invalid sstable block size");
    }

    fd = ::open(path.c_str(),
                O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
      return MakeSSTableIoError("open sstable for write");
    }
    return Status::OK();
  }

  Status WriteAll(Slice data) {
    size_t written = 0;
    while (written < data.size()) {
      const ssize_t result =
          ::write(fd, data.data() + written, data.size() - written);
      if (result > 0) {
        const size_t count = static_cast<size_t>(result);
        written += count;
        file_offset += static_cast<uint64_t>(count);
        continue;
      }
      if (result < 0 && errno == EINTR) {
        continue;
      }
      return MakeSSTableIoError("write sstable");
    }
    return Status::OK();
  }

  Status FlushBlock() {
    if (block_buffer.empty()) {
      return Status::OK();
    }
    if (!has_block_last_key) {
      return Status::Corruption("sstable block has no last key");
    }

    std::string block;
    Status status;
    if (!use_v2) {
      status = AppendBlock(Slice(block_buffer), &block);
    } else {
      bool encoded = false;
      // 优先尝试列式 Tick 编码，仅当体积严格更小时采用。
      if (enable_ts_columnar && ts_block_builder.eligible()) {
        std::string ts_payload;
        const Status ts_status = ts_block_builder.Finish(&ts_payload);
        if (ts_status.ok() &&
            ts_payload.size() + kSSTableBlockCompressionHeaderSize <
                block_buffer.size()) {
          status = AppendBlockV2Compressed(
              Slice(block_buffer), BlockCompressionType::kTsColumnar,
              Slice(ts_payload), &block);
          encoded = true;
        }
      }
      if (!encoded) {
        // 列式回退：按配置尝试 MiniLz4，否则原样写出。
        if (compression == BlockCompressionType::kMiniLz4) {
          status = AppendBlockV2(
              Slice(block_buffer), BlockCompressionType::kMiniLz4,
              &block);
        } else {
          status = AppendBlockV2(
              Slice(block_buffer), BlockCompressionType::kNone, &block);
        }
      }
    }
    if (!status.ok()) {
      return status;
    }
    if (block.size() > std::numeric_limits<uint32_t>::max()) {
      return Status::InvalidArgument("sstable block is too large");
    }

    IndexEntry index_entry;
    index_entry.last_key = block_last_key;
    index_entry.block.offset = file_offset;
    index_entry.block.size = static_cast<uint32_t>(block.size());
    status = WriteAll(Slice(block));
    if (!status.ok()) {
      return status;
    }

    index_entries.push_back(std::move(index_entry));
    block_buffer.clear();
    block_previous_user_key.clear();
    has_block_last_key = false;
    if (use_v2) {
      ts_block_builder.Reset();
    }
    return Status::OK();
  }

  Status SyncAndClose() {
    while (::fsync(fd) < 0) {
      if (errno == EINTR) {
        continue;
      }
      return MakeSSTableIoError("fsync sstable");
    }
    const int current_fd = fd;
    fd = -1;
    if (::close(current_fd) < 0) {
      return MakeSSTableIoError("close sstable");
    }
    return Status::OK();
  }

  void Close() {
    if (fd >= 0) {
      ::close(fd);
      fd = -1;
    }
  }

  std::string path;
  size_t block_size;
  bool enable_bloom_filter = true;
  uint32_t format_version = 1;
  BlockCompressionType compression = BlockCompressionType::kNone;
  bool enable_ts_columnar = false;
  std::string ts_key_prefix;
  uint32_t tier = 0;
  bool use_v2 = false;
  TsBlockBuilder ts_block_builder;
  bool time_meta_all_valid = true;
  bool has_time_meta_stats = false;
  uint64_t min_ts_ns = 0;
  uint64_t max_ts_ns = 0;
  uint32_t min_symbol = 0;
  uint32_t max_symbol = 0;
  int fd = -1;
  uint64_t file_offset = 0;
  bool finished = false;
  bool has_last_key = false;
  InternalKey last_key;
  std::string block_buffer;
  std::string block_previous_user_key;
  bool has_block_last_key = false;
  InternalKey block_last_key;
  std::vector<IndexEntry> index_entries;
  std::string bloom_last_user_key;
  bool has_bloom_key = false;
  std::vector<std::string> bloom_user_keys;
  uint64_t entry_count = 0;
};

SSTableBuilder::SSTableBuilder(std::string path)
    : SSTableBuilder(std::move(path), SSTableBuilderOptions{}) {}

SSTableBuilder::SSTableBuilder(
    std::string path, SSTableBuilderOptions options)
    : impl_(std::make_unique<Impl>(
          std::move(path), options)) {}

SSTableBuilder::SSTableBuilder(
    std::string path, size_t block_size)
    : SSTableBuilder(
          std::move(path),
          SSTableBuilderOptions{true, block_size}) {}

SSTableBuilder::~SSTableBuilder() = default;

Status SSTableBuilder::Add(const InternalKey& key, Slice value) {
  Impl& impl = *impl_;
  if (impl.finished) {
    return Status::InvalidArgument("sstable builder is finished");
  }
  if (!IsValidValueType(key.type) ||
      key.sequence == kMaxSequenceNumber) {
    return Status::InvalidArgument("invalid sstable internal key");
  }
  if (impl.has_last_key &&
      CompareInternalKeys(impl.last_key, key) >= 0) {
    return Status::InvalidArgument(
        "sstable keys must increase strictly");
  }

  Status status = impl.OpenIfNeeded();
  if (!status.ok()) {
    return status;
  }

  std::string encoded;
  status = EncodeDataEntry(
      key, value, Slice(impl.block_previous_user_key), &encoded);
  if (!status.ok()) {
    return status;
  }

  if (!impl.block_buffer.empty() &&
      impl.block_buffer.size() + encoded.size() >
          impl.block_size) {
    status = impl.FlushBlock();
    if (!status.ok()) {
      impl.finished = true;
      impl.Close();
      return status;
    }
    status = EncodeDataEntry(key, value, Slice(), &encoded);
    if (!status.ok()) {
      return status;
    }
  }
  if (encoded.size() > kSSTableMaxBlockSize ||
      impl.block_buffer.size() >
          kSSTableMaxBlockSize - encoded.size()) {
    return Status::InvalidArgument("sstable data block is too large");
  }

  impl.block_buffer.append(encoded);
  impl.block_previous_user_key = key.user_key;
  impl.block_last_key = key;
  impl.has_block_last_key = true;
  impl.last_key = key;
  impl.has_last_key = true;

  if (impl.enable_bloom_filter &&
      (!impl.has_bloom_key ||
       impl.bloom_last_user_key != key.user_key)) {
    impl.bloom_user_keys.push_back(key.user_key);
    impl.bloom_last_user_key = key.user_key;
    impl.has_bloom_key = true;
  }
  if (impl.use_v2 && impl.enable_ts_columnar) {
    // 任一不合规条目都会使本块列式编码失效，直到下次 FlushBlock 重置。
    (void)impl.ts_block_builder.TryAdd(key, value);
  }
  if (impl.use_v2) {
    TsKey ts_key;
    if (DecodeTsKey(Slice(key.user_key), Slice(impl.ts_key_prefix),
                    &ts_key)
            .ok()) {
      if (!impl.has_time_meta_stats) {
        impl.min_ts_ns = ts_key.bucket_ts_ns;
        impl.max_ts_ns = ts_key.bucket_ts_ns;
        impl.min_symbol = ts_key.symbol_id;
        impl.max_symbol = ts_key.symbol_id;
        impl.has_time_meta_stats = true;
      } else {
        impl.min_ts_ns = std::min(impl.min_ts_ns, ts_key.bucket_ts_ns);
        impl.max_ts_ns = std::max(impl.max_ts_ns, ts_key.bucket_ts_ns);
        impl.min_symbol = std::min(impl.min_symbol, ts_key.symbol_id);
        impl.max_symbol = std::max(impl.max_symbol, ts_key.symbol_id);
      }
    } else {
      // 存在非时序 Key 时不得标记时间元数据。
      impl.time_meta_all_valid = false;
    }
  }
  ++impl.entry_count;
  return Status::OK();
}

Status SSTableBuilder::Finish() {
  Impl& impl = *impl_;
  if (impl.finished) {
    return Status::InvalidArgument(
        "sstable builder already finished");
  }
  impl.finished = true;

  Status status = impl.OpenIfNeeded();
  if (status.ok()) {
    status = impl.FlushBlock();
  }

  std::string filter_payload;
  std::string filter_block;
  if (status.ok() && impl.enable_bloom_filter) {
    std::vector<Slice> bloom_keys;
    bloom_keys.reserve(impl.bloom_user_keys.size());
    for (const std::string& key : impl.bloom_user_keys) {
      bloom_keys.emplace_back(key);
    }
    status = BloomFilter::Build(bloom_keys, &filter_payload);
    if (status.ok()) {
      if (impl.use_v2) {
        status = AppendBlockV2(
            Slice(filter_payload), BlockCompressionType::kNone,
            &filter_block);
      } else {
        status = AppendBlock(Slice(filter_payload), &filter_block);
      }
    }
  }
  Footer footer;
  if (status.ok()) {
    footer.filter_offset = impl.file_offset;
    if (impl.enable_bloom_filter) {
      status = impl.WriteAll(Slice(filter_block));
      footer.filter_size =
          static_cast<uint64_t>(filter_block.size());
    } else {
      footer.filter_size = 0;
    }
  }

  std::string index_payload;
  if (status.ok()) {
    for (const IndexEntry& entry : impl.index_entries) {
      std::string encoded;
      status = EncodeIndexEntry(entry, &encoded);
      if (!status.ok()) {
        break;
      }
      index_payload.append(encoded);
    }
  }

  std::string index_block;
  if (status.ok()) {
    if (impl.use_v2) {
      status = AppendBlockV2(
          Slice(index_payload), BlockCompressionType::kNone,
          &index_block);
    } else {
      status = AppendBlock(Slice(index_payload), &index_block);
    }
  }
  if (status.ok()) {
    footer.index_offset = impl.file_offset;
    status = impl.WriteAll(Slice(index_block));
    footer.index_size =
        static_cast<uint64_t>(index_block.size());
  }
  footer.entry_count = impl.entry_count;

  // v2 在索引块之后写出时间元数据扩展块。
  if (status.ok() && impl.use_v2) {
    SSTableTimeMeta meta;
    meta.has_time_meta =
        impl.entry_count > 0 && impl.time_meta_all_valid;
    if (meta.has_time_meta) {
      meta.min_ts_ns = impl.min_ts_ns;
      meta.max_ts_ns = impl.max_ts_ns;
      meta.min_symbol = impl.min_symbol;
      meta.max_symbol = impl.max_symbol;
    }
    meta.tier = impl.tier;

    std::string meta_payload;
    std::string meta_block;
    status = EncodeTimeMeta(meta, &meta_payload);
    if (status.ok()) {
      status = AppendBlockV2(
          Slice(meta_payload), BlockCompressionType::kNone,
          &meta_block);
    }
    if (status.ok()) {
      footer.meta_offset = impl.file_offset;
      status = impl.WriteAll(Slice(meta_block));
      footer.meta_size = static_cast<uint64_t>(meta_block.size());
    }
  }

  std::string footer_data;
  if (status.ok()) {
    if (impl.use_v2) {
      status = EncodeFooterV2(footer, &footer_data);
    } else {
      status = EncodeFooter(footer, &footer_data);
    }
  }
  if (status.ok()) {
    status = impl.WriteAll(Slice(footer_data));
  }
  if (status.ok()) {
    status = impl.SyncAndClose();
  }
  if (!status.ok()) {
    impl.Close();
  }
  return status;
}

namespace {

Status ReadRange(int fd, uint64_t offset, size_t size,
                 std::string* output) {
  if (output == nullptr) {
    return Status::InvalidArgument("sstable read output is null");
  }
  const uint64_t max_offset = static_cast<uint64_t>(
      std::numeric_limits<off_t>::max());
  if (offset > max_offset ||
      size > max_offset - static_cast<off_t>(offset)) {
    return Status::Corruption("sstable read range overflow");
  }

  std::string data(size, '\0');
  size_t read_size = 0;
  while (read_size < size) {
    const ssize_t result = ::pread(
        fd, data.data() + read_size, size - read_size,
        static_cast<off_t>(offset + read_size));
    if (result > 0) {
      read_size += static_cast<size_t>(result);
      continue;
    }
    if (result == 0) {
      return Status::Corruption("truncated sstable read");
    }
    if (errno == EINTR) {
      continue;
    }
    return MakeSSTableIoError("pread sstable");
  }
  output->swap(data);
  return Status::OK();
}

Status ValidateBloomPayload(Slice payload) {
  if (payload.size() < kBloomFilterHeaderSize) {
    return Status::Corruption("truncated sstable bloom filter");
  }
  if (DecodeFixed32(payload.data()) != kBloomFilterMagic) {
    return Status::Corruption("invalid sstable bloom filter magic");
  }
  const uint32_t bit_count = DecodeFixed32(payload.data() + 4);
  const size_t expected_size =
      kBloomFilterHeaderSize +
      (static_cast<size_t>(bit_count) + 7U) / 8U;
  if (payload.size() != expected_size) {
    return Status::Corruption("invalid sstable bloom filter size");
  }
  return Status::OK();
}

}  // namespace

struct SSTableReader::Impl {
  ~Impl() {
    if (fd >= 0) {
      ::close(fd);
    }
  }

  // 解码已解压的缓存块内容；v2 首字节为内部格式标记。
  Status DecodeDataBlock(Slice payload,
                         std::vector<BlockEntry>* entries) const {
    if (format_version == 1) {
      return DecodeDataPayload(payload, entries);
    }
    if (payload.empty()) {
      return Status::Corruption("missing sstable block format marker");
    }
    const uint8_t marker = static_cast<uint8_t>(
        static_cast<unsigned char>(payload.data()[0]));
    const Slice body(payload.data() + 1, payload.size() - 1);
    if (marker == kCachedBlockFormatRaw) {
      return DecodeDataPayload(body, entries);
    }
    if (marker != kCachedBlockFormatTsColumnar) {
      return Status::Corruption("invalid sstable block format marker");
    }

    std::vector<TsBlockEntry> ts_entries;
    Status status = TsBlockReader::Decode(body, &ts_entries);
    if (!status.ok()) {
      return status;
    }
    std::vector<BlockEntry> decoded;
    decoded.reserve(ts_entries.size());
    for (size_t i = 0; i < ts_entries.size(); ++i) {
      if (ts_entries[i].key.sequence == kMaxSequenceNumber) {
        return Status::Corruption("invalid sstable data entry header");
      }
      // 列式块解码后必须仍满足块内严格递增。
      if (i > 0 && CompareInternalKeys(ts_entries[i - 1].key,
                                       ts_entries[i].key) >= 0) {
        return Status::Corruption(
            "ts columnar block entries are not strictly ordered");
      }
      BlockEntry entry;
      entry.key = ts_entries[i].key;
      entry.value = ts_entries[i].value;
      decoded.push_back(std::move(entry));
    }
    entries->swap(decoded);
    return Status::OK();
  }

  Status LoadBlock(
      const BlockHandle& handle,
      std::shared_ptr<const std::string>* payload) const {
    if (payload == nullptr) {
      return Status::InvalidArgument("sstable block output is null");
    }
    const uint64_t max_block_file_size =
        format_version == 2
            ? static_cast<uint64_t>(kSSTableV2MaxBlockFileSize)
            : static_cast<uint64_t>(kSSTableMaxBlockSize +
                                    kSSTableBlockTrailerSize);
    if (handle.size < kSSTableBlockTrailerSize ||
        handle.size > max_block_file_size) {
      return Status::Corruption("invalid sstable data block size");
    }

    const std::string cache_key =
        path + "#" + std::to_string(handle.offset);
    if (block_cache != nullptr) {
      const auto cached = block_cache->Lookup(cache_key);
      if (cached != nullptr) {
        *payload = cached;
        return Status::OK();
      }
    }

    std::string block;
    Status status =
        ReadRange(fd, handle.offset, handle.size, &block);
    if (!status.ok()) {
      return status;
    }

    std::string decoded;
    if (format_version == 1) {
      status = DecodeBlock(Slice(block), &decoded);
    } else {
      std::string body;
      bool is_ts_columnar = false;
      status = DecodeBlockV2(Slice(block), &body, &is_ts_columnar);
      if (status.ok()) {
        // 统一加 1B 内部格式标记后再缓存，保证命中/未命中路径一致。
        decoded.reserve(1 + body.size());
        decoded.push_back(static_cast<char>(
            is_ts_columnar ? kCachedBlockFormatTsColumnar
                           : kCachedBlockFormatRaw));
        decoded.append(body);
      }
    }
    if (!status.ok()) {
      return status;
    }

    auto shared_payload =
        std::make_shared<const std::string>(std::move(decoded));
    if (block_cache != nullptr) {
      // 缓存容量不足不影响本次读取。
      (void)block_cache->Insert(cache_key, shared_payload);
    }
    *payload = std::move(shared_payload);
    return Status::OK();
  }

  std::string path;
  int fd = -1;
  uint64_t file_size = 0;
  uint32_t format_version = 1;
  Footer footer;
  SSTableTimeMeta time_meta;
  std::string filter_payload;
  std::vector<IndexEntry> index_entries;
  std::shared_ptr<LRUCache> block_cache;
};

Status SSTableReader::Open(
    std::string path,
    std::shared_ptr<LRUCache> block_cache,
    std::unique_ptr<SSTableReader>* reader) {
  if (reader == nullptr) {
    return Status::InvalidArgument("sstable reader output is null");
  }
  reader->reset();
  if (path.empty()) {
    return Status::InvalidArgument("sstable path is empty");
  }

  const int fd =
      ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return MakeSSTableIoError("open sstable for read");
  }

  struct stat file_stat {};
  if (::fstat(fd, &file_stat) < 0) {
    const Status status = MakeSSTableIoError("fstat sstable");
    ::close(fd);
    return status;
  }
  if (file_stat.st_size < 0 ||
      static_cast<uint64_t>(file_stat.st_size) < kSSTableFooterSize) {
    ::close(fd);
    return Status::Corruption("sstable file is too small");
  }

  const uint64_t file_size =
      static_cast<uint64_t>(file_stat.st_size);
  Status status;
  // 先读取文件末尾 8B magic，据此区分 v1 48B 与 v2 72B Footer。
  std::string magic_data;
  status = ReadRange(fd, file_size - sizeof(uint64_t),
                     sizeof(uint64_t), &magic_data);
  uint64_t magic = 0;
  if (status.ok()) {
    magic = DecodeFixed64(magic_data.data());
  }

  Footer footer;
  uint32_t format_version = 1;
  SSTableTimeMeta time_meta;
  std::string filter_payload;
  std::vector<IndexEntry> index_entries;

  if (status.ok() && magic == kSSTableMagicV1) {
    format_version = 1;
    const uint64_t footer_offset = file_size - kSSTableFooterSize;
    std::string footer_data;
    status =
        ReadRange(fd, footer_offset, kSSTableFooterSize, &footer_data);
    if (status.ok()) {
      status = DecodeFooter(Slice(footer_data), &footer);
    }
    const bool no_filter =
        footer.filter_size == 0 &&
        footer.filter_offset == footer.index_offset;
    const bool valid_filter =
        footer.filter_size >= kSSTableBlockTrailerSize &&
        footer.filter_size <=
            kSSTableMaxBlockSize + kSSTableBlockTrailerSize &&
        RangeFits(footer.filter_offset, footer.filter_size,
                  footer_offset) &&
        footer.filter_offset + footer.filter_size ==
            footer.index_offset;
    if (status.ok() &&
        ((!no_filter && !valid_filter) ||
         footer.index_size < kSSTableBlockTrailerSize ||
         footer.index_size >
             kSSTableMaxBlockSize + kSSTableBlockTrailerSize ||
         !RangeFits(footer.index_offset, footer.index_size,
                    footer_offset) ||
         footer.index_offset + footer.index_size != footer_offset)) {
      status = Status::Corruption("invalid sstable footer ranges");
    }

    if (status.ok() && footer.filter_size != 0) {
      std::string filter_block;
      status = ReadRange(fd, footer.filter_offset,
                         static_cast<size_t>(footer.filter_size),
                         &filter_block);
      if (status.ok()) {
        status = DecodeBlock(Slice(filter_block), &filter_payload);
      }
      if (status.ok()) {
        status = ValidateBloomPayload(Slice(filter_payload));
      }
    }

    if (status.ok()) {
      std::string index_block;
      status = ReadRange(fd, footer.index_offset,
                         static_cast<size_t>(footer.index_size),
                         &index_block);
      std::string index_payload;
      if (status.ok()) {
        status = DecodeBlock(Slice(index_block), &index_payload);
      }
      if (status.ok()) {
        status = DecodeIndexBlock(
            Slice(index_payload),
            kSSTableMaxBlockSize + kSSTableBlockTrailerSize,
            &index_entries);
      }
    }

    if (status.ok()) {
      uint64_t expected_offset = 0;
      for (const IndexEntry& entry : index_entries) {
        if (entry.block.offset != expected_offset ||
            !RangeFits(entry.block.offset, entry.block.size,
                       footer.filter_offset)) {
          status = Status::Corruption(
              "invalid sstable data block layout");
          break;
        }
        expected_offset += entry.block.size;
      }
      if (status.ok() &&
          (expected_offset != footer.filter_offset ||
           (index_entries.empty() !=
            (footer.entry_count == 0)))) {
        status = Status::Corruption(
            "sstable data block index mismatch");
      }
    }
  } else if (status.ok() && magic == kSSTableMagicV2) {
    format_version = 2;
    if (file_size < kSSTableFooterSizeV2) {
      status = Status::Corruption("sstable file is too small");
    } else {
      const uint64_t footer_offset =
          file_size - kSSTableFooterSizeV2;
      std::string footer_data;
      status = ReadRange(fd, footer_offset, kSSTableFooterSizeV2,
                         &footer_data);
      if (status.ok()) {
        status = DecodeFooterV2(Slice(footer_data), &footer);
      }

      // 校验 filter/index/meta 三个区间连续且无重叠。
      const uint64_t max_block_file_size =
          static_cast<uint64_t>(kSSTableV2MaxBlockFileSize);
      const bool filter_ok =
          (footer.filter_size == 0 &&
           footer.filter_offset == footer.index_offset) ||
          (footer.filter_size >= kSSTableBlockTrailerSize &&
           footer.filter_size <= max_block_file_size &&
           RangeFits(footer.filter_offset, footer.filter_size,
                     footer_offset) &&
           footer.filter_offset + footer.filter_size ==
               footer.index_offset);
      const bool index_ok =
          footer.index_size >= kSSTableBlockTrailerSize &&
          footer.index_size <= max_block_file_size &&
          RangeFits(footer.index_offset, footer.index_size,
                    footer_offset) &&
          footer.index_offset + footer.index_size ==
              footer.meta_offset;
      const bool meta_ok =
          (footer.meta_size == 0 &&
           footer.meta_offset == footer_offset) ||
          (footer.meta_size >= kSSTableBlockTrailerSize &&
           footer.meta_size <= max_block_file_size &&
           RangeFits(footer.meta_offset, footer.meta_size,
                     footer_offset) &&
           footer.meta_offset + footer.meta_size == footer_offset);
      if (status.ok() && !(filter_ok && index_ok && meta_ok)) {
        status = Status::Corruption("invalid sstable footer ranges");
      }

      if (status.ok() && footer.filter_size != 0) {
        std::string filter_block;
        status = ReadRange(fd, footer.filter_offset,
                           static_cast<size_t>(footer.filter_size),
                           &filter_block);
        std::string decoded_payload;
        bool is_ts_columnar = false;
        if (status.ok()) {
          status = DecodeBlockV2(Slice(filter_block),
                                 &decoded_payload, &is_ts_columnar);
        }
        if (status.ok() && is_ts_columnar) {
          status = Status::Corruption(
              "unexpected ts columnar metadata block");
        }
        if (status.ok()) {
          status = ValidateBloomPayload(Slice(decoded_payload));
        }
        if (status.ok()) {
          filter_payload = std::move(decoded_payload);
        }
      }

      if (status.ok()) {
        std::string index_block;
        status = ReadRange(fd, footer.index_offset,
                           static_cast<size_t>(footer.index_size),
                           &index_block);
        std::string index_payload;
        bool is_ts_columnar = false;
        if (status.ok()) {
          status = DecodeBlockV2(Slice(index_block), &index_payload,
                                 &is_ts_columnar);
        }
        if (status.ok() && is_ts_columnar) {
          status = Status::Corruption(
              "unexpected ts columnar metadata block");
        }
        if (status.ok()) {
          status = DecodeIndexBlock(
              Slice(index_payload), max_block_file_size,
              &index_entries);
        }
      }

      if (status.ok() && footer.meta_size != 0) {
        std::string meta_block;
        status = ReadRange(fd, footer.meta_offset,
                           static_cast<size_t>(footer.meta_size),
                           &meta_block);
        std::string meta_payload;
        bool is_ts_columnar = false;
        if (status.ok()) {
          status = DecodeBlockV2(Slice(meta_block), &meta_payload,
                                 &is_ts_columnar);
        }
        if (status.ok() && is_ts_columnar) {
          status = Status::Corruption(
              "unexpected ts columnar metadata block");
        }
        if (status.ok()) {
          status = DecodeTimeMeta(Slice(meta_payload), &time_meta);
        }
      }

      if (status.ok()) {
        uint64_t expected_offset = 0;
        for (const IndexEntry& entry : index_entries) {
          if (entry.block.offset != expected_offset ||
              !RangeFits(entry.block.offset, entry.block.size,
                         footer.filter_offset)) {
            status = Status::Corruption(
                "invalid sstable data block layout");
            break;
          }
          expected_offset += entry.block.size;
        }
        if (status.ok() &&
            (expected_offset != footer.filter_offset ||
             (index_entries.empty() !=
              (footer.entry_count == 0)))) {
          status = Status::Corruption(
              "sstable data block index mismatch");
        }
      }
    }
  } else if (status.ok()) {
    status = Status::Corruption("invalid sstable magic");
  }

  if (!status.ok()) {
    ::close(fd);
    return status;
  }

  auto impl = std::make_unique<Impl>();
  impl->path = std::move(path);
  impl->fd = fd;
  impl->file_size = file_size;
  impl->format_version = format_version;
  impl->footer = footer;
  impl->time_meta = time_meta;
  impl->filter_payload = std::move(filter_payload);
  impl->index_entries = std::move(index_entries);
  impl->block_cache = std::move(block_cache);
  *reader = std::unique_ptr<SSTableReader>(
      new SSTableReader(std::move(impl)));
  return Status::OK();
}

SSTableReader::SSTableReader(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

SSTableReader::~SSTableReader() = default;

Status SSTableReader::Get(Slice user_key,
                          SSTableLookupResult* result) const {
  if (result == nullptr) {
    return Status::InvalidArgument("sstable lookup result is null");
  }
  if (!impl_->filter_payload.empty() &&
      !BloomFilter::KeyMayMatch(
          user_key, Slice(impl_->filter_payload))) {
    return Status::NotFound("sstable key not found");
  }

  std::string key = user_key.ToString();
  InternalKey target;
  target.user_key = key;
  target.sequence = kMaxSequenceNumber;
  target.type = ValueType::kValue;

  const auto index = std::lower_bound(
      impl_->index_entries.begin(), impl_->index_entries.end(), target,
      [](const IndexEntry& entry, const InternalKey& wanted) {
        return CompareInternalKeys(entry.last_key, wanted) < 0;
      });
  if (index == impl_->index_entries.end()) {
    return Status::NotFound("sstable key not found");
  }

  std::shared_ptr<const std::string> payload;
  Status status = impl_->LoadBlock(index->block, &payload);
  if (!status.ok()) {
    return status;
  }
  std::vector<BlockEntry> entries;
  status = impl_->DecodeDataBlock(Slice(*payload), &entries);
  if (!status.ok()) {
    return status;
  }

  const auto entry = std::lower_bound(
      entries.begin(), entries.end(), target,
      [](const BlockEntry& current, const InternalKey& wanted) {
        return CompareInternalKeys(current.key, wanted) < 0;
      });
  if (entry == entries.end() ||
      entry->key.user_key != key) {
    return Status::NotFound("sstable key not found");
  }

  SSTableLookupResult found;
  found.key = entry->key;
  found.value = entry->value;
  *result = std::move(found);
  return Status::OK();
}

std::unique_ptr<SSTableReader::Iterator>
SSTableReader::NewIterator() const {
  return std::unique_ptr<Iterator>(new Iterator(this));
}

uint64_t SSTableReader::EntryCount() const {
  return impl_->footer.entry_count;
}

bool SSTableReader::HasBloomFilter() const {
  return impl_->footer.filter_size != 0;
}

const std::string& SSTableReader::path() const {
  return impl_->path;
}

uint32_t SSTableReader::format_version() const {
  return impl_->format_version;
}

const SSTableTimeMeta& SSTableReader::time_meta() const {
  return impl_->time_meta;
}

struct SSTableReader::Iterator::Impl {
  explicit Impl(const SSTableReader::Impl* reader_impl)
      : reader(reader_impl) {}

  Status LoadBlock(size_t index, bool seek_first_entry) {
    valid = false;
    entries.clear();
    current_block = index;
    current_entry = 0;
    status = Status::OK();
    if (index >= reader->index_entries.size()) {
      return Status::OK();
    }

    std::shared_ptr<const std::string> payload;
    status = reader->LoadBlock(
        reader->index_entries[index].block, &payload);
    if (!status.ok()) {
      return status;
    }
    status = reader->DecodeDataBlock(Slice(*payload), &entries);
    if (!status.ok()) {
      entries.clear();
      return status;
    }
    if (entries.empty()) {
      status = Status::Corruption("empty sstable data block");
      return status;
    }
    current_entry = seek_first_entry ? 0 : entries.size();
    valid = seek_first_entry;
    return status;
  }

  const SSTableReader::Impl* reader;
  size_t current_block = 0;
  size_t current_entry = 0;
  std::vector<BlockEntry> entries;
  Status status;
  bool valid = false;
};

SSTableReader::Iterator::Iterator(const SSTableReader* reader)
    : impl_(std::make_unique<Impl>(reader->impl_.get())) {}

SSTableReader::Iterator::~Iterator() = default;

bool SSTableReader::Iterator::Valid() const {
  return impl_->valid;
}

void SSTableReader::Iterator::SeekToFirst() {
  impl_->valid = false;
  impl_->status = Status::OK();
  for (size_t i = 0; i < impl_->reader->index_entries.size(); ++i) {
    impl_->LoadBlock(i, true);
    if (!impl_->status.ok() || impl_->valid) {
      return;
    }
  }
}

void SSTableReader::Iterator::Seek(Slice user_key) {
  InternalKey target;
  target.user_key = user_key.ToString();
  target.sequence = kMaxSequenceNumber;
  target.type = ValueType::kValue;
  Seek(target);
}

void SSTableReader::Iterator::Seek(const InternalKey& target) {
  impl_->valid = false;
  impl_->status = Status::OK();

  const auto index = std::lower_bound(
      impl_->reader->index_entries.begin(),
      impl_->reader->index_entries.end(), target,
      [](const IndexEntry& entry, const InternalKey& wanted) {
        return CompareInternalKeys(entry.last_key, wanted) < 0;
      });
  if (index == impl_->reader->index_entries.end()) {
    return;
  }

  const size_t first_block = static_cast<size_t>(
      index - impl_->reader->index_entries.begin());
  for (size_t block = first_block;
       block < impl_->reader->index_entries.size(); ++block) {
    impl_->LoadBlock(block, true);
    if (!impl_->status.ok()) {
      return;
    }
    const auto entry = std::lower_bound(
        impl_->entries.begin(), impl_->entries.end(), target,
        [](const BlockEntry& current, const InternalKey& wanted) {
          return CompareInternalKeys(current.key, wanted) < 0;
        });
    if (entry != impl_->entries.end()) {
      impl_->current_entry = static_cast<size_t>(
          entry - impl_->entries.begin());
      impl_->valid = true;
      return;
    }
  }
}

void SSTableReader::Iterator::Next() {
  if (!impl_->valid) {
    return;
  }
  ++impl_->current_entry;
  if (impl_->current_entry < impl_->entries.size()) {
    return;
  }

  impl_->valid = false;
  for (size_t block = impl_->current_block + 1;
       block < impl_->reader->index_entries.size(); ++block) {
    impl_->LoadBlock(block, true);
    if (!impl_->status.ok() || impl_->valid) {
      return;
    }
  }
}

const InternalKey& SSTableReader::Iterator::key() const {
  return impl_->entries[impl_->current_entry].key;
}

Slice SSTableReader::Iterator::value() const {
  return Slice(impl_->entries[impl_->current_entry].value);
}

const Status& SSTableReader::Iterator::status() const {
  return impl_->status;
}

}  // namespace raftkv
