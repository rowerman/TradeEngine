#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <span>

#include <te/sbe/fixed_block.h>

namespace {

int g_failures = 0;

void Check(bool condition, const char* expression, const char* file, int line) {
    if (!condition) {
        std::fprintf(stderr, "%s:%d: check failed: %s\n", file, line, expression);
        ++g_failures;
    }
}

}  // namespace

#define CHECK(...) Check(static_cast<bool>(__VA_ARGS__), #__VA_ARGS__, __FILE__, __LINE__)

namespace {

using te::sbe::CodecStatus;
using te::sbe::DecoderCursor;
using te::sbe::EncoderCursor;
using te::sbe::Endianness;
using te::sbe::FixedBlockReader;
using te::sbe::FixedBlockWriter;
using te::sbe::MessageHeader;

constexpr std::byte kSentinel{0xA5};
constexpr std::byte kGarbage{0xCC};
constexpr std::size_t kSizeMax = std::numeric_limits<std::size_t>::max();

void CheckSentinelRange(const std::byte* data, std::size_t begin, std::size_t end) {
    for (std::size_t i = begin; i < end; ++i) {
        CHECK(data[i] == kSentinel);
    }
}

template <Endianness Order>
void CheckRoundTrip(std::size_t offset) {
    constexpr std::size_t kBlockLen = 22;
    constexpr MessageHeader kHeader{
        .block_length = static_cast<std::uint16_t>(kBlockLen),
        .template_id = 0x0102,
        .schema_id = 0x0304,
        .version = 2,
    };

    std::array<std::byte, 64> buffer{};
    buffer.fill(kSentinel);
    const std::span<std::byte> enc_span{buffer.data() + offset, buffer.size() - offset};
    EncoderCursor<Order> enc{enc_span};
    CHECK(enc.Position() == 0);
    CHECK(enc.Written() == 0);
    CHECK(enc.Remaining() == enc_span.size());
    CHECK(!enc.IsInBlock());

    CHECK(enc.WriteHeader(kHeader) == CodecStatus::kOk);
    CHECK(enc.Position() == MessageHeader::kEncodedBytes);
    CHECK(enc.Written() == MessageHeader::kEncodedBytes);
    CHECK(enc.Remaining() == enc_span.size() - MessageHeader::kEncodedBytes);
    CHECK(!enc.IsInBlock());
    // WriteHeader inside block is rejected below; EnterBlock validates length.
    CHECK(enc.EnterBlock(kBlockLen, false) == CodecStatus::kOk);
    CHECK(enc.IsInBlock());
    CHECK(enc.EnterBlock(kBlockLen) == CodecStatus::kInvalidLength);
    CHECK(enc.WriteHeader(kHeader) == CodecStatus::kInvalidLength);
    CHECK(enc.CurrentBlock().BlockLength() == kBlockLen);
    CHECK(enc.CurrentBlock().Bytes().size() == kBlockLen);

    const std::array<std::byte, 3> payload{std::byte{0x11}, std::byte{0x22},
                                           std::byte{0x33}};
    CHECK(enc.template WriteScalar<std::uint16_t>(0, 0x1234) == CodecStatus::kOk);
    CHECK(enc.template WriteScalar<std::int32_t>(2, -123456) == CodecStatus::kOk);
    CHECK(enc.template WriteScalar<double>(6, 3.5) == CodecStatus::kOk);
    CHECK(enc.template WriteScalar<float>(14, -2.25F) == CodecStatus::kOk);
    CHECK(enc.template WriteScalar<std::uint8_t>(18, 0xAB) == CodecStatus::kOk);
    CHECK(enc.WriteBytes(19, payload) == CodecStatus::kOk);

    CHECK(enc.FinishBlock() == CodecStatus::kOk);
    CHECK(!enc.IsInBlock());
    CHECK(enc.Position() == MessageHeader::kEncodedBytes + kBlockLen);
    CHECK(enc.Written() == MessageHeader::kEncodedBytes + kBlockLen);
    CHECK(enc.FinishBlock() == CodecStatus::kInvalidLength);

    CheckSentinelRange(buffer.data(), 0, offset);
    CheckSentinelRange(buffer.data(), offset + MessageHeader::kEncodedBytes + kBlockLen,
                       buffer.size());

    const std::size_t total = MessageHeader::kEncodedBytes + kBlockLen;
    const std::span<const std::byte> dec_span{buffer.data() + offset, total};
    DecoderCursor<Order> dec{dec_span};
    CHECK(dec.Position() == 0);
    CHECK(dec.Remaining() == total);
    CHECK(dec.RemainingSpan().size() == total);
    CHECK(!dec.IsInBlock());

    // Out-of-block operations must fail without touching outputs.
    std::uint16_t tmp16 = 0;
    CHECK(dec.template ReadScalar<std::uint16_t>(0, 0, std::uint16_t{7}, &tmp16) ==
          CodecStatus::kInvalidLength);
    CHECK(tmp16 == 0);
    CHECK(dec.template ReadScalar<std::uint16_t>(0, &tmp16) == CodecStatus::kInvalidLength);
    CHECK(tmp16 == 0);
    std::span<const std::byte> bytes_out;
    CHECK(dec.ReadBytes(0, 1, &bytes_out) == CodecStatus::kInvalidLength);
    CHECK(bytes_out.empty());
    CHECK(dec.FinishBlock() == CodecStatus::kInvalidLength);
    CHECK(dec.Position() == 0);

    MessageHeader decoded{};
    CHECK(dec.ReadHeader(&decoded) == CodecStatus::kOk);
    CHECK(dec.Position() == MessageHeader::kEncodedBytes);
    CHECK(dec.Remaining() == kBlockLen);
    CHECK(decoded.block_length == kHeader.block_length);
    CHECK(decoded.template_id == kHeader.template_id);
    CHECK(decoded.schema_id == kHeader.schema_id);
    CHECK(decoded.version == kHeader.version);

    CHECK(dec.EnterBlock(kBlockLen, kHeader.version) == CodecStatus::kOk);
    CHECK(dec.IsInBlock());
    CHECK(dec.ReadHeader(&decoded) == CodecStatus::kInvalidLength);
    CHECK(dec.EnterBlock(0, 0) == CodecStatus::kInvalidLength);
    CHECK(dec.SkipBytes(1) == CodecStatus::kInvalidLength);
    CHECK(dec.Advance(1) == CodecStatus::kInvalidLength);
    CHECK(dec.CurrentBlock().BlockLength() == kBlockLen);
    CHECK(dec.CurrentBlock().ActingVersion() == kHeader.version);
    CHECK(dec.CurrentBlock().Bytes().size() == kBlockLen);

    std::uint16_t u16 = 0;
    CHECK(dec.template ReadScalar<std::uint16_t>(0, &u16) == CodecStatus::kOk);
    CHECK(u16 == 0x1234);
    u16 = 0;
    CHECK(dec.template ReadScalar<std::uint16_t>(0, 0, std::uint16_t{0}, &u16) == CodecStatus::kOk);
    CHECK(u16 == 0x1234);
    std::int32_t i32 = 0;
    CHECK(dec.template ReadScalar<std::int32_t>(2, &i32) == CodecStatus::kOk);
    CHECK(i32 == -123456);
    double d = 0.0;
    CHECK(dec.template ReadScalar<double>(6, &d) == CodecStatus::kOk);
    CHECK(d == 3.5);
    float f = 0.0F;
    CHECK(dec.template ReadScalar<float>(14, &f) == CodecStatus::kOk);
    CHECK(f == -2.25F);
    std::uint8_t u8 = 0;
    CHECK(dec.template ReadScalar<std::uint8_t>(18, &u8) == CodecStatus::kOk);
    CHECK(u8 == 0xAB);

    std::span<const std::byte> read_bytes;
    CHECK(dec.ReadBytes(19, 3, &read_bytes) == CodecStatus::kOk);
    CHECK(read_bytes.size() == 3);
    CHECK(read_bytes[0] == payload[0]);
    CHECK(read_bytes[1] == payload[1]);
    CHECK(read_bytes[2] == payload[2]);

    // Out-of-bounds reads do not modify *out.
    u16 = 0xBEEF;
    CHECK(dec.template ReadScalar<std::uint16_t>(21, &u16) == CodecStatus::kTruncated);
    CHECK(u16 == 0xBEEF);
    CHECK(dec.template ReadScalar<std::uint16_t>(22, &u16) == CodecStatus::kTruncated);
    CHECK(u16 == 0xBEEF);
    CHECK(dec.template ReadScalar<std::int32_t>(19, &i32) == CodecStatus::kTruncated);
    CHECK(i32 == -123456);
    CHECK(dec.ReadBytes(21, 2, &read_bytes) == CodecStatus::kTruncated);
    CHECK(read_bytes.size() == 3);
    CHECK(dec.ReadBytes(kSizeMax, 0, &read_bytes) == CodecStatus::kTruncated);
    CHECK(dec.template ReadScalar<std::uint16_t>(0, 0, std::uint16_t{0},
                                        static_cast<std::uint16_t*>(nullptr)) ==
          CodecStatus::kInvalidLength);

    // FinishBlock advances strictly by acting_block_len, leaving trailing bytes.
    CHECK(dec.FinishBlock() == CodecStatus::kOk);
    CHECK(!dec.IsInBlock());
    CHECK(dec.Position() == total);
    CHECK(dec.Remaining() == 0);
    CHECK(dec.RemainingSpan().empty());
    CHECK(dec.FinishBlock() == CodecStatus::kInvalidLength);
}

template <Endianness Order>
void CheckByteLayout() {
    std::array<std::byte, 8> buffer{};
    FixedBlockWriter<Order> writer{buffer};
    CHECK(writer.template WriteScalar<std::uint16_t>(0, 0x1234) == CodecStatus::kOk);
    CHECK(writer.template WriteScalar<std::uint32_t>(2, 0xA1B2C3D4U) == CodecStatus::kOk);
    if constexpr (Order == Endianness::kLittle) {
        CHECK(buffer[0] == std::byte{0x34});
        CHECK(buffer[1] == std::byte{0x12});
        CHECK(buffer[2] == std::byte{0xD4});
        CHECK(buffer[3] == std::byte{0xC3});
        CHECK(buffer[4] == std::byte{0xB2});
        CHECK(buffer[5] == std::byte{0xA1});
    } else {
        CHECK(buffer[0] == std::byte{0x12});
        CHECK(buffer[1] == std::byte{0x34});
        CHECK(buffer[2] == std::byte{0xA1});
        CHECK(buffer[3] == std::byte{0xB2});
        CHECK(buffer[4] == std::byte{0xC3});
        CHECK(buffer[5] == std::byte{0xD4});
    }
    FixedBlockReader<Order> reader{buffer};
    std::uint16_t u16 = 0;
    std::uint32_t u32 = 0;
    CHECK(reader.template ReadScalar<std::uint16_t>(0, &u16) == CodecStatus::kOk);
    CHECK(reader.template ReadScalar<std::uint32_t>(2, &u32) == CodecStatus::kOk);
    CHECK(u16 == 0x1234);
    CHECK(u32 == 0xA1B2C3D4U);
}

template <Endianness Order>
void CheckExtremeOffsets() {
    constexpr std::size_t kSize = 16;
    const std::array<std::size_t, 3> extreme_offsets{kSizeMax, kSizeMax - 1, kSizeMax - 7};

    // Writer: extreme offsets must never wrap and must not mutate the buffer.
    {
        std::array<std::byte, kSize> buffer{};
        buffer.fill(kSentinel);
        FixedBlockWriter<Order> writer{buffer};
        CHECK(writer.BlockLength() == kSize);
        for (const std::size_t offset : extreme_offsets) {
            CHECK(writer.template WriteScalar<std::uint8_t>(offset, 0x11) == CodecStatus::kOverflow);
            CHECK(writer.template WriteScalar<std::uint16_t>(offset, 0x2233) == CodecStatus::kOverflow);
            CHECK(writer.template WriteScalar<std::uint32_t>(offset, 0x44556677U) ==
                  CodecStatus::kOverflow);
            CHECK(writer.template WriteScalar<std::uint64_t>(offset, 0x8899AABBCCDDEEFFULL) ==
                  CodecStatus::kOverflow);
            CHECK(writer.template WriteScalar<float>(offset, 1.0F) == CodecStatus::kOverflow);
            CHECK(writer.template WriteScalar<double>(offset, 1.0) == CodecStatus::kOverflow);
        }
        const std::array<std::byte, 4> src{};
        for (const std::size_t offset : extreme_offsets) {
            CHECK(writer.WriteBytes(offset, src) == CodecStatus::kOverflow);
        }
        // Partial overwrite attempts must not write any byte.
        CHECK(writer.WriteBytes(14, src) == CodecStatus::kOverflow);
        CHECK(writer.template WriteScalar<std::uint16_t>(15, 0x1234) == CodecStatus::kOverflow);
        CHECK(writer.template WriteScalar<std::uint32_t>(13, 0x12345678U) == CodecStatus::kOverflow);
        CHECK(writer.template WriteScalar<std::uint64_t>(9, 0x123456789ULL) == CodecStatus::kOverflow);
        CHECK(writer.template WriteScalar<std::uint8_t>(16, 0x5A) == CodecStatus::kOverflow);
        CheckSentinelRange(buffer.data(), 0, buffer.size());

        // Exact-boundary writes succeed and touch only their own bytes.
        CHECK(writer.template WriteScalar<std::uint16_t>(14, 0x1234) == CodecStatus::kOk);
        CheckSentinelRange(buffer.data(), 0, 14);
        CHECK(writer.WriteBytes(8, std::span<const std::byte>{buffer.data(), 8}) ==
              CodecStatus::kOk);
    }

    // Reader: extreme offsets must never wrap and must not modify *out.
    {
        std::array<std::byte, kSize> buffer{};
        buffer.fill(kGarbage);
        FixedBlockReader<Order> reader{buffer};
        CHECK(reader.BlockLength() == kSize);
        CHECK(reader.ActingVersion() == 0);
        std::uint8_t u8 = 0x5A;
        std::uint16_t u16 = 0x5A5A;
        std::uint32_t u32 = 0x5A5A5A5AU;
        std::uint64_t u64 = 0x5A5A5A5A5A5A5A5AULL;
        float f = 5.5F;
        double d = 5.5;
        for (const std::size_t offset : extreme_offsets) {
            CHECK(reader.template ReadScalar<std::uint8_t>(offset, &u8) == CodecStatus::kTruncated);
            CHECK(u8 == 0x5A);
            CHECK(reader.template ReadScalar<std::uint16_t>(offset, &u16) == CodecStatus::kTruncated);
            CHECK(u16 == 0x5A5A);
            CHECK(reader.template ReadScalar<std::uint32_t>(offset, &u32) == CodecStatus::kTruncated);
            CHECK(u32 == 0x5A5A5A5AU);
            CHECK(reader.template ReadScalar<std::uint64_t>(offset, &u64) == CodecStatus::kTruncated);
            CHECK(u64 == 0x5A5A5A5A5A5A5A5AULL);
            CHECK(reader.template ReadScalar<float>(offset, &f) == CodecStatus::kTruncated);
            CHECK(f == 5.5F);
            CHECK(reader.template ReadScalar<double>(offset, &d) == CodecStatus::kTruncated);
            CHECK(d == 5.5);
        }
        std::span<const std::byte> bytes_out = std::span<const std::byte>{buffer}.first(1);
        for (const std::size_t offset : extreme_offsets) {
            CHECK(reader.ReadBytes(offset, 1, &bytes_out) == CodecStatus::kTruncated);
            CHECK(bytes_out.size() == 1);
        }
        // Partial overlap must fail without touching *out.
        CHECK(reader.template ReadScalar<std::uint32_t>(13, &u32) == CodecStatus::kTruncated);
        CHECK(u32 == 0x5A5A5A5AU);
        CHECK(reader.ReadBytes(10, 7, &bytes_out) == CodecStatus::kTruncated);
        CHECK(reader.ReadBytes(0, kSizeMax, &bytes_out) == CodecStatus::kTruncated);
        CHECK(bytes_out.size() == 1);
        CHECK(reader.template ReadScalar<std::uint8_t>(16, &u8) == CodecStatus::kTruncated);
        CHECK(u8 == 0x5A);
        CHECK(reader.ReadBytes(16, 0, &bytes_out) == CodecStatus::kOk);
        CHECK(bytes_out.empty());
        CHECK(reader.ReadBytes(0, 0, &bytes_out) == CodecStatus::kOk);
        CHECK(bytes_out.empty());
        CHECK(reader.ReadBytes(0, 1, nullptr) == CodecStatus::kInvalidLength);
        CHECK(reader.template ReadScalar<std::uint32_t>(0, 0, 0U, static_cast<std::uint32_t*>(nullptr)) ==
              CodecStatus::kInvalidLength);
        CHECK(reader.template ReadScalar<std::uint8_t>(15, &u8) == CodecStatus::kOk);
        CHECK(u8 == 0xCC);
        CHECK(reader.template ReadScalar<std::uint16_t>(14, &u16) == CodecStatus::kOk);
        CHECK(u16 == 0xCCCC);
    }
}

template <Endianness Order>
void CheckEnterBlockBounds() {
    std::array<std::byte, 8> buffer{};
    buffer.fill(kSentinel);

    DecoderCursor<Order> dec{buffer};
    CHECK(dec.EnterBlock(9, 0) == CodecStatus::kTruncated);
    CHECK(!dec.IsInBlock());
    CHECK(dec.EnterBlock(kSizeMax, 0) == CodecStatus::kTruncated);
    CHECK(!dec.IsInBlock());
    CHECK(dec.EnterBlock(kSizeMax - 7, 0) == CodecStatus::kTruncated);
    CHECK(!dec.IsInBlock());
    CHECK(dec.Position() == 0);
    CHECK(dec.EnterBlock(8, 0) == CodecStatus::kOk);
    CHECK(dec.IsInBlock());
    CHECK(dec.FinishBlock() == CodecStatus::kOk);
    CHECK(dec.Position() == 8);

    EncoderCursor<Order> enc{buffer};
    CHECK(enc.EnterBlock(9, false) == CodecStatus::kOverflow);
    CHECK(!enc.IsInBlock());
    CHECK(enc.Position() == 0);
    CHECK(enc.EnterBlock(kSizeMax, false) == CodecStatus::kOverflow);
    CHECK(enc.EnterBlock(kSizeMax - 1, false) == CodecStatus::kOverflow);
    CHECK(enc.EnterBlock(kSizeMax - 7, false) == CodecStatus::kOverflow);
    CHECK(!enc.IsInBlock());
    CHECK(enc.EnterBlock(8, false) == CodecStatus::kOk);
    CHECK(enc.IsInBlock());
    CHECK(enc.FinishBlock() == CodecStatus::kOk);
    CHECK(enc.Position() == 8);
    CheckSentinelRange(buffer.data(), 0, buffer.size());

    // Header encode overflow must not mark anything written.
    std::array<std::byte, 4> small{};
    small.fill(kSentinel);
    EncoderCursor<Order> small_enc{small};
    const MessageHeader header{};
    CHECK(small_enc.WriteHeader(header) == CodecStatus::kOverflow);
    CHECK(small_enc.Written() == 0);
    CheckSentinelRange(small.data(), 0, small.size());

    // Header decode truncation must not advance position.
    DecoderCursor<Order> small_dec{std::span<const std::byte>{small.data(), 4}};
    MessageHeader decoded{};
    CHECK(small_dec.ReadHeader(&decoded) == CodecStatus::kTruncated);
    CHECK(small_dec.Position() == 0);
    CHECK(small_dec.ReadHeader(nullptr) == CodecStatus::kInvalidLength);
    CHECK(small_dec.Position() == 0);
}

template <Endianness Order>
void CheckFinishBlockStrictAdvance() {
    // Decoder: unread tail inside block is skipped exactly.
    {
        std::array<std::byte, 32> buffer{};
        buffer.fill(kGarbage);
        DecoderCursor<Order> dec{buffer};
        CHECK(dec.EnterBlock(10, 1) == CodecStatus::kOk);
        std::uint16_t u16 = 0;
        CHECK(dec.template ReadScalar<std::uint16_t>(0, &u16) == CodecStatus::kOk);
        CHECK(u16 == 0xCCCC);
        CHECK(dec.FinishBlock() == CodecStatus::kOk);
        CHECK(dec.Position() == 10);
        CHECK(dec.Remaining() == 22);
        CHECK(dec.EnterBlock(5, 1) == CodecStatus::kOk);
        CHECK(dec.Position() == 10);
        CHECK(dec.FinishBlock() == CodecStatus::kOk);
        CHECK(dec.Position() == 15);
        CHECK(dec.Remaining() == 17);
        CHECK(dec.RemainingSpan().size() == 17);
    }

    // Encoder: zero_fill clears only block bytes; FinishBlock advances strictly.
    {
        std::array<std::byte, 32> buffer{};
        buffer.fill(kSentinel);
        EncoderCursor<Order> enc{buffer};
        constexpr MessageHeader kHeader{
            .block_length = 12,
            .template_id = 7,
            .schema_id = 9,
            .version = 1,
        };
        CHECK(enc.WriteHeader(kHeader) == CodecStatus::kOk);
        CHECK(enc.EnterBlock(12, true) == CodecStatus::kOk);
        for (std::size_t i = MessageHeader::kEncodedBytes;
             i < MessageHeader::kEncodedBytes + 12; ++i) {
            CHECK(buffer[i] == std::byte{0});
        }
        CheckSentinelRange(buffer.data(), MessageHeader::kEncodedBytes + 12, buffer.size());
        CHECK(enc.FinishBlock() == CodecStatus::kOk);
        CHECK(enc.Position() == MessageHeader::kEncodedBytes + 12);
        CheckSentinelRange(buffer.data(), MessageHeader::kEncodedBytes + 12, buffer.size());

        // Partial write followed by FinishBlock leaves untouched bytes intact.
        CHECK(enc.EnterBlock(6, false) == CodecStatus::kOk);
        CHECK(enc.template WriteScalar<std::uint16_t>(2, 0xBEEF) == CodecStatus::kOk);
        CHECK(enc.FinishBlock() == CodecStatus::kOk);
        CHECK(enc.Position() == 26);
        CHECK(enc.Written() == 26);
        CheckSentinelRange(buffer.data(), 20, 22);
        if constexpr (Order == Endianness::kLittle) {
            CHECK(buffer[22] == std::byte{0xEF});
            CHECK(buffer[23] == std::byte{0xBE});
        } else {
            CHECK(buffer[22] == std::byte{0xBE});
            CHECK(buffer[23] == std::byte{0xEF});
        }
        CheckSentinelRange(buffer.data(), 24, 32);

        // Decode back to confirm cursor alignment after partial block.
        DecoderCursor<Order> dec{std::span<const std::byte>{buffer.data(), 26}};
        MessageHeader decoded{};
        CHECK(dec.ReadHeader(&decoded) == CodecStatus::kOk);
        CHECK(decoded.block_length == 12);
        CHECK(dec.EnterBlock(12, 1) == CodecStatus::kOk);
        CHECK(dec.FinishBlock() == CodecStatus::kOk);
        CHECK(dec.Position() == 20);
        CHECK(dec.EnterBlock(6, 1) == CodecStatus::kOk);
        std::uint16_t value = 0;
        CHECK(dec.template ReadScalar<std::uint16_t>(2, &value) == CodecStatus::kOk);
        CHECK(value == 0xBEEF);
        CHECK(dec.FinishBlock() == CodecStatus::kOk);
        CHECK(dec.Position() == 26);
        CHECK(dec.Remaining() == 0);
    }
}

template <Endianness Order>
void CheckVersionEvolution() {
    // Old v1 message: bytes at offset 4..7 are non-zero garbage padding.
    std::array<std::byte, 8> buffer{};
    buffer.fill(kGarbage);
    FixedBlockReader<Order> v1{buffer, 1};
    CHECK(v1.ActingVersion() == 1);

    // acting_version < since_version: default returned even with garbage present.
    std::uint32_t out32 = 0xBEEF1234U;
    CHECK(v1.template ReadScalar<std::uint32_t>(4, 2, 0xDEADBEEFU, &out32) == CodecStatus::kOk);
    CHECK(out32 == 0xDEADBEEFU);

    // Version check precedes bounds check, even at extreme offsets.
    out32 = 0xBEEF1234U;
    CHECK(v1.template ReadScalar<std::uint32_t>(kSizeMax, 2, 0x13572468U, &out32) == CodecStatus::kOk);
    CHECK(out32 == 0x13572468U);
    std::uint16_t out16 = 0xBEEF;
    CHECK(v1.template ReadScalar<std::uint16_t>(8, 2, std::uint16_t{0x4242}, &out16) == CodecStatus::kOk);
    CHECK(out16 == 0x4242);

    // Null out still maps to kInvalidLength even when version < since_version.
    CHECK(v1.template ReadScalar<std::uint16_t>(0, 2, std::uint16_t{0},
                                       static_cast<std::uint16_t*>(nullptr)) ==
          CodecStatus::kInvalidLength);

    // acting_version >= since_version: field exists, so missing bytes are truncated.
    FixedBlockReader<Order> v2{buffer, 2};
    out32 = 0xBEEF1234U;
    CHECK(v2.template ReadScalar<std::uint32_t>(5, 2, 0U, &out32) == CodecStatus::kTruncated);
    CHECK(out32 == 0xBEEF1234U);
    CHECK(v2.template ReadScalar<std::uint32_t>(4, 2, 0U, &out32) == CodecStatus::kOk);
    CHECK(out32 == 0xCCCCCCCCU);
    std::uint8_t out8 = 0x77;
    CHECK(v2.template ReadScalar<std::uint8_t>(8, 1, std::uint8_t{0}, &out8) == CodecStatus::kTruncated);
    CHECK(out8 == 0x77);
    CHECK(v2.template ReadScalar<std::uint32_t>(6, 1, 0U, &out32) == CodecStatus::kTruncated);

    // Same semantics through DecoderCursor.
    DecoderCursor<Order> dec{std::span<const std::byte>{buffer.data(), 8}};
    CHECK(dec.EnterBlock(8, 1) == CodecStatus::kOk);
    out32 = 0;
    CHECK(dec.template ReadScalar<std::uint32_t>(4, 2, 0xCAFEBABEU, &out32) == CodecStatus::kOk);
    CHECK(out32 == 0xCAFEBABEU);
    CHECK(dec.CurrentBlock().template ReadScalar<std::uint16_t>(6, 2, std::uint16_t{0x5151}, &out16) ==
          CodecStatus::kOk);
    CHECK(out16 == 0x5151);
    CHECK(dec.template ReadScalar<std::uint32_t>(5, 1, 0U, &out32) == CodecStatus::kTruncated);
    CHECK(out32 == 0xCAFEBABEU);
    CHECK(dec.FinishBlock() == CodecStatus::kOk);
    CHECK(dec.Position() == 8);
}

template <Endianness Order>
void CheckOutOfBlockErrors() {
    std::array<std::byte, 16> buffer{};
    buffer.fill(kSentinel);

    DecoderCursor<Order> dec{buffer};
    std::uint16_t u16 = 0x1234;
    CHECK(dec.template ReadScalar<std::uint16_t>(0, 0, std::uint16_t{0}, &u16) ==
          CodecStatus::kInvalidLength);
    CHECK(dec.template ReadScalar<std::uint16_t>(0, &u16) == CodecStatus::kInvalidLength);
    CHECK(u16 == 0x1234);
    std::span<const std::byte> bytes_out;
    CHECK(dec.ReadBytes(0, 4, &bytes_out) == CodecStatus::kInvalidLength);
    CHECK(bytes_out.empty());
    CHECK(dec.FinishBlock() == CodecStatus::kInvalidLength);
    CHECK(dec.ReadHeader(nullptr) == CodecStatus::kInvalidLength);
    CHECK(dec.Position() == 0);

    EncoderCursor<Order> enc{buffer};
    CHECK(enc.template WriteScalar<std::uint16_t>(0, 0x1234) == CodecStatus::kInvalidLength);
    const std::array<std::byte, 2> src{std::byte{1}, std::byte{2}};
    CHECK(enc.WriteBytes(0, src) == CodecStatus::kInvalidLength);
    CHECK(enc.FinishBlock() == CodecStatus::kInvalidLength);
    CHECK(enc.Position() == 0);
    CheckSentinelRange(buffer.data(), 0, buffer.size());

    // Nested EnterBlock rejected for both cursors.
    CHECK(enc.EnterBlock(8) == CodecStatus::kOk);
    CHECK(enc.EnterBlock(4) == CodecStatus::kInvalidLength);
    CHECK(enc.IsInBlock());
    CHECK(enc.FinishBlock() == CodecStatus::kOk);
    CHECK(enc.Position() == 8);

    CHECK(dec.EnterBlock(8, 0) == CodecStatus::kOk);
    CHECK(dec.EnterBlock(4, 0) == CodecStatus::kInvalidLength);
    CHECK(dec.IsInBlock());
    CHECK(dec.FinishBlock() == CodecStatus::kOk);
    CHECK(dec.Position() == 8);
}

template <Endianness Order>
void CheckSkipAndAdvance() {
    std::array<std::byte, 16> buffer{};
    buffer.fill(kSentinel);
    DecoderCursor<Order> dec{buffer};

    CHECK(dec.SkipBytes(5) == CodecStatus::kOk);
    CHECK(dec.Position() == 5);
    CHECK(dec.Remaining() == 11);
    CHECK(dec.SkipBytes(12) == CodecStatus::kTruncated);
    CHECK(dec.Position() == 5);
    CHECK(dec.SkipBytes(kSizeMax) == CodecStatus::kTruncated);
    CHECK(dec.Position() == 5);
    CHECK(dec.SkipBytes(kSizeMax - 7) == CodecStatus::kTruncated);
    CHECK(dec.Position() == 5);
    CHECK(dec.Advance(11) == CodecStatus::kOk);
    CHECK(dec.Position() == 16);
    CHECK(dec.Remaining() == 0);
    CHECK(dec.Advance(1) == CodecStatus::kTruncated);
    CHECK(dec.Advance(0) == CodecStatus::kOk);
    CHECK(dec.Position() == 16);
}

template <Endianness Order>
void CheckUnalignedFixedBlock(std::size_t offset) {
    std::array<std::byte, 48> buffer{};
    buffer.fill(kSentinel);
    const std::span<std::byte> block{buffer.data() + offset, 21};
    FixedBlockWriter<Order> writer{block};
    CHECK(writer.template WriteScalar<std::uint16_t>(0, 0x1234) == CodecStatus::kOk);
    CHECK(writer.template WriteScalar<std::uint32_t>(2, 0xA1B2C3D4U) == CodecStatus::kOk);
    CHECK(writer.template WriteScalar<std::uint64_t>(6, 0x0102030405060708ULL) == CodecStatus::kOk);
    CHECK(writer.template WriteScalar<float>(14, 1.5F) == CodecStatus::kOk);
    CHECK(writer.template WriteScalar<std::uint8_t>(18, 0x9A) == CodecStatus::kOk);
    CheckSentinelRange(buffer.data(), 0, offset);
    CheckSentinelRange(buffer.data(), offset + 21, buffer.size());

    FixedBlockReader<Order> reader{std::span<const std::byte>{buffer.data() + offset, 21}, 0};
    std::uint16_t u16 = 0;
    std::uint32_t u32 = 0;
    std::uint64_t u64 = 0;
    float f = 0.0F;
    std::uint8_t u8 = 0;
    CHECK(reader.template ReadScalar<std::uint16_t>(0, &u16) == CodecStatus::kOk);
    CHECK(reader.template ReadScalar<std::uint32_t>(2, &u32) == CodecStatus::kOk);
    CHECK(reader.template ReadScalar<std::uint64_t>(6, &u64) == CodecStatus::kOk);
    CHECK(reader.template ReadScalar<float>(14, &f) == CodecStatus::kOk);
    CHECK(reader.template ReadScalar<std::uint8_t>(18, &u8) == CodecStatus::kOk);
    CHECK(u16 == 0x1234);
    CHECK(u32 == 0xA1B2C3D4U);
    CHECK(u64 == 0x0102030405060708ULL);
    CHECK(f == 1.5F);
    CHECK(u8 == 0x9A);
}

}  // namespace

