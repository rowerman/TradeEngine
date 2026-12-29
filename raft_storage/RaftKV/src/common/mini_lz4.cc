#include "raftkv/common/mini_lz4.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace raftkv {
namespace {

constexpr size_t kMinMatchLength = 4;
constexpr size_t kLastLiterals = 5;
constexpr size_t kMatchFindLimit = 12;
constexpr size_t kMaxOffset = 65535;
constexpr int kHashLog = 16;
constexpr size_t kHashSize = 1U << kHashLog;
constexpr uint32_t kInvalidPos = 0xFFFFFFFFU;

// 以主机字节序读取 4 字节整数（避免未对齐访问 UB）。
uint32_t Load32(const char* data) {
  uint32_t value = 0;
  std::memcpy(&value, data, sizeof(value));
  return value;
}

// 将 4 字节序列哈希到 16 位桶。
size_t HashSequence(uint32_t seq) {
  return static_cast<size_t>((seq * 2654435761U) >> (32 - kHashLog));
}

// 写入扩展长度字节：每满 255 写一个 0xFF，最后写余数。
void AppendLengthExtension(std::string* dst, size_t extra) {
  while (extra >= 255) {
    dst->push_back(static_cast<char>(255));
    extra -= 255;
  }
  dst->push_back(static_cast<char>(extra));
}

// 写入带匹配的序列：token + 字面量 + offset + 匹配长度扩展。
void EmitMatchSequence(const char* src, size_t anchor, size_t literal_len,
                       size_t offset, size_t match_len, std::string* dst) {
  const size_t match_code = match_len - kMinMatchLength;
  const unsigned char match_nibble =
      static_cast<unsigned char>(std::min<size_t>(match_code, 15));
  const unsigned char lit_nibble =
      static_cast<unsigned char>(std::min<size_t>(literal_len, 15));
  dst->push_back(static_cast<char>((lit_nibble << 4) | match_nibble));
  if (lit_nibble == 15) {
    AppendLengthExtension(dst, literal_len - 15);
  }
  dst->append(src + anchor, literal_len);
  dst->push_back(static_cast<char>(offset & 0xFFU));
  dst->push_back(static_cast<char>((offset >> 8U) & 0xFFU));
  if (match_nibble == 15) {
    AppendLengthExtension(dst, match_code - 15);
  }
}

// 写入末尾字面量序列（无 offset 与匹配）。
void EmitFinalLiterals(const char* src, size_t anchor, size_t literal_len,
                       std::string* dst) {
  const unsigned char lit_nibble =
      static_cast<unsigned char>(std::min<size_t>(literal_len, 15));
  dst->push_back(static_cast<char>(lit_nibble << 4));
  if (lit_nibble == 15) {
    AppendLengthExtension(dst, literal_len - 15);
  }
  dst->append(src + anchor, literal_len);
}

// 读取长度扩展字节并累加到 value，超出 limit 或截断时返回 false。
bool ReadLengthExtension(const unsigned char*& p, const unsigned char* end,
                         size_t limit, size_t* value) {
  while (true) {
    if (p >= end) {
      return false;
    }
    const size_t byte = *p++;
    if (byte > limit - *value) {
      return false;
    }
    *value += byte;
    if (byte < 255) {
      return true;
    }
  }
}

}  // namespace

Status MiniLz4Compress(Slice input, std::string* output,
                       size_t max_uncompressed_size) {
  if (output == nullptr) {
    return Status::InvalidArgument("mini_lz4: output is null");
  }
  if (input.size() > max_uncompressed_size) {
    return Status::InvalidArgument("mini_lz4: input exceeds max size");
  }
  const size_t input_size = input.size();
  if (input_size == 0) {
    output->clear();
    return Status::OK();
  }

  const char* src = input.data();
  std::string compressed;
  // 预留略大于输入的空间，避免频繁扩容；同时防止加法溢出。
  const size_t max_size = std::numeric_limits<size_t>::max();
  if (input_size <= max_size - input_size / 255 - 16) {
    compressed.reserve(input_size + input_size / 255 + 16);
  }

  // 输入过短或位置索引超出 32 位时，仅输出字面量序列。
  if (input_size <= kMatchFindLimit ||
      input_size > static_cast<size_t>(kInvalidPos)) {
    EmitFinalLiterals(src, 0, input_size, &compressed);
    output->swap(compressed);
    return Status::OK();
  }

  const size_t match_start_limit = input_size - kMatchFindLimit;
  const size_t match_end_limit = input_size - kLastLiterals;
  std::vector<uint32_t> table(kHashSize, kInvalidPos);
  size_t anchor = 0;
  size_t ip = 0;
  while (ip < match_start_limit) {
    const uint32_t seq = Load32(src + ip);
    const size_t hash = HashSequence(seq);
    const uint32_t candidate = table[hash];
    table[hash] = static_cast<uint32_t>(ip);
    if (candidate != kInvalidPos && ip - candidate <= kMaxOffset &&
        Load32(src + candidate) == seq) {
      const size_t offset = ip - candidate;
      size_t match_len = kMinMatchLength;
      // 向前扩展匹配，末尾至少保留 5 字节字面量。
      while (ip + match_len < match_end_limit &&
             src[candidate + match_len] == src[ip + match_len]) {
        ++match_len;
      }
      EmitMatchSequence(src, anchor, ip - anchor, offset, match_len,
                        &compressed);
      ip += match_len;
      anchor = ip;
      // 将匹配末尾前两个位置写入哈希表，提升后续匹配命中率。
      if (ip >= 2 && ip - 2 < match_start_limit) {
        table[HashSequence(Load32(src + ip - 2))] = static_cast<uint32_t>(ip - 2);
      }
      continue;
    }
    ++ip;
  }

  EmitFinalLiterals(src, anchor, input_size - anchor, &compressed);
  output->swap(compressed);
  return Status::OK();
}

