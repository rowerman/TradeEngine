#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>

#include <te/sbe/crc32c.h>
#include <te/sbe/endian.h>
#include <te/sbe/status.h>

namespace te::sbe {

inline constexpr std::uint16_t kEnvelopeMagic = 0x5342U;
inline constexpr std::uint8_t kEnvelopeVersion = 1U;
inline constexpr std::uint8_t kEnvelopeFlagHasCrc32c = 0x01U;
inline constexpr std::size_t kDefaultMaxEnvelopePayloadBytes = 16U * 1024U * 1024U;

struct EnvelopeHeader {
    std::uint16_t magic{kEnvelopeMagic};
    std::uint8_t version{kEnvelopeVersion};
    std::uint8_t flags{0};
    std::uint32_t payload_size{0};
    std::uint64_t sequence{0};
    std::uint32_t crc32c{0};
    std::uint32_t reserved{0};

    static constexpr std::size_t kEncodedBytes = 24;
    static constexpr std::size_t kMagicOffset = 0;
    static constexpr std::size_t kVersionOffset = 2;
    static constexpr std::size_t kFlagsOffset = 3;
    static constexpr std::size_t kPayloadSizeOffset = 4;
    static constexpr std::size_t kSequenceOffset = 8;
    static constexpr std::size_t kCrc32cOffset = 16;
    static constexpr std::size_t kReservedOffset = 20;
};

struct EnvelopeFrame {
    EnvelopeHeader header{};
    std::span<const std::byte> payload{};
    std::size_t consumed_bytes{0};
};

class EnvelopeCodec {
   public:
    static constexpr std::size_t kEncodedBytes = EnvelopeHeader::kEncodedBytes;
    static constexpr std::uint16_t kMagic = kEnvelopeMagic;
    static constexpr std::uint8_t kVersion = kEnvelopeVersion;
    static constexpr std::uint8_t kFlagHasCrc32c = kEnvelopeFlagHasCrc32c;
    static constexpr std::size_t kDefaultMaxPayloadBytes = kDefaultMaxEnvelopePayloadBytes;

    [[nodiscard]] static CodecStatus Encode(
        std::span<std::byte> out_buffer, std::span<const std::byte> payload,
        std::uint64_t sequence, std::uint8_t flags = kEnvelopeFlagHasCrc32c,
        std::size_t max_payload_bytes = kDefaultMaxEnvelopePayloadBytes,
        std::size_t* out_written = nullptr) noexcept {
        if (out_written != nullptr) {
            *out_written = 0;
        }
        if (payload.size() > max_payload_bytes ||
            payload.size() > static_cast<std::size_t>(
                                std::numeric_limits<std::uint32_t>::max())) {
            return CodecStatus::kInvalidLength;
        }
        if (out_buffer.size() < kEncodedBytes ||
            payload.size() > out_buffer.size() - kEncodedBytes) {
            return CodecStatus::kOverflow;
        }
        if (!payload.empty() && payload.data() == nullptr) {
            return CodecStatus::kInvalidLength;
        }

        std::byte* dst = out_buffer.data();
        StoreUnaligned<std::uint16_t, Endianness::kLittle>(
            dst + EnvelopeHeader::kMagicOffset, kEnvelopeMagic);
        StoreUnaligned<std::uint8_t, Endianness::kLittle>(
            dst + EnvelopeHeader::kVersionOffset, kEnvelopeVersion);
        StoreUnaligned<std::uint8_t, Endianness::kLittle>(
            dst + EnvelopeHeader::kFlagsOffset, flags);
        StoreUnaligned<std::uint32_t, Endianness::kLittle>(
            dst + EnvelopeHeader::kPayloadSizeOffset,
            static_cast<std::uint32_t>(payload.size()));
        StoreUnaligned<std::uint64_t, Endianness::kLittle>(
            dst + EnvelopeHeader::kSequenceOffset, sequence);
        StoreUnaligned<std::uint32_t, Endianness::kLittle>(
            dst + EnvelopeHeader::kCrc32cOffset, 0U);
        StoreUnaligned<std::uint32_t, Endianness::kLittle>(
            dst + EnvelopeHeader::kReservedOffset, 0U);

        if (!payload.empty()) {
            std::memcpy(dst + kEncodedBytes, payload.data(), payload.size());
        }

        if ((flags & kEnvelopeFlagHasCrc32c) != 0U) {
            std::uint32_t state = Crc32cInit();
            state = Crc32cUpdate(state, dst, kEncodedBytes);
            if (!payload.empty()) {
                state = Crc32cUpdate(state, payload.data(), payload.size());
            }
            StoreUnaligned<std::uint32_t, Endianness::kLittle>(
                dst + EnvelopeHeader::kCrc32cOffset, Crc32cFinalize(state));
        }

        if (out_written != nullptr) {
            *out_written = kEncodedBytes + payload.size();
        }
        return CodecStatus::kOk;
    }

