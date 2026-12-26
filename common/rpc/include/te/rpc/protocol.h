#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

namespace te::rpc {

inline constexpr std::size_t kFrameLengthPrefixSize = 4;
inline constexpr std::size_t kFrameHeaderSize = 24;
inline constexpr std::uint16_t kProtocolMagic = 0x5250;
inline constexpr std::uint8_t kProtocolVersion = 1;
inline constexpr std::size_t kMaxPayloadSize = 16U * 1024U * 1024U;
// Includes the frame header and payload, but not the four-byte length prefix.
inline constexpr std::size_t kMaxFrameSize = kMaxPayloadSize + kFrameHeaderSize;

// All flags occupy bits 0-3 (LSB = bit 0); other bits are reserved.
inline constexpr std::uint8_t kFlagIsResponse = 1U << 0;
inline constexpr std::uint8_t kFlagIsHeartbeat = 1U << 1;
inline constexpr std::uint8_t kFlagHasCrc32c = 1U << 2;
inline constexpr std::uint8_t kFlagCompressed = 1U << 3;
inline constexpr std::uint8_t kKnownFlagsMask =
    kFlagIsResponse | kFlagIsHeartbeat | kFlagHasCrc32c | kFlagCompressed;

constexpr bool HasUnknownFlags(std::uint8_t flags) noexcept {
    return (flags & static_cast<std::uint8_t>(~kKnownFlagsMask)) != 0;
}

constexpr bool IsResponse(std::uint8_t flags) noexcept {
    return (flags & kFlagIsResponse) != 0;
}

constexpr bool IsHeartbeat(std::uint8_t flags) noexcept {
    return (flags & kFlagIsHeartbeat) != 0;
}

constexpr bool HasCrc32c(std::uint8_t flags) noexcept {
    return (flags & kFlagHasCrc32c) != 0;
}

constexpr bool IsCompressed(std::uint8_t flags) noexcept {
    return (flags & kFlagCompressed) != 0;
}

struct RpcFrameHeader {
    std::uint16_t magic{};
    std::uint8_t version{};
    std::uint8_t flags{};
    // Request frames use 0 (RpcStatus::kOk) on the wire.
    std::uint16_t status{};
    // Must be zero.
    std::uint16_t reserved{};
    std::uint64_t req_id{};
    std::uint32_t method_id{};
    // Covers the 24B big-endian wire header (with crc32c zeroed) followed by payload.
    std::uint32_t crc32c{};
};

static_assert(sizeof(RpcFrameHeader) == kFrameHeaderSize);
static_assert(std::is_trivially_copyable_v<RpcFrameHeader>);
static_assert(std::is_standard_layout_v<RpcFrameHeader>);
static_assert(offsetof(RpcFrameHeader, magic) == 0);
static_assert(offsetof(RpcFrameHeader, version) == 2);
static_assert(offsetof(RpcFrameHeader, flags) == 3);
static_assert(offsetof(RpcFrameHeader, status) == 4);
static_assert(offsetof(RpcFrameHeader, reserved) == 6);
static_assert(offsetof(RpcFrameHeader, req_id) == 8);
static_assert(offsetof(RpcFrameHeader, method_id) == 16);
static_assert(offsetof(RpcFrameHeader, crc32c) == 20);

static_assert((kFlagIsResponse & (kFlagIsResponse - 1)) == 0);
static_assert((kFlagIsHeartbeat & (kFlagIsHeartbeat - 1)) == 0);
static_assert((kFlagHasCrc32c & (kFlagHasCrc32c - 1)) == 0);
static_assert((kFlagCompressed & (kFlagCompressed - 1)) == 0);
static_assert((kFlagIsResponse & kFlagIsHeartbeat) == 0);
static_assert((kFlagIsResponse & kFlagHasCrc32c) == 0);
static_assert((kFlagIsResponse & kFlagCompressed) == 0);
static_assert((kFlagIsHeartbeat & kFlagHasCrc32c) == 0);
static_assert((kFlagIsHeartbeat & kFlagCompressed) == 0);
static_assert((kFlagHasCrc32c & kFlagCompressed) == 0);
static_assert(kKnownFlagsMask == 0x0F);

namespace detail {

template <typename UInt>
constexpr void StoreBigEndian(
    std::span<std::uint8_t, kFrameHeaderSize> bytes,
    std::size_t offset,
    UInt value) noexcept {
    static_assert(std::is_unsigned_v<UInt> && !std::is_same_v<UInt, bool>);
    for (std::size_t index = 0; index < sizeof(UInt); ++index) {
        const auto shift = static_cast<unsigned>(8 * (sizeof(UInt) - 1 - index));
        bytes[offset + index] = static_cast<std::uint8_t>(value >> shift);
    }
}

template <typename UInt>
constexpr UInt LoadBigEndian(
    std::span<const std::uint8_t, kFrameHeaderSize> bytes,
    std::size_t offset) noexcept {
    static_assert(std::is_unsigned_v<UInt> && !std::is_same_v<UInt, bool>);
    UInt value = 0;
    for (std::size_t index = 0; index < sizeof(UInt); ++index) {
        value = static_cast<UInt>(
            static_cast<UInt>(value << 8) | static_cast<UInt>(bytes[offset + index]));
    }
    return value;
}

}  // namespace detail

constexpr void EncodeFrameHeader(
    const RpcFrameHeader& header,
    std::span<std::uint8_t, kFrameHeaderSize> bytes) noexcept {
    detail::StoreBigEndian(bytes, 0, header.magic);
    bytes[2] = header.version;
    bytes[3] = header.flags;
    detail::StoreBigEndian(bytes, 4, header.status);
    detail::StoreBigEndian(bytes, 6, header.reserved);
    detail::StoreBigEndian(bytes, 8, header.req_id);
    detail::StoreBigEndian(bytes, 16, header.method_id);
    detail::StoreBigEndian(bytes, 20, header.crc32c);
}

constexpr void DecodeFrameHeader(
    std::span<const std::uint8_t, kFrameHeaderSize> bytes,
    RpcFrameHeader& header) noexcept {
    header.magic = detail::LoadBigEndian<std::uint16_t>(bytes, 0);
    header.version = bytes[2];
    header.flags = bytes[3];
    header.status = detail::LoadBigEndian<std::uint16_t>(bytes, 4);
    header.reserved = detail::LoadBigEndian<std::uint16_t>(bytes, 6);
    header.req_id = detail::LoadBigEndian<std::uint64_t>(bytes, 8);
    header.method_id = detail::LoadBigEndian<std::uint32_t>(bytes, 16);
    header.crc32c = detail::LoadBigEndian<std::uint32_t>(bytes, 20);
}

}  // namespace te::rpc
