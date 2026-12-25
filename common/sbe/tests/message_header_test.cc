#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <span>

#include <te/sbe/message_header.h>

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
using te::sbe::MessageHeader;

constexpr std::byte kSentinel{0xA5};

void ExpectBytes(const std::byte* actual, std::initializer_list<std::uint8_t> expected) {
    std::size_t index = 0;
    for (const auto byte : expected) {
        CHECK(std::to_integer<unsigned>(actual[index]) == static_cast<unsigned>(byte));
        ++index;
    }
}

constexpr MessageHeader kSample{
    .block_length = 0x1234,
    .template_id = 0x5678,
    .schema_id = 0x9ABC,
    .version = 0xDEF0,
};

template <Endianness Order>
void CheckRoundTripAtOffset(std::size_t offset) {
    std::array<std::byte, 32> buffer{};
    buffer.fill(kSentinel);
    std::span<std::byte> out{buffer.data() + offset, MessageHeader::kEncodedBytes};
    CHECK(te::sbe::EncodeMessageHeader<Order>(kSample, out) == CodecStatus::kOk);

    for (std::size_t i = 0; i < offset; ++i) {
        CHECK(buffer[i] == kSentinel);
    }
    for (std::size_t i = offset + MessageHeader::kEncodedBytes; i < buffer.size(); ++i) {
        CHECK(buffer[i] == kSentinel);
    }

    MessageHeader decoded{};
    std::span<const std::byte> in{buffer.data() + offset, MessageHeader::kEncodedBytes};
    CHECK(te::sbe::DecodeMessageHeader<Order>(in, &decoded) == CodecStatus::kOk);
    CHECK(decoded.block_length == kSample.block_length);
    CHECK(decoded.template_id == kSample.template_id);
    CHECK(decoded.schema_id == kSample.schema_id);
    CHECK(decoded.version == kSample.version);

    ExpectBytes(buffer.data() + offset,
                Order == Endianness::kLittle
                    ? std::initializer_list<std::uint8_t>{0x34, 0x12, 0x78, 0x56,
                                                          0xBC, 0x9A, 0xF0, 0xDE}
                    : std::initializer_list<std::uint8_t>{0x12, 0x34, 0x56, 0x78,
                                                          0x9A, 0xBC, 0xDE, 0xF0});
}

void CheckExplicitLayout() {
    {
        std::array<std::byte, MessageHeader::kEncodedBytes> buffer{};
        CHECK(te::sbe::EncodeMessageHeader<Endianness::kLittle>(kSample, buffer) ==
              CodecStatus::kOk);
        ExpectBytes(buffer.data(), {0x34, 0x12, 0x78, 0x56, 0xBC, 0x9A, 0xF0, 0xDE});
    }
    {
        std::array<std::byte, MessageHeader::kEncodedBytes> buffer{};
        CHECK(te::sbe::EncodeMessageHeader<Endianness::kBig>(kSample, buffer) ==
              CodecStatus::kOk);
        ExpectBytes(buffer.data(), {0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC, 0xDE, 0xF0});
    }
    {
        std::array<std::byte, MessageHeader::kEncodedBytes> buffer{};
        CHECK(te::sbe::EncodeMessageHeader(kSample, buffer) == CodecStatus::kOk);
        ExpectBytes(buffer.data(), {0x34, 0x12, 0x78, 0x56, 0xBC, 0x9A, 0xF0, 0xDE});
        MessageHeader decoded{};
        CHECK(te::sbe::DecodeMessageHeader(buffer, &decoded) == CodecStatus::kOk);
        CHECK(decoded.block_length == 0x1234);
        CHECK(decoded.template_id == 0x5678);
        CHECK(decoded.schema_id == 0x9ABC);
        CHECK(decoded.version == 0xDEF0);
    }
}

