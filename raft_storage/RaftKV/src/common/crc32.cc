#include "raftkv/common/crc32.h"

#include <array>
#include <cstring>

#if defined(__SSE4_2__) && (defined(__x86_64__) || defined(_M_X64))
#include <nmmintrin.h>
#endif

namespace raftkv {
namespace {

constexpr uint32_t kCrc32Polynomial = 0xEDB88320U;

std::array<uint32_t, 256> MakeCrc32Table() {
  std::array<uint32_t, 256> table{};
  for (size_t value = 0; value < table.size(); ++value) {
    uint32_t remainder = static_cast<uint32_t>(value);
    for (int bit = 0; bit < 8; ++bit) {
      if ((remainder & 1U) != 0) {
        remainder = (remainder >> 1U) ^ kCrc32Polynomial;
      } else {
        remainder >>= 1U;
      }
    }
    table[value] = remainder;
  }
  return table;
}

const std::array<uint32_t, 256>& GetCrc32Table() {
  static const std::array<uint32_t, 256> table = MakeCrc32Table();
  return table;
}

#if !(defined(__SSE4_2__) && (defined(__x86_64__) || defined(_M_X64)))
constexpr uint32_t kCrc32cPolynomial = 0x82F63B78U;

// 生成 CRC-32C（反射多项式 0x82F63B78U）的 256 项查表。
std::array<uint32_t, 256> MakeCrc32cTable() {
  std::array<uint32_t, 256> table{};
  for (size_t value = 0; value < table.size(); ++value) {
    uint32_t remainder = static_cast<uint32_t>(value);
    for (int bit = 0; bit < 8; ++bit) {
      if ((remainder & 1U) != 0) {
        remainder = (remainder >> 1U) ^ kCrc32cPolynomial;
      } else {
        remainder >>= 1U;
      }
    }
    table[value] = remainder;
  }
  return table;
}

const std::array<uint32_t, 256>& GetCrc32cTable() {
  static const std::array<uint32_t, 256> table = MakeCrc32cTable();
  return table;
}

// 软件查表路径：对已反转的内部 CRC 状态逐字节更新。
uint32_t Crc32cUpdateSoftware(uint32_t crc, const char* data, size_t size) {
  const auto& table = GetCrc32cTable();
  for (size_t i = 0; i < size; ++i) {
    const auto byte = static_cast<unsigned char>(data[i]);
    crc = table[(crc ^ byte) & 0xFFU] ^ (crc >> 8U);
  }
  return crc;
}
#endif

}  // namespace

uint32_t Crc32(const char* data, size_t size) {
  uint32_t crc = 0xFFFFFFFFU;
  const auto& table = GetCrc32Table();
  for (size_t i = 0; i < size; ++i) {
    const auto byte = static_cast<unsigned char>(data[i]);
    crc = table[(crc ^ byte) & 0xFFU] ^ (crc >> 8U);
  }
  return crc ^ 0xFFFFFFFFU;
}

uint32_t Crc32(Slice data) {
  return Crc32(data.data(), data.size());
}

uint32_t Crc32cExtend(uint32_t init_crc, const char* data, size_t size) {
  // 空输入不触碰 data，直接保留前序 finalize 结果。
  if (size == 0) {
    return init_crc;
  }
  // 先反转为内部非 finalize 状态，续算后再反转回去。
  uint32_t crc = init_crc ^ 0xFFFFFFFFU;
#if defined(__SSE4_2__) && (defined(__x86_64__) || defined(_M_X64))
  // 硬件路径：每次以 memcpy 读取 8 字节，避免未对齐解引用 UB。
  size_t offset = 0;
  while (size - offset >= 8) {
    uint64_t word = 0;
    std::memcpy(&word, data + offset, sizeof(word));
    crc = static_cast<uint32_t>(
        _mm_crc32_u64(static_cast<unsigned long long>(crc),
                      static_cast<unsigned long long>(word)));
    offset += 8;
  }
  while (offset < size) {
    crc = _mm_crc32_u8(crc, static_cast<unsigned char>(data[offset]));
    ++offset;
  }
#else
  crc = Crc32cUpdateSoftware(crc, data, size);
#endif
  return crc ^ 0xFFFFFFFFU;
}

uint32_t Crc32cExtend(uint32_t init_crc, Slice data) {
  return Crc32cExtend(init_crc, data.data(), data.size());
}

uint32_t Crc32c(const char* data, size_t size) {
  return Crc32cExtend(0U, data, size);
}

uint32_t Crc32c(Slice data) {
  return Crc32cExtend(0U, data.data(), data.size());
}

}  // namespace raftkv
