#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <span>
#include <vector>

#include <te/sbe/envelope.h>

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
using te::sbe::Endianness;
using te::sbe::EnvelopeCodec;
using te::sbe::EnvelopeFrame;
using te::sbe::EnvelopeHeader;

constexpr std::uint8_t kHasCrc = te::sbe::kEnvelopeFlagHasCrc32c;
constexpr std::uint8_t kNoCrc = 0U;

unsigned ByteValue(std::byte value) {
    return std::to_integer<unsigned>(value);
}

std::vector<std::byte> MakePattern(std::size_t size, std::uint32_t seed) {
    std::vector<std::byte> data(size);
    std::uint32_t state = seed == 0U ? 0x9E3779B9U : seed;
    for (std::size_t i = 0; i < size; ++i) {
        state ^= state << 13U;
        state ^= state >> 17U;
        state ^= state << 5U;
        data[i] = static_cast<std::byte>(state & 0xFFU);
    }
    return data;
}

std::vector<std::byte> EncodeFrameOrDie(std::span<const std::byte> payload,
                                        std::uint64_t sequence, std::uint8_t flags,
                                        std::size_t max_payload_bytes =
                                            te::sbe::kDefaultMaxEnvelopePayloadBytes) {
    std::vector<std::byte> frame(payload.size() + EnvelopeHeader::kEncodedBytes);
    std::size_t written = 0;
    const CodecStatus status =
        EnvelopeCodec::Encode(frame, payload, sequence, flags, max_payload_bytes, &written);
    CHECK(status == CodecStatus::kOk);
    CHECK(written == frame.size());
    return frame;
}

std::uint32_t ReferenceCrc32c(std::span<const std::byte> header,
                              std::span<const std::byte> payload) {
    std::array<std::byte, EnvelopeHeader::kEncodedBytes> header_copy{};
    std::memcpy(header_copy.data(), header.data(), header_copy.size());
    std::memset(header_copy.data() + EnvelopeHeader::kCrc32cOffset, 0, sizeof(std::uint32_t));
    std::uint32_t state = te::sbe::Crc32cInit();
    state = te::sbe::Crc32cUpdate(state, header_copy.data(), header_copy.size());
    if (!payload.empty()) {
        state = te::sbe::Crc32cUpdate(state, payload.data(), payload.size());
    }
    return te::sbe::Crc32cFinalize(state);
}

void TestCompileTimeContract() {
    static_assert(EnvelopeHeader::kEncodedBytes == 24);
    static_assert(EnvelopeCodec::kEncodedBytes == 24);
    static_assert(EnvelopeCodec::kMagic == 0x5342U);
    static_assert(EnvelopeCodec::kVersion == 1U);
    static_assert(EnvelopeCodec::kFlagHasCrc32c == 0x01U);
    static_assert(te::sbe::kDefaultMaxEnvelopePayloadBytes == 16U * 1024U * 1024U);
    static_assert(EnvelopeHeader::kMagicOffset == 0);
    static_assert(EnvelopeHeader::kVersionOffset == 2);
    static_assert(EnvelopeHeader::kFlagsOffset == 3);
    static_assert(EnvelopeHeader::kPayloadSizeOffset == 4);
    static_assert(EnvelopeHeader::kSequenceOffset == 8);
    static_assert(EnvelopeHeader::kCrc32cOffset == 16);
    static_assert(EnvelopeHeader::kReservedOffset == 20);
    static_assert(noexcept(EnvelopeCodec::Encode(std::span<std::byte>{},
                                                 std::span<const std::byte>{}, 0U)));
    static_assert(
        noexcept(EnvelopeCodec::DecodeHeader(std::span<const std::byte>{}, nullptr)));
    static_assert(
        noexcept(EnvelopeCodec::DecodeFrame(std::span<const std::byte>{}, nullptr)));
}