Status MiniLz4CompressOrNone(Slice input, std::string* output,
                             bool* compressed,
                             size_t max_uncompressed_size) {
  if (output == nullptr || compressed == nullptr) {
    return Status::InvalidArgument("mini_lz4: output or compressed is null");
  }
  if (input.size() > max_uncompressed_size) {
    return Status::InvalidArgument("mini_lz4: input exceeds max size");
  }

  std::string candidate;
  Status status = MiniLz4Compress(input, &candidate, max_uncompressed_size);
  if (!status.ok()) {
    return status;
  }
  // 只有严格变小时才采用压缩流，避免不可压缩数据膨胀。
  if (!input.empty() && candidate.size() < input.size()) {
    *compressed = true;
    output->swap(candidate);
    return Status::OK();
  }
  *compressed = false;
  *output = input.ToString();
  return Status::OK();
}

Status MiniLz4Decompress(Slice input, size_t expected_uncompressed_size,
                         std::string* output,
                         size_t max_uncompressed_size) {
  if (output == nullptr) {
    return Status::InvalidArgument("mini_lz4: output is null");
  }
  if (expected_uncompressed_size > max_uncompressed_size) {
    return Status::Corruption("mini_lz4: expected size exceeds limit");
  }
  if (expected_uncompressed_size == 0) {
    if (!input.empty()) {
      return Status::Corruption("mini_lz4: non-empty input for empty output");
    }
    output->clear();
    return Status::OK();
  }
  if (input.empty()) {
    return Status::Corruption("mini_lz4: empty input for non-empty output");
  }

  // 预分配上限：避免仅凭 expected 一次性分配大块内存（解压炸弹防护）。
  const size_t max_size = std::numeric_limits<size_t>::max();
  size_t scaled_input = expected_uncompressed_size;
  if (input.size() <= max_size / 4) {
    scaled_input = std::min(input.size() * 4, expected_uncompressed_size);
  }
  const size_t reserve_limit = std::min(
      expected_uncompressed_size, std::max<size_t>(scaled_input, 256));
  std::string decoded;
  decoded.reserve(reserve_limit);

  const unsigned char* p = reinterpret_cast<const unsigned char*>(input.data());
  const unsigned char* const end = p + input.size();
  while (true) {
    if (p >= end) {
      return Status::Corruption("mini_lz4: truncated token");
    }
    const unsigned int token = *p++;
    size_t literal_len = token >> 4;
    const size_t remaining_for_literals =
        expected_uncompressed_size - decoded.size();
    if (literal_len > remaining_for_literals) {
      return Status::Corruption("mini_lz4: literal length exceeds expected");
    }
    if (literal_len == 15 &&
        !ReadLengthExtension(p, end, remaining_for_literals, &literal_len)) {
      return Status::Corruption("mini_lz4: invalid literal length");
    }
    if (literal_len > static_cast<size_t>(end - p)) {
      return Status::Corruption("mini_lz4: truncated literals");
    }
    if (literal_len > 0) {
      decoded.append(reinterpret_cast<const char*>(p), literal_len);
      p += literal_len;
    }
    if (p == end) {
      // 末尾序列必须携带字面量，且低 4 位匹配长度必须为 0。
      if (literal_len == 0) {
        return Status::Corruption("mini_lz4: missing final literals");
      }
      if ((token & 0x0FU) != 0) {
        return Status::Corruption(
            "mini_lz4: non-zero match length in final sequence");
      }
      break;
    }
    if (end - p < 2) {
      return Status::Corruption("mini_lz4: truncated offset");
    }
    const size_t offset = static_cast<size_t>(p[0]) |
                          (static_cast<size_t>(p[1]) << 8);
    p += 2;
    if (offset == 0) {
      return Status::Corruption("mini_lz4: zero offset");
    }
    if (offset > decoded.size()) {
      return Status::Corruption("mini_lz4: offset out of range");
    }
    const size_t remaining_for_match =
        expected_uncompressed_size - decoded.size();
    size_t match_len = 4U + (token & 0x0FU);
    if (match_len > remaining_for_match) {
      return Status::Corruption("mini_lz4: match length exceeds expected");
    }
    if ((token & 0x0FU) == 15 &&
        !ReadLengthExtension(p, end, remaining_for_match, &match_len)) {
      return Status::Corruption("mini_lz4: invalid match length");
    }
    // 逐字节复制，正确处理 offset < match_len 的重叠匹配。
    const size_t old_size = decoded.size();
    decoded.resize(old_size + match_len);
    for (size_t i = 0; i < match_len; ++i) {
      decoded[old_size + i] = decoded[old_size - offset + i];
    }
  }
  if (decoded.size() != expected_uncompressed_size) {
    return Status::Corruption("mini_lz4: decoded size mismatch");
  }
  output->swap(decoded);
  return Status::OK();
}

}  // namespace raftkv
