#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <type_traits>

namespace gateway::wire {

inline constexpr std::uint16_t kOrderWireMagic = 0x4F52;
inline constexpr std::uint16_t kMarketDataWireMagic = 0x4D44;
inline constexpr std::uint8_t kWireProtocolVersion = 1;
inline constexpr std::size_t kWireHeaderBytes = 24;
inline constexpr std::size_t kMaxWireFrameBytes = 128;
inline constexpr std::size_t kWireChecksumOffset = 16;

enum class CodecStatus : std::uint8_t {
  kOk,
  kNeedMoreData,
  kInvalidMagic,
  kUnsupportedVersion,
  kUnknownMessageType,
  kInvalidPayloadLength,
  kChecksumMismatch,
  kInvalidMessage,
};

#pragma pack(push, 1)
// 公共帧头在线路上固定为 24 字节，所有整数使用大端序。
struct FrameHeaderWire {
  std::uint16_t magic{0};
  std::uint8_t version{0};
  std::uint8_t message_type{0};
  std::uint16_t flags{0};
  std::uint16_t payload_size{0};
  std::uint64_t sequence{0};
  std::uint32_t checksum{0};
  std::uint32_t reserved{0};
};
#pragma pack(pop)

static_assert(std::endian::native == std::endian::little ||
              std::endian::native == std::endian::big);
static_assert(std::is_standard_layout_v<FrameHeaderWire>);
static_assert(std::is_trivially_copyable_v<FrameHeaderWire>);
static_assert(sizeof(FrameHeaderWire) == kWireHeaderBytes);
static_assert(alignof(FrameHeaderWire) == 1);
static_assert(offsetof(FrameHeaderWire, magic) == 0);
static_assert(offsetof(FrameHeaderWire, flags) == 4);
static_assert(offsetof(FrameHeaderWire, payload_size) == 6);
static_assert(offsetof(FrameHeaderWire, sequence) == 8);
static_assert(offsetof(FrameHeaderWire, checksum) ==
              kWireChecksumOffset);

// 已转换为主机字节序的公开帧头。
struct FrameHeader {
  std::uint8_t message_type{0};
  std::uint16_t flags{0};
  std::uint16_t payload_size{0};
  std::uint64_t sequence{0};
};

struct EncodedFrame {
  std::array<std::byte, kMaxWireFrameBytes> bytes{};
  std::size_t size{0};

  [[nodiscard]] std::span<const std::byte> view() const noexcept {
    return {bytes.data(), size};
  }
};

struct EncodeResult {
  CodecStatus status{CodecStatus::kOk};
  EncodedFrame frame;

  [[nodiscard]] bool ok() const noexcept {
    return status == CodecStatus::kOk;
  }
};

struct HeaderDecodeResult {
  CodecStatus status{CodecStatus::kOk};
  FrameHeader header;

  [[nodiscard]] bool ok() const noexcept {
    return status == CodecStatus::kOk;
  }
};

struct PayloadDecodeResult {
  CodecStatus status{CodecStatus::kOk};
  std::span<const std::byte> payload;
  std::size_t frame_size{0};

