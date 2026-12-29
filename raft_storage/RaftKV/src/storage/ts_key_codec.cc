#include "raftkv/storage/ts_key_codec.h"

#include <cstdint>
#include <cstring>
#include <limits>

#include "raftkv/common/coding.h"

namespace raftkv {
namespace {

// 判断 prefix 是否与 dst 当前缓冲区存在内存重叠。
bool PrefixOverlapsDst(Slice prefix, const std::string& dst) {
  if (prefix.empty() || dst.empty()) {
    return false;
  }
  const uintptr_t prefix_begin = reinterpret_cast<uintptr_t>(prefix.data());
  const uintptr_t prefix_end = prefix_begin + prefix.size();
  const uintptr_t dst_begin = reinterpret_cast<uintptr_t>(dst.data());
  const uintptr_t dst_end = dst_begin + dst.size();
  return prefix_begin < dst_end && dst_begin < prefix_end;
}

// 追加 prefix 并预留 tail_size 字节，返回尾部区域偏移。
// 若 prefix 指向 dst 自身内存，先拷贝避免 resize 后读取悬空指针。
size_t AppendPrefixAndReserve(Slice prefix, size_t tail_size,
                              std::string* dst) {
  std::string owned_prefix;
  if (PrefixOverlapsDst(prefix, *dst)) {
    owned_prefix.assign(prefix.data(), prefix.size());
    prefix = Slice(owned_prefix);
  }
  const size_t original_size = dst->size();
  dst->resize(original_size + prefix.size() + tail_size);
  if (!prefix.empty()) {
    std::memcpy(dst->data() + original_size, prefix.data(), prefix.size());
  }
  return original_size + prefix.size();
}

// 校验完整时序 Key 的长度与前缀；通过时返回数据体起始偏移。
bool CheckFullKey(Slice encoded, Slice expected_prefix, size_t* body_offset) {
  if (encoded.size() != expected_prefix.size() + kTsKeyFixedBodySize) {
    return false;
  }
  if (!encoded.starts_with(expected_prefix)) {
    return false;
  }
  *body_offset = expected_prefix.size();
  return true;
}

}  // namespace

void EncodeTsKey(Slice prefix, const TsKey& key, std::string* dst) {
  if (dst == nullptr) {
    return;
  }
  // 一次性扩容后原地写入，避免多次重分配。
  const size_t body_offset =
      AppendPrefixAndReserve(prefix, kTsKeyFixedBodySize, dst);
  char* body = dst->data() + body_offset;
  // 各字段按大端排列，保证字节字典序等于数值序。
  EncodeBigEndian32(body, key.symbol_id);
  EncodeBigEndian64(body + 4, key.bucket_ts_ns);
  EncodeBigEndian64(body + 12, key.seq);
}

std::string EncodeTsKey(Slice prefix, const TsKey& key) {
  std::string encoded;
  encoded.reserve(prefix.size() + kTsKeyFixedBodySize);
  EncodeTsKey(prefix, key, &encoded);
  return encoded;
}

std::string EncodeTsKey(const TsKey& key) {
  return EncodeTsKey(Slice(kDefaultTsKeyPrefix), key);
}

Status DecodeTsKey(Slice encoded, Slice expected_prefix, TsKey* out) {
  if (out == nullptr) {
    return Status::InvalidArgument("output is null");
  }
  size_t body_offset = 0;
  if (!CheckFullKey(encoded, expected_prefix, &body_offset)) {
    return Status::Corruption("invalid ts key length or prefix");
  }
  // 全部校验通过后再解出字段并写回输出参数。
  const char* body = encoded.data() + body_offset;
  TsKey decoded;
  decoded.symbol_id = DecodeBigEndian32(body);
  decoded.bucket_ts_ns = DecodeBigEndian64(body + 4);
  decoded.seq = DecodeBigEndian64(body + 12);
  *out = decoded;
  return Status::OK();
}

Status DecodeTsKey(Slice encoded, TsKey* out) {
  return DecodeTsKey(encoded, Slice(kDefaultTsKeyPrefix), out);
}

bool IsValidTsKey(Slice encoded, Slice expected_prefix) {
  size_t body_offset = 0;
  return CheckFullKey(encoded, expected_prefix, &body_offset);
}

void EncodeTsSymbolPrefix(Slice prefix, uint32_t symbol_id,
                          std::string* dst) {
  if (dst == nullptr) {
    return;
  }
  const size_t id_offset =
      AppendPrefixAndReserve(prefix, sizeof(uint32_t), dst);
  // symbol_id 使用大端编码，与完整 Key 保持相同字典序。
  EncodeBigEndian32(dst->data() + id_offset, symbol_id);
}

bool DecodeTsSymbolPrefix(Slice encoded, Slice expected_prefix,
                          uint32_t* symbol_id_out) {
  if (symbol_id_out == nullptr) {
    return false;
  }
  const size_t min_size = expected_prefix.size() + sizeof(uint32_t);
  if (encoded.size() < min_size) {
    return false;
  }
  if (!encoded.starts_with(expected_prefix)) {
    return false;
  }
  *symbol_id_out =
      DecodeBigEndian32(encoded.data() + expected_prefix.size());
  return true;
}

bool SameTsSymbol(Slice lhs, Slice rhs, Slice expected_prefix,
                  uint32_t* symbol_id_out) {
  TsKey lhs_key;
  TsKey rhs_key;
  // 两端都必须是合法完整时序 Key。
  if (!DecodeTsKey(lhs, expected_prefix, &lhs_key).ok()) {
    return false;
  }
  if (!DecodeTsKey(rhs, expected_prefix, &rhs_key).ok()) {
    return false;
  }
  if (lhs_key.symbol_id != rhs_key.symbol_id) {
    return false;
  }
  if (symbol_id_out != nullptr) {
    *symbol_id_out = lhs_key.symbol_id;
  }
  return true;
}

bool SameTsSymbolRange(Slice start_key, Slice end_key, Slice expected_prefix,
                       uint32_t* symbol_id_out) {
  const size_t min_size = expected_prefix.size() + sizeof(uint32_t);
  const size_t max_size =
      expected_prefix.size() + kTsKeyFixedBodySize;
  // 端点允许是完整 Key 或 symbol/time 前缀，长度需落在合法区间内。
  if (start_key.size() < min_size || start_key.size() > max_size ||
      end_key.size() < min_size || end_key.size() > max_size) {
    return false;
  }
  if (!start_key.starts_with(expected_prefix) ||
      !end_key.starts_with(expected_prefix)) {
    return false;
  }
  const uint32_t start_symbol =
      DecodeBigEndian32(start_key.data() + expected_prefix.size());
  const uint32_t end_symbol =
      DecodeBigEndian32(end_key.data() + expected_prefix.size());
  if (start_symbol != end_symbol) {
    return false;
  }
  if (symbol_id_out != nullptr) {
    *symbol_id_out = start_symbol;
  }
  return true;
}

Status ExtractTsSymbolAndTime(Slice encoded, Slice expected_prefix,
                              uint32_t* symbol_id, uint64_t* bucket_ts_ns) {
  if (symbol_id == nullptr || bucket_ts_ns == nullptr) {
    return Status::InvalidArgument("output is null");
  }
  size_t body_offset = 0;
  if (!CheckFullKey(encoded, expected_prefix, &body_offset)) {
    return Status::Corruption("invalid ts key length or prefix");
  }
  const char* body = encoded.data() + body_offset;
  // 校验通过后再一次性写回输出参数。
  const uint32_t decoded_symbol = DecodeBigEndian32(body);
  const uint64_t decoded_ts = DecodeBigEndian64(body + 4);
  *symbol_id = decoded_symbol;
  *bucket_ts_ns = decoded_ts;
  return Status::OK();
}

bool EncodeTsSymbolUpperBound(Slice prefix, uint32_t symbol_id,
                              std::string* dst) {
  if (dst == nullptr) {
    return false;
  }
  // 最大 symbol_id 加一会溢出，拒绝生成上界。
  if (symbol_id == std::numeric_limits<uint32_t>::max()) {
    return false;
  }
  EncodeTsSymbolPrefix(prefix, symbol_id + 1, dst);
  return true;
}

}  // namespace raftkv
