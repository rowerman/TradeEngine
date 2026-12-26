#include "te/rpc/codec.h"

#include <array>
#include <cstring>
#include <stdexcept>

namespace te::rpc {
namespace {

constexpr std::array<std::uint32_t, 256> MakeCrc32cTable() noexcept {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t index = 0; index < table.size(); ++index) {
        std::uint32_t value = index;
        for (int bit = 0; bit < 8; ++bit) {
            value = (value & 1U) != 0
                        ? (value >> 1U) ^ 0x82F63B78U
                        : value >> 1U;
        }
        table[index] = value;
    }
    return table;
}

constexpr std::array<std::uint32_t, 256> kCrc32cTable = MakeCrc32cTable();

void StoreBigEndian(
    std::uint8_t* destination,
    std::size_t offset,
    std::uint32_t value) noexcept {
    for (std::size_t index = 0; index < sizeof(value); ++index) {
        const unsigned shift =
            static_cast<unsigned>(8 * (sizeof(value) - 1 - index));
        destination[offset + index] = static_cast<std::uint8_t>(value >> shift);
    }
}

}  // namespace

std::uint32_t ComputeCrc32c(
    const std::uint8_t* data,
    std::size_t size,
    std::uint32_t init) noexcept {
    std::uint32_t crc = ~init;
    for (std::size_t index = 0; index < size; ++index) {
        crc = kCrc32cTable[(crc ^ data[index]) & 0xFFU] ^ (crc >> 8U);
    }
    return ~crc;
}

std::uint32_t ComputeFrameCrc32c(
    std::span<const std::uint8_t, kFrameHeaderSize> wire_header,
    std::string_view payload) noexcept {
    std::array<std::uint8_t, kFrameHeaderSize> crc_header{};
    std::memcpy(crc_header.data(), wire_header.data(), crc_header.size());
    std::fill(crc_header.begin() + 20, crc_header.end(), 0U);

    std::uint32_t crc =
        ComputeCrc32c(crc_header.data(), crc_header.size(), 0);
    return ComputeCrc32c(
        reinterpret_cast<const std::uint8_t*>(payload.data()),
        payload.size(),
        crc);
}

RpcCodec::RpcCodec(std::size_t max_frame_size)
    : max_frame_size_(max_frame_size) {
    if (max_frame_size < kFrameHeaderSize ||
        max_frame_size > kMaxFrameSize) {
        throw std::invalid_argument(
            "RpcCodec max_frame_size is outside the supported range");
    }
}

bool RpcCodec::Encode(
    const RpcFrameHeader& header,
    std::string_view payload,
    te::net::Buffer* out) const {
    if (out == nullptr ||
        payload.size() > max_frame_size_ - kFrameHeaderSize ||
        header.reserved != 0) {
        return false;
    }

    RpcFrameHeader encoded_header = header;
    std::array<std::uint8_t, kFrameHeaderSize> wire_header{};
    encoded_header.crc32c = 0;
    EncodeFrameHeader(encoded_header, wire_header);
    if (HasCrc32c(encoded_header.flags)) {
        StoreBigEndian(
            wire_header.data(),
            20,
            ComputeFrameCrc32c(wire_header, payload));
    }

    const std::size_t frame_size =
        kFrameHeaderSize + payload.size();
    const std::uint32_t wire_frame_size =
        static_cast<std::uint32_t>(frame_size);
    out->EnsureWritableBytes(kFrameLengthPrefixSize + frame_size);

    char* const output = out->BeginWrite();
    auto* const wire_output =
        reinterpret_cast<std::uint8_t*>(output);
    StoreBigEndian(wire_output, 0, wire_frame_size);
    std::memcpy(
        output + kFrameLengthPrefixSize,
        wire_header.data(),
        wire_header.size());
    if (!payload.empty()) {
        std::memcpy(
            output + kFrameLengthPrefixSize + kFrameHeaderSize,
            payload.data(),
            payload.size());
    }
    out->HasWritten(kFrameLengthPrefixSize + frame_size);
    return true;
}

DecodeStatus RpcCodec::DecodeOne(
    te::net::Buffer* buf,
    RpcFrameHeader* out_header,
    std::string_view* out_payload) const noexcept {
    if (buf->ReadableBytes() < kFrameLengthPrefixSize) {
        return DecodeStatus::kNeedMoreData;
    }

    const std::int32_t raw_frame_size = buf->PeekInt32();
    if (raw_frame_size <
            static_cast<std::int32_t>(kFrameHeaderSize) ||
        static_cast<std::size_t>(raw_frame_size) > max_frame_size_) {
        return DecodeStatus::kInvalidLength;
    }

    const auto frame_size = static_cast<std::size_t>(raw_frame_size);
    if (buf->ReadableBytes() <
        kFrameLengthPrefixSize + frame_size) {
        return DecodeStatus::kNeedMoreData;
    }

    const auto* const bytes =
        reinterpret_cast<const std::uint8_t*>(buf->Peek());
    const std::span<const std::uint8_t, kFrameHeaderSize>
        wire_header{bytes + kFrameLengthPrefixSize,
                    kFrameHeaderSize};
    RpcFrameHeader header{};
    DecodeFrameHeader(wire_header, header);

    if (header.magic != kProtocolMagic) {
        return DecodeStatus::kBadMagic;
    }
    if (header.version != kProtocolVersion) {
        return DecodeStatus::kUnsupportedVersion;
    }
    if (HasUnknownFlags(header.flags)) {
        return DecodeStatus::kUnknownFlags;
    }
    if (header.reserved != 0) {
        return DecodeStatus::kNonZeroReserved;
    }
    if (!IsResponse(header.flags) && header.status != 0) {
        return DecodeStatus::kInvalidRequestStatus;
    }

    const std::string_view payload{
        reinterpret_cast<const char*>(
            bytes + kFrameLengthPrefixSize + kFrameHeaderSize),
        frame_size - kFrameHeaderSize};
    if (HasCrc32c(header.flags) &&
        ComputeFrameCrc32c(wire_header, payload) != header.crc32c) {
        return DecodeStatus::kCrcMismatch;
    }

    *out_header = header;
    *out_payload = payload;
    return DecodeStatus::kOk;
}

}  // namespace te::rpc