void TestWireLayout() {
    const std::vector<std::byte> payload{std::byte{0x11}, std::byte{0x22},
                                         std::byte{0x33}};
    std::array<std::byte, EnvelopeHeader::kEncodedBytes + 3> buffer{};
    buffer.fill(std::byte{0xEE});
    std::size_t written = 0;
    const CodecStatus status =
        EnvelopeCodec::Encode(buffer, payload, 0x0102030405060708ULL, kHasCrc, 16U * 1024U * 1024U,
                              &written);
    CHECK(status == CodecStatus::kOk);
    CHECK(written == buffer.size());

    // offset 0, len 2: magic 0x5342 little-endian.
    CHECK(ByteValue(buffer[0]) == 0x42U);
    CHECK(ByteValue(buffer[1]) == 0x53U);
    // offset 2, len 1: version 1.
    CHECK(ByteValue(buffer[2]) == 0x01U);
    // offset 3, len 1: flags.
    CHECK(ByteValue(buffer[3]) == 0x01U);
    // offset 4, len 4: payload_size little-endian 3.
    CHECK(ByteValue(buffer[4]) == 0x03U);
    CHECK(ByteValue(buffer[5]) == 0x00U);
    CHECK(ByteValue(buffer[6]) == 0x00U);
    CHECK(ByteValue(buffer[7]) == 0x00U);
    // offset 8, len 8: sequence little-endian.
    constexpr std::array<std::uint8_t, 8> kExpectedSequenceBytes{
        0x08U, 0x07U, 0x06U, 0x05U, 0x04U, 0x03U, 0x02U, 0x01U};
    for (std::size_t i = 0; i < kExpectedSequenceBytes.size(); ++i) {
        CHECK(ByteValue(buffer[8 + i]) == kExpectedSequenceBytes[i]);
    }
    // offset 16, len 4: crc32c over header(24B, crc field zeroed) || payload.
    const std::uint32_t expected_crc = ReferenceCrc32c(
        std::span<const std::byte>{buffer.data(), EnvelopeHeader::kEncodedBytes},
        std::span<const std::byte>{payload});
    const std::uint32_t stored_crc =
        te::sbe::LoadUnaligned<std::uint32_t, Endianness::kLittle>(
            buffer.data() + EnvelopeHeader::kCrc32cOffset);
    CHECK(stored_crc == expected_crc);
    CHECK(stored_crc != 0U);
    // Stored little-endian bytes match expected value.
    CHECK(ByteValue(buffer[16]) == static_cast<unsigned>(expected_crc & 0xFFU));
    CHECK(ByteValue(buffer[17]) == static_cast<unsigned>((expected_crc >> 8U) & 0xFFU));
    CHECK(ByteValue(buffer[18]) == static_cast<unsigned>((expected_crc >> 16U) & 0xFFU));
    CHECK(ByteValue(buffer[19]) == static_cast<unsigned>((expected_crc >> 24U) & 0xFFU));
    // offset 20, len 4: reserved = 0.
    for (std::size_t i = 20; i < 24; ++i) {
        CHECK(ByteValue(buffer[i]) == 0U);
    }
    // payload at 24.
    CHECK(ByteValue(buffer[24]) == 0x11U);
    CHECK(ByteValue(buffer[25]) == 0x22U);
    CHECK(ByteValue(buffer[26]) == 0x33U);

    EnvelopeHeader header{};
    CHECK(EnvelopeCodec::DecodeHeader(buffer, &header) == CodecStatus::kOk);
    CHECK(header.magic == 0x5342U);
    CHECK(header.version == 1U);
    CHECK(header.flags == kHasCrc);
    CHECK(header.payload_size == 3U);
    CHECK(header.sequence == 0x0102030405060708ULL);
    CHECK(header.crc32c == expected_crc);
    CHECK(header.reserved == 0U);
}

