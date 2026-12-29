#ifndef RAFTKV_STORAGE_TS_KEY_CODEC_H_
#define RAFTKV_STORAGE_TS_KEY_CODEC_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "raftkv/common/slice.h"
#include "raftkv/common/status.h"

namespace raftkv {

// 时序 Key 的默认前缀。
inline constexpr std::string_view kDefaultTsKeyPrefix = "ts:";

// 时序 Key 固定体长度：symbol_id(4B) + bucket_ts_ns(8B) + seq(8B)。
inline constexpr size_t kTsKeyFixedBodySize = 20;

// 时序 Key 的逻辑字段。
struct TsKey {
  uint32_t symbol_id = 0;
  uint64_t bucket_ts_ns = 0;
  uint64_t seq = 0;
};

// 将时序 Key 按大端字段序追加编码到 dst；dst 为空时安全返回。
void EncodeTsKey(Slice prefix, const TsKey& key, std::string* dst);

// 编码时序 Key 并返回结果字符串。
std::string EncodeTsKey(Slice prefix, const TsKey& key);

// 使用默认前缀编码时序 Key。
std::string EncodeTsKey(const TsKey& key);

// 严格解析完整时序 Key；失败时不修改 out。
Status DecodeTsKey(Slice encoded, Slice expected_prefix, TsKey* out);

// 使用默认前缀严格解析完整时序 Key。
Status DecodeTsKey(Slice encoded, TsKey* out);

// 判断 encoded 是否为前缀匹配的合法完整时序 Key。
bool IsValidTsKey(Slice encoded, Slice expected_prefix);

// 将 prefix + symbol_id 编码追加到 dst；dst 为空时安全返回。
void EncodeTsSymbolPrefix(Slice prefix, uint32_t symbol_id, std::string* dst);

// 解析 symbol 前缀；要求长度不小于 prefix+4 且前缀匹配。
bool DecodeTsSymbolPrefix(Slice encoded, Slice expected_prefix,
                          uint32_t* symbol_id_out);

// 判断两个合法完整时序 Key 是否属于同一标的。
bool SameTsSymbol(Slice lhs, Slice rhs, Slice expected_prefix,
                  uint32_t* symbol_id_out = nullptr);

// 判断两个范围端点（完整 Key 或 symbol/time 前缀）是否属于同一标的，
// 供时间剪枝使用。允许的端点长度范围为 [prefix+4, prefix+20]，
// 以保证包含完整的 symbol_id；调用方负责保证区间合法（本函数不检查
// start_key <= end_key）。
bool SameTsSymbolRange(Slice start_key, Slice end_key, Slice expected_prefix,
                       uint32_t* symbol_id_out = nullptr);

// 从完整时序 Key 中提取标的与桶时间；严格校验长度与前缀。
Status ExtractTsSymbolAndTime(Slice encoded, Slice expected_prefix,
                              uint32_t* symbol_id, uint64_t* bucket_ts_ns);

// 生成下一个 symbol_id 的前缀作为 [start, end) 扫描上界；
// symbol_id 为 UINT32_MAX 或 dst 为空时返回 false。
bool EncodeTsSymbolUpperBound(Slice prefix, uint32_t symbol_id,
                              std::string* dst);

}  // namespace raftkv

#endif  // RAFTKV_STORAGE_TS_KEY_CODEC_H_
