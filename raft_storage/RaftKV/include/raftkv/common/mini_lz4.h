#ifndef RAFTKV_COMMON_MINI_LZ4_H_
#define RAFTKV_COMMON_MINI_LZ4_H_

#include <cstddef>
#include <string>

#include "raftkv/common/slice.h"
#include "raftkv/common/status.h"

namespace raftkv {

// 与 SSTable 最大块大小保持一致的压缩块上限。
inline constexpr size_t kMiniLz4MaxBlockSize = 64U * 1024U * 1024U;

// 将 input 压缩为经典 LZ4 block 格式；成功时替换 output 内容。
Status MiniLz4Compress(Slice input, std::string* output,
                       size_t max_uncompressed_size = kMiniLz4MaxBlockSize);

// 尝试压缩；仅当压缩结果严格小于输入时才输出压缩流，否则回退为原样保存。
Status MiniLz4CompressOrNone(
    Slice input, std::string* output, bool* compressed,
    size_t max_uncompressed_size = kMiniLz4MaxBlockSize);

// 解压 input 为 expected_uncompressed_size 字节；严格校验边界，失败时不修改 output。
Status MiniLz4Decompress(
    Slice input, size_t expected_uncompressed_size, std::string* output,
    size_t max_uncompressed_size = kMiniLz4MaxBlockSize);

}  // namespace raftkv

#endif  // RAFTKV_COMMON_MINI_LZ4_H_
