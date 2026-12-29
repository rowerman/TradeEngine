#ifndef RAFTKV_STORAGE_BLOCK_CODEC_H_
#define RAFTKV_STORAGE_BLOCK_CODEC_H_

#include <cstddef>
#include <cstdint>
#include <string>

#include "raftkv/common/slice.h"
#include "raftkv/common/status.h"

namespace raftkv {

// SSTable 数据块支持的压缩类型，对应持久化格式中的单字节编码。
enum class BlockCompressionType : uint8_t {
  kNone = 0,
  kMiniLz4 = 1,
  kTsColumnar = 2,
};

// 判断原始单字节编码是否为合法的块压缩类型。
inline bool IsValidBlockCompressionType(uint8_t raw) {
  return raw == static_cast<uint8_t>(BlockCompressionType::kNone) ||
         raw == static_cast<uint8_t>(BlockCompressionType::kMiniLz4) ||
         raw == static_cast<uint8_t>(BlockCompressionType::kTsColumnar);
}

// 返回压缩类型的稳定名称，未知类型返回 "Unknown"。
inline const char* BlockCompressionTypeName(BlockCompressionType type) {
  switch (type) {
    case BlockCompressionType::kNone:
      return "None";
    case BlockCompressionType::kMiniLz4:
      return "MiniLz4";
    case BlockCompressionType::kTsColumnar:
      return "TsColumnar";
  }
  return "Unknown";
}

// 块编解码抽象接口：各压缩算法通过子类实现。
class BlockCodec {
 public:
  virtual ~BlockCodec() = default;

  // 返回该编解码器对应的压缩类型。
  virtual BlockCompressionType type() const = 0;

  // 将 input 编码写入 output。
  virtual Status Compress(Slice input, std::string* output) const = 0;

  // 将 input 解码写入 output，并校验期望的原始大小。
  virtual Status Decompress(Slice input,
                            size_t expected_uncompressed_size,
                            std::string* output) const = 0;
};

}  // namespace raftkv

#endif  // RAFTKV_STORAGE_BLOCK_CODEC_H_