void TestRoundTripEmptyPayload() {
    for (const std::uint8_t flags : {kHasCrc, kNoCrc}) {
        const std::span<const std::byte> empty{};
        std::array<std::byte, 40> out{};
        out.fill(std::byte{0xAB});
        std::size_t written = 999;
        const CodecStatus status =
            EnvelopeCodec::Encode(out, empty, 7U, flags,
                                  te::sbe::kDefaultMaxEnvelopePayloadBytes, &written);
        CHECK(status == CodecStatus::kOk);
        CHECK(written == EnvelopeHeader::kEncodedBytes);

        const std::span<const std::byte> frame_out{out.data(), written};
        EnvelopeFrame frame{};
        CHECK(EnvelopeCodec::DecodeFrame(frame_out, &frame) == CodecStatus::kOk);
        CHECK(frame.header.magic == 0x5342U);
        CHECK(frame.header.version == 1U);
        CHECK(frame.header.flags == flags);
        CHECK(frame.header.payload_size == 0U);
        CHECK(frame.header.sequence == 7U);
        CHECK(frame.header.reserved == 0U);
        CHECK(frame.payload.empty());
        CHECK(frame.consumed_bytes == EnvelopeHeader::kEncodedBytes);
        CHECK(frame.payload.data() == out.data() + EnvelopeHeader::kEncodedBytes);
        if ((flags & kHasCrc) != 0U) {
            CHECK(frame.header.crc32c ==
                  ReferenceCrc32c(std::span<const std::byte>{out.data(),
                                                             EnvelopeHeader::kEncodedBytes},
                                  empty));
        } else {
            CHECK(frame.header.crc32c == 0U);
        }
        // Bytes after the frame are untouched.
        for (std::size_t i = written; i < out.size(); ++i) {
            CHECK(ByteValue(out[i]) == 0xABU);
        }
    }
}

void TestRoundTripPayloads() {
    for (const std::uint8_t flags : {kHasCrc, kNoCrc}) {
        for (const std::size_t payload_size : {std::size_t{1}, std::size_t{2},
                                               std::size_t{33}, std::size_t{257}}) {
            const std::vector<std::byte> payload = MakePattern(payload_size, 0x1234U);
            const std::uint64_t sequence = 0xDEADBEEFCAFEF00DULL;
            std::vector<std::byte> frame_bytes =
                EncodeFrameOrDie(payload, sequence, flags);

            EnvelopeFrame frame{};
            const CodecStatus status = EnvelopeCodec::DecodeFrame(frame_bytes, &frame);
            CHECK(status == CodecStatus::kOk);
            CHECK(frame.header.payload_size == payload_size);
            CHECK(frame.header.sequence == sequence);
            CHECK(frame.header.flags == flags);
            CHECK(frame.consumed_bytes == frame_bytes.size());
            CHECK(frame.payload.size() == payload_size);
            CHECK(frame.payload.data() == frame_bytes.data() + EnvelopeHeader::kEncodedBytes);
            CHECK(std::memcmp(frame.payload.data(), payload.data(), payload_size) == 0);
            if ((flags & kHasCrc) != 0U) {
                const std::uint32_t expected_crc = ReferenceCrc32c(
                    std::span<const std::byte>{frame_bytes.data(),
                                               EnvelopeHeader::kEncodedBytes},
                    payload);
                CHECK(frame.header.crc32c == expected_crc);
            } else {
                CHECK(frame.header.crc32c == 0U);
            }
        }
    }
}

void TestByteByByteFeeding() {
    const std::vector<std::byte> payload = MakePattern(37, 0x7777U);
    const std::vector<std::byte> frame_bytes = EncodeFrameOrDie(payload, 42U, kHasCrc);
    CHECK(frame_bytes.size() == 24 + 37);

    for (std::size_t prefix = 0; prefix < frame_bytes.size(); ++prefix) {
        const std::span<const std::byte> partial{frame_bytes.data(), prefix};
        EnvelopeFrame frame{};
        CHECK(EnvelopeCodec::DecodeFrame(partial, &frame) == CodecStatus::kNeedMoreData);
        EnvelopeHeader header{};
        if (prefix < EnvelopeHeader::kEncodedBytes) {
            CHECK(EnvelopeCodec::DecodeHeader(partial, &header) ==
                  CodecStatus::kNeedMoreData);
        } else {
            CHECK(EnvelopeCodec::DecodeHeader(partial, &header) == CodecStatus::kOk);
            CHECK(header.payload_size == payload.size());
        }
    }

    EnvelopeFrame frame{};
    CHECK(EnvelopeCodec::DecodeFrame(frame_bytes, &frame) == CodecStatus::kOk);
    CHECK(frame.consumed_bytes == frame_bytes.size());
    CHECK(frame.payload.size() == payload.size());
    CHECK(std::memcmp(frame.payload.data(), payload.data(), payload.size()) == 0);
}