  [[nodiscard]] bool ok() const noexcept {
    return status == CodecStatus::kOk;
  }
};

constexpr std::uint16_t ByteSwap16(std::uint16_t value) noexcept {
  return static_cast<std::uint16_t>((value >> 8U) |
                                    (value << 8U));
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

namespace detail {

constexpr std::array<std::uint32_t, 256> MakeCrc32Table() noexcept {
  std::array<std::uint32_t, 256> table{};
  for (std::size_t index = 0; index < table.size(); ++index) {
    std::uint32_t value = static_cast<std::uint32_t>(index);
    for (int bit = 0; bit < 8; ++bit) {
      value = (value & 1U) != 0 ? (value >> 1U) ^ 0xEDB88320U
                                : value >> 1U;
    }
    table[index] = value;
  }
  return table;
}

inline constexpr std::array<std::uint32_t, 256> kCrc32Table =
    MakeCrc32Table();

constexpr std::uint32_t Crc32Update(
    std::uint32_t state,
    std::span<const std::byte> bytes) noexcept {
  for (const std::byte byte : bytes) {
    const std::uint8_t value = std::to_integer<std::uint8_t>(byte);
    state = kCrc32Table[(state ^ value) & 0xFFU] ^ (state >> 8U);
  }
  return state;
}

template <typename Wire>
[[nodiscard]] constexpr Wire ReadWire(
    std::span<const std::byte> bytes) noexcept {
  static_assert(std::is_trivially_copyable_v<Wire>);
  if (bytes.size() < sizeof(Wire)) {
    return {};
  }
  std::array<std::byte, sizeof(Wire)> local{};
  std::copy_n(bytes.begin(), sizeof(Wire), local.begin());
  return std::bit_cast<Wire>(local);
}

template <typename Wire>
[[nodiscard]] constexpr std::array<std::byte, sizeof(Wire)>
WriteWire(const Wire& wire) noexcept {
  static_assert(std::is_trivially_copyable_v<Wire>);
  return std::bit_cast<std::array<std::byte, sizeof(Wire)>>(wire);
}

}  // namespace detail

// 计算标准 CRC32；帧校验把帧头校验字段置零后与负载连续参与计算。
[[nodiscard]] constexpr std::uint32_t ComputeCrc32(
    std::span<const std::byte> bytes) noexcept {
  return detail::Crc32Update(0xFFFFFFFFU, bytes) ^ 0xFFFFFFFFU;
}

[[nodiscard]] constexpr std::uint32_t ComputeCrc32(
    std::span<const std::byte> first,
    std::span<const std::byte> second) noexcept {
  std::uint32_t state = 0xFFFFFFFFU;
  state = detail::Crc32Update(state, first);
  state = detail::Crc32Update(state, second);
  return state ^ 0xFFFFFFFFU;
}

// 关闭校验字段后计算 CRC，再把大端校验和写回固定帧头。
[[nodiscard]] inline EncodeResult EncodeFrame(
    std::uint16_t magic, std::uint8_t message_type,
    std::uint64_t sequence, std::uint16_t flags,
    std::span<const std::byte> payload) noexcept {
  EncodeResult result;
  const std::size_t frame_size =
      kWireHeaderBytes + payload.size();
  if (payload.size() >
          kMaxWireFrameBytes - kWireHeaderBytes ||
      payload.size() > std::numeric_limits<std::uint16_t>::max()) {
    result.status = CodecStatus::kInvalidPayloadLength;
    return result;
  }

  FrameHeaderWire wire{
      .magic = ToBigEndian(magic),
      .version = kWireProtocolVersion,
      .message_type = message_type,
      .flags = ToBigEndian(flags),
      .payload_size = ToBigEndian(
          static_cast<std::uint16_t>(payload.size())),
      .sequence = ToBigEndian(sequence),
      .checksum = 0,
      .reserved = 0,
  };
  std::array<std::byte, kWireHeaderBytes> header_bytes =
      detail::WriteWire(wire);
  std::copy(header_bytes.begin(), header_bytes.end(),
            result.frame.bytes.begin());
  std::copy(payload.begin(), payload.end(),
            result.frame.bytes.begin() +
                static_cast<std::ptrdiff_t>(kWireHeaderBytes));

  const std::span<const std::byte> frame_prefix(
      result.frame.bytes.data(), frame_size);
  wire.checksum = ToBigEndian(ComputeCrc32(frame_prefix));
  header_bytes = detail::WriteWire(wire);
  std::copy(header_bytes.begin(), header_bytes.end(),
            result.frame.bytes.begin());
  result.frame.size = frame_size;
  return result;
}

[[nodiscard]] inline HeaderDecodeResult DecodeFrameHeader(
    std::span<const std::byte> input,
    std::uint16_t expected_magic) noexcept {
  HeaderDecodeResult result;
  if (input.size() < kWireHeaderBytes) {
    result.status = CodecStatus::kNeedMoreData;
    return result;
  }

  const FrameHeaderWire wire = detail::ReadWire<FrameHeaderWire>(
      input.first(kWireHeaderBytes));
  const std::uint16_t magic = FromBigEndian(wire.magic);
  if (magic != expected_magic) {
    result.status = CodecStatus::kInvalidMagic;
    return result;
  }
  if (wire.version != kWireProtocolVersion) {
    result.status = CodecStatus::kUnsupportedVersion;
    return result;
  }
  result.header = {
      .message_type = wire.message_type,
      .flags = FromBigEndian(wire.flags),
      .payload_size = FromBigEndian(wire.payload_size),
      .sequence = FromBigEndian(wire.sequence),
  };
  return result;
}

// 校验负载长度和校验和，成功时返回指向输入缓冲区的负载视图。
[[nodiscard]] inline PayloadDecodeResult DecodeFramePayload(
    std::span<const std::byte> input,
    const FrameHeader& header,
    std::size_t expected_payload_size) noexcept {
  PayloadDecodeResult result;
  if (header.payload_size != expected_payload_size ||
      kWireHeaderBytes + expected_payload_size >
          kMaxWireFrameBytes) {
    result.status = CodecStatus::kInvalidPayloadLength;
    return result;
  }

  const std::size_t frame_size =
      kWireHeaderBytes + expected_payload_size;
  if (input.size() < frame_size) {
    result.status = CodecStatus::kNeedMoreData;
    return result;
  }

  FrameHeaderWire wire = detail::ReadWire<FrameHeaderWire>(
      input.first(kWireHeaderBytes));
  const std::uint32_t expected_checksum =
      FromBigEndian(wire.checksum);
  wire.checksum = 0;
  const std::array<std::byte, kWireHeaderBytes> zeroed_header =
      detail::WriteWire(wire);
  const std::span<const std::byte> payload =
      input.subspan(kWireHeaderBytes, expected_payload_size);
  const std::uint32_t actual_checksum =
      ComputeCrc32(zeroed_header, payload);
  if (actual_checksum != expected_checksum) {
    result.status = CodecStatus::kChecksumMismatch;
    return result;
  }

  result.payload = payload;
  result.frame_size = frame_size;
  return result;
}

}  // namespace gateway::wire
