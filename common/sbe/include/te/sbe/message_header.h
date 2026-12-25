#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

#include <te/sbe/endian.h>
#include <te/sbe/status.h>

namespace te::sbe {

struct MessageHeader {
    std::uint16_t block_length{0};
    std::uint16_t template_id{0};
    std::uint16_t schema_id{0};
    std::uint16_t version{0};

    static constexpr std::size_t kEncodedBytes = 8;
    static constexpr std::size_t kBlockLengthOffset = 0;
    static constexpr std::size_t kTemplateIdOffset = 2;
    static constexpr std::size_t kSchemaIdOffset = 4;
    static constexpr std::size_t kVersionOffset = 6;
};

static_assert(sizeof(MessageHeader) == MessageHeader::kEncodedBytes,
              "MessageHeader must be exactly 8 bytes");
static_assert(std::is_standard_layout_v<MessageHeader>,
              "MessageHeader must be standard layout");

template <Endianness Order = Endianness::kLittle>
[[nodiscard]] CodecStatus EncodeMessageHeader(const MessageHeader& header,
                                              std::span<std::byte> out) noexcept {
    if (out.size() < MessageHeader::kEncodedBytes) {
        return CodecStatus::kOverflow;
    }
    std::byte* dst = out.data();
    StoreUnaligned<std::uint16_t, Order>(dst + MessageHeader::kBlockLengthOffset,
                                         header.block_length);
    StoreUnaligned<std::uint16_t, Order>(dst + MessageHeader::kTemplateIdOffset,
                                         header.template_id);
    StoreUnaligned<std::uint16_t, Order>(dst + MessageHeader::kSchemaIdOffset,
                                         header.schema_id);
    StoreUnaligned<std::uint16_t, Order>(dst + MessageHeader::kVersionOffset,
                                         header.version);
    return CodecStatus::kOk;
}

template <Endianness Order = Endianness::kLittle>
[[nodiscard]] CodecStatus DecodeMessageHeader(std::span<const std::byte> in,
                                              MessageHeader* out) noexcept {
    // CodecStatus has no dedicated null-pointer code; map null out to kInvalidLength.
    if (out == nullptr) {
        return CodecStatus::kInvalidLength;
    }
    if (in.size() < MessageHeader::kEncodedBytes) {
        return CodecStatus::kTruncated;
    }
    const std::byte* src = in.data();
    MessageHeader decoded{};
    decoded.block_length = LoadUnaligned<std::uint16_t, Order>(
        src + MessageHeader::kBlockLengthOffset);
    decoded.template_id = LoadUnaligned<std::uint16_t, Order>(
        src + MessageHeader::kTemplateIdOffset);
    decoded.schema_id = LoadUnaligned<std::uint16_t, Order>(
        src + MessageHeader::kSchemaIdOffset);
    decoded.version = LoadUnaligned<std::uint16_t, Order>(
        src + MessageHeader::kVersionOffset);
    *out = decoded;
    return CodecStatus::kOk;
}

[[nodiscard]] constexpr CodecStatus ValidateSchemaId(
    const MessageHeader& header, std::uint16_t expected_schema_id) noexcept {
    if (header.schema_id != expected_schema_id) {
        return CodecStatus::kSchemaMismatch;
    }
    return CodecStatus::kOk;
}

[[nodiscard]] constexpr CodecStatus ValidateMessageHeader(
    const MessageHeader& header, std::uint16_t expected_schema_id,
    std::uint16_t expected_template_id) noexcept {
    if (header.schema_id != expected_schema_id) {
        return CodecStatus::kSchemaMismatch;
    }
    if (header.template_id != expected_template_id) {
        return CodecStatus::kTemplateMismatch;
    }
    return CodecStatus::kOk;
}

}  // namespace te::sbe