void TestStickyMultiFrame() {
    const std::vector<std::byte> payload1{};
    const std::vector<std::byte> payload2 = MakePattern(5, 0x2222U);
    const std::vector<std::byte> payload3 = MakePattern(100, 0x3333U);

    const std::vector<std::byte> frame1 = EncodeFrameOrDie(payload1, 1U, kHasCrc);
    const std::vector<std::byte> frame2 = EncodeFrameOrDie(payload2, 2U, kNoCrc);
    const std::vector<std::byte> frame3 = EncodeFrameOrDie(payload3, 3U, kHasCrc);

    std::vector<std::byte> combined;
    combined.insert(combined.end(), frame1.begin(), frame1.end());
    combined.insert(combined.end(), frame2.begin(), frame2.end());
    combined.insert(combined.end(), frame3.begin(), frame3.end());

    std::size_t offset = 0;
    auto decode_next = [&](std::uint64_t expected_sequence,
                           std::span<const std::byte> expected_payload) {
        EnvelopeFrame frame{};
        const std::span<const std::byte> remaining{combined.data() + offset,
                                                   combined.size() - offset};
        CHECK(EnvelopeCodec::DecodeFrame(remaining, &frame) == CodecStatus::kOk);
        CHECK(frame.header.sequence == expected_sequence);
        CHECK(frame.payload.size() == expected_payload.size());
        if (!expected_payload.empty()) {
            CHECK(std::memcmp(frame.payload.data(), expected_payload.data(),
                              expected_payload.size()) == 0);
        }
        CHECK(frame.consumed_bytes == EnvelopeHeader::kEncodedBytes +
                                          expected_payload.size());
        offset += frame.consumed_bytes;
    };

    decode_next(1U, payload1);
    decode_next(2U, payload2);
    decode_next(3U, payload3);
    CHECK(offset == combined.size());

    // Trailing partial bytes (header only) must report kNeedMoreData.
    const std::vector<std::byte> frame4 = EncodeFrameOrDie(MakePattern(12, 0x4444U), 4U, kHasCrc);
    const std::span<const std::byte> header_prefix{frame4.data(), 10};
    EnvelopeFrame partial{};
    CHECK(EnvelopeCodec::DecodeFrame(header_prefix, &partial) == CodecStatus::kNeedMoreData);

    // Full header plus partial payload still needs more data.
    const std::span<const std::byte> body_prefix{frame4.data(), 24 + 5};
    CHECK(EnvelopeCodec::DecodeFrame(body_prefix, &partial) ==
          CodecStatus::kNeedMoreData);
}