void CheckDecodeTruncated() {
    std::array<std::byte, MessageHeader::kEncodedBytes> buffer{};
    CHECK(te::sbe::EncodeMessageHeader<Endianness::kBig>(kSample, buffer) == CodecStatus::kOk);
    for (std::size_t len = 0; len < MessageHeader::kEncodedBytes; ++len) {
        MessageHeader out{.block_length = 0xAAAA,
                          .template_id = 0xBBBB,
                          .schema_id = 0xCCCC,
                          .version = 0xDDDD};
        const MessageHeader original = out;
        std::span<const std::byte> in{buffer.data(), len};
        CHECK(te::sbe::DecodeMessageHeader<Endianness::kBig>(in, &out) ==
              CodecStatus::kTruncated);
        CHECK(out.block_length == original.block_length);
        CHECK(out.template_id == original.template_id);
        CHECK(out.schema_id == original.schema_id);
        CHECK(out.version == original.version);
    }
}

void CheckEncodeOverflow() {
    for (std::size_t len = 0; len < MessageHeader::kEncodedBytes; ++len) {
        std::array<std::byte, MessageHeader::kEncodedBytes + 4> buffer{};
        buffer.fill(kSentinel);
        std::span<std::byte> out{buffer.data(), len};
        CHECK(te::sbe::EncodeMessageHeader<Endianness::kLittle>(kSample, out) ==
              CodecStatus::kOverflow);
        CHECK(te::sbe::EncodeMessageHeader<Endianness::kBig>(kSample, out) ==
              CodecStatus::kOverflow);
        for (const std::byte byte : buffer) {
            CHECK(byte == kSentinel);
        }
    }
}

void CheckNullOut() {
    std::array<std::byte, MessageHeader::kEncodedBytes> buffer{};
    CHECK(te::sbe::EncodeMessageHeader(kSample, buffer) == CodecStatus::kOk);
    CHECK(te::sbe::DecodeMessageHeader<Endianness::kLittle>(buffer, nullptr) ==
          CodecStatus::kInvalidLength);
    CHECK(te::sbe::DecodeMessageHeader<Endianness::kBig>(buffer, nullptr) ==
          CodecStatus::kInvalidLength);
    std::span<const std::byte> empty{};
    CHECK(te::sbe::DecodeMessageHeader(empty, nullptr) == CodecStatus::kInvalidLength);
}

void CheckValidation() {
    constexpr MessageHeader header{
        .block_length = 0x0004,
        .template_id = 0x0002,
        .schema_id = 0x0001,
        .version = 0x0001,
    };

    CHECK(te::sbe::ValidateSchemaId(header, 0x0001) == CodecStatus::kOk);
    CHECK(te::sbe::ValidateSchemaId(header, 0x0002) == CodecStatus::kSchemaMismatch);

    CHECK(te::sbe::ValidateMessageHeader(header, 0x0001, 0x0002) == CodecStatus::kOk);
    CHECK(te::sbe::ValidateMessageHeader(header, 0x0002, 0x0002) ==
          CodecStatus::kSchemaMismatch);
    CHECK(te::sbe::ValidateMessageHeader(header, 0x0001, 0x0003) ==
          CodecStatus::kTemplateMismatch);
    CHECK(te::sbe::ValidateMessageHeader(header, 0x0002, 0x0003) ==
          CodecStatus::kSchemaMismatch);

    // Compile-time evaluation.
    static_assert(te::sbe::ValidateMessageHeader(header, 0x0001, 0x0002) == CodecStatus::kOk);
    static_assert(te::sbe::ValidateMessageHeader(header, 0x0002, 0x0003) ==
                  CodecStatus::kSchemaMismatch);
    static_assert(te::sbe::ValidateSchemaId(header, 0x0002) == CodecStatus::kSchemaMismatch);
}

}  // namespace

int main() {
    CheckRoundTripAtOffset<Endianness::kLittle>(0);
    CheckRoundTripAtOffset<Endianness::kLittle>(1);
    CheckRoundTripAtOffset<Endianness::kLittle>(3);
    CheckRoundTripAtOffset<Endianness::kBig>(0);
    CheckRoundTripAtOffset<Endianness::kBig>(1);
    CheckRoundTripAtOffset<Endianness::kBig>(3);
    CheckExplicitLayout();
    CheckDecodeTruncated();
    CheckEncodeOverflow();
    CheckNullOut();
    CheckValidation();

    if (g_failures != 0) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("message_header_test: all checks passed\n");
    return 0;
}