    [[nodiscard]] static CodecStatus DecodeHeader(
        std::span<const std::byte> buffer, EnvelopeHeader* out,
        std::size_t max_payload_bytes = kDefaultMaxEnvelopePayloadBytes) noexcept {
        // CodecStatus has no dedicated null-pointer code; map null out to kInvalidLength.
        if (out == nullptr) {
            return CodecStatus::kInvalidLength;
        }
        if (buffer.size() < kEncodedBytes) {
            return CodecStatus::kNeedMoreData;
        }
        const std::byte* src = buffer.data();
        EnvelopeHeader header{};
        header.magic = LoadUnaligned<std::uint16_t, Endianness::kLittle>(
            src + EnvelopeHeader::kMagicOffset);
        header.version = LoadUnaligned<std::uint8_t, Endianness::kLittle>(
            src + EnvelopeHeader::kVersionOffset);
        header.flags = LoadUnaligned<std::uint8_t, Endianness::kLittle>(
            src + EnvelopeHeader::kFlagsOffset);
        header.payload_size = LoadUnaligned<std::uint32_t, Endianness::kLittle>(
            src + EnvelopeHeader::kPayloadSizeOffset);
        header.sequence = LoadUnaligned<std::uint64_t, Endianness::kLittle>(
            src + EnvelopeHeader::kSequenceOffset);
        header.crc32c = LoadUnaligned<std::uint32_t, Endianness::kLittle>(
            src + EnvelopeHeader::kCrc32cOffset);
        header.reserved = LoadUnaligned<std::uint32_t, Endianness::kLittle>(
            src + EnvelopeHeader::kReservedOffset);

        if (header.magic != kEnvelopeMagic) {
            return CodecStatus::kInvalidMagic;
        }
        if (header.version != kEnvelopeVersion) {
            return CodecStatus::kVersionMismatch;
        }
        if (static_cast<std::size_t>(header.payload_size) > max_payload_bytes) {
            return CodecStatus::kInvalidLength;
        }
        *out = header;
        return CodecStatus::kOk;
    }

    [[nodiscard]] static CodecStatus DecodeFrame(
        std::span<const std::byte> buffer, EnvelopeFrame* out,
        std::size_t max_payload_bytes = kDefaultMaxEnvelopePayloadBytes) noexcept {
        if (out == nullptr) {
            return CodecStatus::kInvalidLength;
        }
        if (buffer.size() < kEncodedBytes) {
            return CodecStatus::kNeedMoreData;
        }
        EnvelopeHeader header{};
        const CodecStatus header_status =
            DecodeHeader(buffer, &header, max_payload_bytes);
        if (header_status != CodecStatus::kOk) {
            return header_status;
        }
        const std::size_t payload_size = static_cast<std::size_t>(header.payload_size);
        if (payload_size > buffer.size() - kEncodedBytes) {
            return CodecStatus::kNeedMoreData;
        }

        const std::byte* payload_bytes = buffer.data() + kEncodedBytes;
        if ((header.flags & kEnvelopeFlagHasCrc32c) != 0U) {
            std::array<std::byte, kEncodedBytes> header_copy{};
            std::memcpy(header_copy.data(), buffer.data(), kEncodedBytes);
            std::memset(header_copy.data() + EnvelopeHeader::kCrc32cOffset, 0,
                        sizeof(std::uint32_t));
            std::uint32_t state = Crc32cInit();
            state = Crc32cUpdate(state, header_copy.data(), kEncodedBytes);
            if (payload_size != 0U) {
                state = Crc32cUpdate(state, payload_bytes, payload_size);
            }
            if (Crc32cFinalize(state) != header.crc32c) {
                return CodecStatus::kChecksumMismatch;
            }
        } else if (header.crc32c != 0U) {
            // Encode leaves crc32c zero when kHasCrc32c is clear; a nonzero value
            // means the flags bit was cleared after checksum generation.
            return CodecStatus::kChecksumMismatch;
        }

        EnvelopeFrame frame{};
        frame.header = header;
        frame.payload = std::span<const std::byte>{payload_bytes, payload_size};
        frame.consumed_bytes = kEncodedBytes + payload_size;
        *out = frame;
        return CodecStatus::kOk;
    }
};

}  // namespace te::sbe