void TestOverLimitRejected() {
    // Encode: custom small max_payload_bytes.
    {
        const std::vector<std::byte> payload = MakePattern(9, 0x5555U);
        std::array<std::byte, 24 + 9> out{};
        out.fill(std::byte{0x5A});
        std::size_t written = 123;
        const CodecStatus status = EnvelopeCodec::Encode(out, payload, 1U, kHasCrc, 8U, &written);
        CHECK(status == CodecStatus::kInvalidLength);
        CHECK(written == 0U);
        for (const std::byte b : out) {
            CHECK(ByteValue(b) == 0x5AU);
        }
    }
    // Encode: boundary payload == max_payload_bytes is accepted.
    {
        const std::vector<std::byte> payload = MakePattern(8, 0x5556U);
        std::array<std::byte, 24 + 8> out{};
        std::size_t written = 0;
        CHECK(EnvelopeCodec::Encode(out, payload, 1U, kHasCrc, 8U, &written) ==
              CodecStatus::kOk);
        CHECK(written == 32U);
        EnvelopeFrame frame{};
        CHECK(EnvelopeCodec::DecodeFrame(out, &frame, 8U) == CodecStatus::kOk);
        CHECK(EnvelopeCodec::DecodeFrame(out, &frame, 7U) == CodecStatus::kInvalidLength);
    }
    // Encode: default 16 MiB limit exceeded.
    {
        const std::vector<std::byte> too_big(
            te::sbe::kDefaultMaxEnvelopePayloadBytes + 1, std::byte{0x01});
        std::array<std::byte, 24> out{};
        std::size_t written = 99;
        CHECK(EnvelopeCodec::Encode(out, too_big, 1U, kHasCrc,
                                    te::sbe::kDefaultMaxEnvelopePayloadBytes, &written) ==
              CodecStatus::kInvalidLength);
        CHECK(written == 0U);
    }
    // DecodeHeader / DecodeFrame: payload_size = UINT32_MAX.
    {
        std::array<std::byte, 24> header_bytes{};
        te::sbe::StoreUnaligned<std::uint16_t, Endianness::kLittle>(
            header_bytes.data() + EnvelopeHeader::kMagicOffset, te::sbe::kEnvelopeMagic);
        te::sbe::StoreUnaligned<std::uint8_t, Endianness::kLittle>(
            header_bytes.data() + EnvelopeHeader::kVersionOffset, te::sbe::kEnvelopeVersion);
        te::sbe::StoreUnaligned<std::uint8_t, Endianness::kLittle>(
            header_bytes.data() + EnvelopeHeader::kFlagsOffset, 0U);
        te::sbe::StoreUnaligned<std::uint32_t, Endianness::kLittle>(
            header_bytes.data() + EnvelopeHeader::kPayloadSizeOffset,
            std::numeric_limits<std::uint32_t>::max());
        EnvelopeHeader header{};
        CHECK(EnvelopeCodec::DecodeHeader(header_bytes, &header) ==
              CodecStatus::kInvalidLength);
        EnvelopeFrame frame{};
        CHECK(EnvelopeCodec::DecodeFrame(header_bytes, &frame) ==
              CodecStatus::kInvalidLength);
        CHECK(EnvelopeCodec::DecodeFrame(header_bytes, &frame, 8U) ==
              CodecStatus::kInvalidLength);
    }
    // DecodeFrame: payload_size over custom max_payload_bytes on a valid frame.
    {
        const std::vector<std::byte> payload = MakePattern(9, 0x9999U);
        const std::vector<std::byte> frame_bytes = EncodeFrameOrDie(payload, 5U, kHasCrc);
        EnvelopeFrame frame{};
        CHECK(EnvelopeCodec::DecodeFrame(frame_bytes, &frame, 8U) ==
              CodecStatus::kInvalidLength);
    }
}

void TestEncodeOverflowPreservesBuffer() {
    const std::vector<std::byte> payload = MakePattern(5, 0xAAAAU);

    for (const std::size_t out_size : {std::size_t{0}, std::size_t{23},
                                       std::size_t{24}, std::size_t{28}}) {
        std::vector<std::byte> out(out_size, std::byte{0xC3});
        std::size_t written = 77;
        const CodecStatus status = EnvelopeCodec::Encode(out, payload, 9U, kHasCrc,
                                                         te::sbe::kDefaultMaxEnvelopePayloadBytes,
                                                         &written);
        CHECK(status == CodecStatus::kOverflow);
        CHECK(written == 0U);
        for (const std::byte b : out) {
            CHECK(ByteValue(b) == 0xC3U);
        }
    }

    // Exact size succeeds and writes the full frame.
    std::vector<std::byte> exact(24 + payload.size());
    std::size_t written = 0;
    CHECK(EnvelopeCodec::Encode(exact, payload, 9U, kHasCrc,
                                te::sbe::kDefaultMaxEnvelopePayloadBytes, &written) ==
          CodecStatus::kOk);
    CHECK(written == exact.size());
    EnvelopeFrame frame{};
    CHECK(EnvelopeCodec::DecodeFrame(exact, &frame) == CodecStatus::kOk);
}

