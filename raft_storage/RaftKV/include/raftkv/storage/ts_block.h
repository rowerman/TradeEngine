#ifndef RAFTKV_STORAGE_TS_BLOCK_H_
#define RAFTKV_STORAGE_TS_BLOCK_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "raftkv/common/slice.h"
#include "raftkv/common/status.h"
#include "raftkv/storage/internal_key.h"
#include "raftkv/storage/ts_key_codec.h"

namespace raftkv {

// 列式 Tick 块魔数："TSB1" 的小端表示。
inline constexpr uint32_t kTsBlockMagic = 0x31425354U;

// TickValue 的定长规范编码大小（32 字节）。
inline constexpr size_t kTickValueSize = 32;

// 单个 Tick 块允许的最大条目数。
inline constexpr uint32_t kMaxTsBlockEntries = 1U * 1024U * 1024U;

// 单个 Tick 块前缀的最大长度，防止前缀长度放大解码内存。
inline constexpr size_t kMaxTsBlockPrefixSize = 1024;

// 单个 Tick 块解码后的总字节上限（与 kSSTableMaxBlockSize 对齐）。
inline constexpr size_t kMaxTsBlockDecodedBytes = 64U * 1024U * 1024U;

// 定长 32 字节的 Tick 行情值；编解码按位模式无损保存。
struct TickValue {
  double price = 0.0;
  double bid = 0.0;
  double ask = 0.0;
  int64_t volume = 0;
};

// 将 TickValue 追加编码到 dst（32 字节小端）；dst 为空时安全返回。
void EncodeTickValue(const TickValue& tick, std::string* dst);

// 编码 TickValue 并返回结果字符串。
std::string EncodeTickValue(const TickValue& tick);

// 严格解码 32 字节 TickValue；失败时不修改 *out。
Status DecodeTickValue(Slice encoded, TickValue* out);

// 列式 Tick 块的单条逻辑记录。
struct TsBlockEntry {
  InternalKey key;
  std::string value;
};

// 列式 Tick 块构建器；遇到任一不合规条目即整块失效，直到 Reset()。
class TsBlockBuilder {
 public:
  // 使用指定的时序 Key 前缀构造构建器（默认 "ts:"）。
  explicit TsBlockBuilder(Slice key_prefix = Slice(kDefaultTsKeyPrefix));

  // 尝试追加一条记录；不满足列式块约束时置失效并返回 false。
  bool TryAdd(const InternalKey& key, Slice value);

  // 当前块仍可列式编码且至少包含一条记录时返回 true。
  bool eligible() const;

  // 返回已收集的条目数。
  size_t entry_count() const;

  // 清空条目并恢复可收集状态，保留前缀配置。
  void Reset();

  // 将已收集条目编码为列式块；失败时不修改 *output。
  Status Finish(std::string* output) const;

 private:
  std::string prefix_;
  bool eligible_ = true;
  std::vector<TsBlockEntry> entries_;
};

// 列式 Tick 块读取器。
class TsBlockReader {
 public:
  // 严格解码列式块并还原完整 InternalKey 与 TickValue；失败时不修改 *entries。
  static Status Decode(Slice payload, std::vector<TsBlockEntry>* entries);
};

}  // namespace raftkv

#endif  // RAFTKV_STORAGE_TS_BLOCK_H_
