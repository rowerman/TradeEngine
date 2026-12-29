#ifndef RAFTKV_COMMON_CRC32_H_
#define RAFTKV_COMMON_CRC32_H_

#include <cstddef>
#include <cstdint>

#include "raftkv/common/slice.h"

namespace raftkv {

// 计算标准 CRC-32/ISO-HDLC 校验值。
uint32_t Crc32(const char* data, size_t size);

// 计算 Slice 引用字节的标准 CRC-32/ISO-HDLC 校验值。
uint32_t Crc32(Slice data);

// 在已 finalize 的前序校验值 init_crc 基础上续算 CRC-32C（Castagnoli）。
// init_crc 初始传 0；size 为 0 时直接返回 init_crc。
uint32_t Crc32cExtend(uint32_t init_crc, const char* data, size_t size);

// 在已 finalize 的前序校验值 init_crc 基础上续算 Slice 的 CRC-32C。
uint32_t Crc32cExtend(uint32_t init_crc, Slice data);

// 计算标准 CRC-32C（Castagnoli）校验值，等价于 Crc32cExtend(0, data, size)。
uint32_t Crc32c(const char* data, size_t size);

// 计算 Slice 引用字节的标准 CRC-32C（Castagnoli）校验值。
uint32_t Crc32c(Slice data);

}  // namespace raftkv

#endif  // RAFTKV_COMMON_CRC32_H_