void TestMagicAndVersionValidation() {
    const std::vector<std::byte> payload = MakePattern(16, 0xBBBBU);
    const std::vector<std::byte> valid = EncodeFrameOrDie(payload, 11U, kHasCrc);

    for (const std::size_t i : {std::size_t{0}, std::size_t{1}}) {
        std::vector<std::byte> bad = valid;
        bad[i] ^= std::byte{0xFF};
        EnvelopeHeader header{};
        CHECK(EnvelopeCodec::DecodeHeader(bad, &header) == CodecStatus::kInvalidMagic);
        EnvelopeFrame frame{};
        CHECK(EnvelopeCodec::DecodeFrame(bad, &frame) == CodecStatus::kInvalidMagic);
    }
    for (const std::uint8_t version : {std::uint8_t{0}, std::uint8_t{2}, std::uint8_t{0xFF}}) {
        std::vector<std::byte> bad = valid;
        bad[EnvelopeHeader::kVersionOffset] = static_cast<std::byte>(version);
        EnvelopeHeader header{};
        CHECK(EnvelopeCodec::DecodeHeader(bad, &header) == CodecStatus::kVersionMismatch);
        EnvelopeFrame frame{};
        CHECK(EnvelopeCodec::DecodeFrame(bad, &frame) == CodecStatus::kVersionMismatch);
    }
}

void TestSingleBitFlipDetected() {
    const std::vector<std::byte> payload = MakePattern(32, 0xCCCCU);
    const std::vector<std::byte> valid = EncodeFrameOrDie(payload, 0x1122334455667788ULL, kHasCrc);
    CHECK(valid.size() == 24 + 32);

    for (std::size_t i = 0; i < valid.size(); ++i) {
        for (unsigned bit = 0; bit < 8U; ++bit) {
            std::vector<std::byte> mutated = valid;
            mutated[i] ^= static_cast<std::byte>(1U << bit);
            EnvelopeFrame frame{};
            const CodecStatus status = EnvelopeCodec::DecodeFrame(mutated, &frame);
            CHECK(status != CodecStatus::kOk);
            if (i < EnvelopeHeader::kMagicOffset + 2) {
                // Magic bytes: only low-byte/high-byte flips that alter 0x5342.
                CHECK(status == CodecStatus::kInvalidMagic);
            } else if (i == EnvelopeHeader::kVersionOffset) {
                CHECK(status == CodecStatus::kVersionMismatch);
            } else if (i >= EnvelopeHeader::kSequenceOffset ||
                       i == EnvelopeHeader::kFlagsOffset ||
                       i >= EnvelopeHeader::kCrc32cOffset) {
                // Flags, sequence, crc32c, reserved and payload flips break CRC.
                CHECK(status == CodecStatus::kChecksumMismatch);
            }
        }
    }
}

void TestDecodeDoesNotMutateInput() {
    const std::vector<std::byte> payload = MakePattern(48, 0xDDDDU);
    const std::vector<std::byte> frame_bytes = EncodeFrameOrDie(payload, 77U, kHasCrc);
    std::vector<std::byte> snapshot = frame_bytes;

    const std::span<const std::byte> input{frame_bytes.data(), frame_bytes.size()};
    EnvelopeFrame frame{};
    CHECK(EnvelopeCodec::DecodeFrame(input, &frame) == CodecStatus::kOk);
    CHECK(frame_bytes.size() == snapshot.size());
    CHECK(std::memcmp(frame_bytes.data(), snapshot.data(), snapshot.size()) == 0);

    // Failed decode must also leave the input untouched.
    std::vector<std::byte> corrupted = frame_bytes;
    corrupted[EnvelopeHeader::kSequenceOffset] ^= std::byte{0x01};
    const std::vector<std::byte> corrupted_snapshot = corrupted;
    CHECK(EnvelopeCodec::DecodeFrame(corrupted, &frame) == CodecStatus::kChecksumMismatch);
    CHECK(corrupted.size() == corrupted_snapshot.size());
    CHECK(std::memcmp(corrupted.data(), corrupted_snapshot.data(),
                      corrupted_snapshot.size()) == 0);
}

