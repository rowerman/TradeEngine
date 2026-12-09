#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace feedhub {

inline constexpr std::uint16_t kRawTickMagic = 0x4648;

enum class TickMessageType : std::uint8_t {
  kAdd = 1,
  kModify = 2,
  kCancel = 3,
  kTrade = 4,
};

#pragma pack(push, 1)
// 40 字节行情帧；解码后所有整数字段为主机字节序。
struct RawTickWire {
  std::uint16_t magic{0};
  std::uint8_t msg_type{0};
  std::uint8_t reserved{0};
  std::uint32_t symbol_id{0};
  std::uint64_t seq_num{0};
  std::uint64_t timestamp_ns{0};
  std::int64_t price{0};
  std::int64_t qty{0};
};
#pragma pack(pop)

static_assert(std::endian::native == std::endian::little ||
              std::endian::native == std::endian::big);
static_assert(std::is_standard_layout_v<RawTickWire>);
static_assert(std::is_trivially_copyable_v<RawTickWire>);
static_assert(sizeof(RawTickWire) == 40);
static_assert(alignof(RawTickWire) == 1);
static_assert(offsetof(RawTickWire, msg_type) == 2);
static_assert(offsetof(RawTickWire, symbol_id) == 4);
static_assert(offsetof(RawTickWire, seq_num) == 8);
static_assert(offsetof(RawTickWire, timestamp_ns) == 16);
static_assert(offsetof(RawTickWire, price) == 24);
static_assert(offsetof(RawTickWire, qty) == 32);

constexpr std::uint16_t ByteSwap16(std::uint16_t value) noexcept {
  return static_cast<std::uint16_t>((value >> 8U) | (value << 8U));
}

constexpr std::uint32_t ByteSwap32(std::uint32_t value) noexcept {
  return ((value & 0xFF00'0000U) >> 24U) |
         ((value & 0x00FF'0000U) >> 8U) |
         ((value & 0x0000'FF00U) << 8U) |
         ((value & 0x0000'00FFU) << 24U);
}

constexpr std::uint64_t ByteSwap64(std::uint64_t value) noexcept {
  return ((value & 0xFF00'0000'0000'0000ULL) >> 56U) |
         ((value & 0x00FF'0000'0000'0000ULL) >> 40U) |
         ((value & 0x0000'FF00'0000'0000ULL) >> 24U) |
         ((value & 0x0000'00FF'0000'0000ULL) >> 8U) |
         ((value & 0x0000'0000'FF00'0000ULL) << 8U) |
         ((value & 0x0000'0000'00FF'0000ULL) << 24U) |
         ((value & 0x0000'0000'0000'FF00ULL) << 40U) |
         ((value & 0x0000'0000'0000'00FFULL) << 56U);
}

constexpr std::uint16_t FromBigEndian(std::uint16_t value) noexcept {
  if constexpr (std::endian::native == std::endian::little) {
    return ByteSwap16(value);
  }
  return value;
}

constexpr std::uint32_t FromBigEndian(std::uint32_t value) noexcept {
  if constexpr (std::endian::native == std::endian::little) {
    return ByteSwap32(value);
  }
  return value;
}

constexpr std::uint64_t FromBigEndian(std::uint64_t value) noexcept {
  if constexpr (std::endian::native == std::endian::little) {
    return ByteSwap64(value);
  }
  return value;
}

constexpr std::int64_t FromBigEndian(std::int64_t value) noexcept {
  return std::bit_cast<std::int64_t>(
      FromBigEndian(std::bit_cast<std::uint64_t>(value)));
}

constexpr std::uint16_t ToBigEndian(std::uint16_t value) noexcept {
  return FromBigEndian(value);
}

constexpr std::uint32_t ToBigEndian(std::uint32_t value) noexcept {
  return FromBigEndian(value);
}

constexpr std::uint64_t ToBigEndian(std::uint64_t value) noexcept {
  return FromBigEndian(value);
}

constexpr std::int64_t ToBigEndian(std::int64_t value) noexcept {
  return std::bit_cast<std::int64_t>(
      ToBigEndian(std::bit_cast<std::uint64_t>(value)));
}

}  // namespace feedhub