int main() {
    for (const std::size_t offset : {std::size_t{0}, std::size_t{1}, std::size_t{3},
                                     std::size_t{7}}) {
        CheckRoundTrip<Endianness::kLittle>(offset);
        CheckRoundTrip<Endianness::kBig>(offset);
        CheckUnalignedFixedBlock<Endianness::kLittle>(offset);
        CheckUnalignedFixedBlock<Endianness::kBig>(offset);
    }
    CheckByteLayout<Endianness::kLittle>();
    CheckByteLayout<Endianness::kBig>();
    CheckExtremeOffsets<Endianness::kLittle>();
    CheckExtremeOffsets<Endianness::kBig>();
    CheckEnterBlockBounds<Endianness::kLittle>();
    CheckEnterBlockBounds<Endianness::kBig>();
    CheckFinishBlockStrictAdvance<Endianness::kLittle>();
    CheckFinishBlockStrictAdvance<Endianness::kBig>();
    CheckVersionEvolution<Endianness::kLittle>();
    CheckVersionEvolution<Endianness::kBig>();
    CheckOutOfBlockErrors<Endianness::kLittle>();
    CheckOutOfBlockErrors<Endianness::kBig>();
    CheckSkipAndAdvance<Endianness::kLittle>();
    CheckSkipAndAdvance<Endianness::kBig>();

    if (g_failures != 0) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("fixed_block_test: all checks passed\n");
    return 0;
}