void TestNullOutGuards() {
    const std::vector<std::byte> payload = MakePattern(4, 0xEEEEU);
    const std::vector<std::byte> frame_bytes = EncodeFrameOrDie(payload, 3U, kHasCrc);
    CHECK(EnvelopeCodec::DecodeHeader(frame_bytes, nullptr) == CodecStatus::kInvalidLength);
    CHECK(EnvelopeCodec::DecodeFrame(frame_bytes, nullptr) == CodecStatus::kInvalidLength);
}

void TestNullDataEmptySpan() {
    const std::span<const std::byte> null_empty{static_cast<const std::byte*>(nullptr), 0};
    std::array<std::byte, EnvelopeHeader::kEncodedBytes> out{};
    std::size_t written = 0;
    CHECK(EnvelopeCodec::Encode(out, null_empty, 21U, kHasCrc,
                                te::sbe::kDefaultMaxEnvelopePayloadBytes, &written) ==
          CodecStatus::kOk);
    CHECK(written == EnvelopeHeader::kEncodedBytes);
    EnvelopeFrame frame{};
    CHECK(EnvelopeCodec::DecodeFrame(out, &frame) == CodecStatus::kOk);
    CHECK(frame.payload.empty());
    CHECK(frame.header.payload_size == 0U);
    CHECK(frame.header.crc32c ==
          ReferenceCrc32c(std::span<const std::byte>{out.data(),
                                                     EnvelopeHeader::kEncodedBytes},
                          null_empty));
    EnvelopeHeader header{};
    CHECK(EnvelopeCodec::DecodeHeader(null_empty, &header) == CodecStatus::kNeedMoreData);
    CHECK(EnvelopeCodec::DecodeFrame(null_empty, &frame) == CodecStatus::kNeedMoreData);
}

void TestNoCrcFlagWithNonzeroCrcRejected() {
    const std::vector<std::byte> payload = MakePattern(8, 0xF00DU);
    std::vector<std::byte> frame_bytes = EncodeFrameOrDie(payload, 13U, kNoCrc);
    CHECK(frame_bytes[EnvelopeHeader::kFlagsOffset] == std::byte{0});
    CHECK(te::sbe::LoadUnaligned<std::uint32_t, Endianness::kLittle>(
              frame_bytes.data() + EnvelopeHeader::kCrc32cOffset) == 0U);

    te::sbe::StoreUnaligned<std::uint32_t, Endianness::kLittle>(
        frame_bytes.data() + EnvelopeHeader::kCrc32cOffset, 0x12345678U);
    EnvelopeFrame frame{};
    CHECK(EnvelopeCodec::DecodeFrame(frame_bytes, &frame) ==
          CodecStatus::kChecksumMismatch);
}

}  // namespace

int main() {
    TestCompileTimeContract();
    TestWireLayout();
    TestRoundTripEmptyPayload();
    TestRoundTripPayloads();
    TestByteByByteFeeding();
    TestStickyMultiFrame();
    TestOverLimitRejected();
    TestEncodeOverflowPreservesBuffer();
    TestMagicAndVersionValidation();
    TestSingleBitFlipDetected();
    TestDecodeDoesNotMutateInput();
    TestNullOutGuards();
    TestNullDataEmptySpan();
    TestNoCrcFlagWithNonzeroCrcRejected();

    if (g_failures != 0) {
        std::fprintf(stderr, "te_sbe_envelope_test: %d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("te_sbe_envelope_test: all checks passed\n");
    return 0;
}
