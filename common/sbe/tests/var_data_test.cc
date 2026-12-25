#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

#include <te/sbe/repeating_group.h>
#include <te/sbe/var_data.h>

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
using te::sbe::NestedRepeatingGroupReader;
using te::sbe::RepeatingGroupWriter;
using te::sbe::StoreUnaligned;
using te::sbe::VarDataReader;
using te::sbe::VarDataReader16;
using te::sbe::VarDataReader32;
using te::sbe::VarDataWriter;
using te::sbe::VarDataWriter16;
using te::sbe::VarDataWriter32;

constexpr std::byte kSentinel{0xA5};
constexpr std::byte kGarbage{0xCC};

static_assert(VarDataReader16<>::kLengthPrefixBytes == 2);
static_assert(VarDataReader32<>::kLengthPrefixBytes == 4);
static_assert(VarDataWriter16<>::kLengthPrefixBytes == 2);
static_assert(VarDataWriter32<>::kLengthPrefixBytes == 4);
static_assert(std::is_same_v<VarDataReader<>, VarDataReader32<>>);
static_assert(std::is_same_v<VarDataWriter<>, VarDataWriter32<>>);
static_assert(std::is_same_v<VarDataReader16<Endianness::kBig>,
                             VarDataReader<std::uint16_t, Endianness::kBig>>);
static_assert(std::is_same_v<VarDataWriter16<Endianness::kBig>,
                             VarDataWriter<std::uint16_t, Endianness::kBig>>);

void CheckSentinel(const std::byte* data, std::size_t begin, std::size_t end) {
    for (std::size_t i = begin; i < end; ++i) {
        if (data[i] != kSentinel) {
            std::fprintf(stderr, "sentinel mismatch at %zu in [%zu,%zu): got 0x%02x\n",
                         i, begin, end, static_cast<unsigned>(data[i]));
            ++g_failures;
        }
    }
}

template <typename LengthType, Endianness Order>
void CheckExplicitLayout(std::size_t offset, std::span<const std::byte> payload) {
    std::array<std::byte, 64> buffer{};
    buffer.fill(kSentinel);
    const std::span<std::byte> enc_span{buffer.data() + offset,
                                        buffer.size() - offset};

    EncoderCursor<Order> enc{enc_span};
    CHECK(VarDataWriter<LengthType, Order>::Write(enc, payload) ==
          CodecStatus::kOk);
    const std::size_t prefix = sizeof(LengthType);
    CHECK(enc.Position() == prefix + payload.size());
    CHECK(enc.Written() == prefix + payload.size());
    CheckSentinel(buffer.data(), 0, offset);
    CheckSentinel(buffer.data(), offset + prefix + payload.size(), buffer.size());

    const auto len = static_cast<LengthType>(payload.size());
    for (std::size_t i = 0; i < prefix; ++i) {
        std::byte expected{};
        if constexpr (Order == Endianness::kLittle) {
            expected = static_cast<std::byte>(
                (static_cast<std::uint32_t>(len) >> (8U * i)) & 0xFFU);
        } else {
            expected = static_cast<std::byte>(
                (static_cast<std::uint32_t>(len) >> (8U * (prefix - 1 - i))) &
                0xFFU);
        }
        CHECK(buffer[offset + i] == expected);
    }
    for (std::size_t i = 0; i < payload.size(); ++i) {
        CHECK(buffer[offset + prefix + i] == payload[i]);
    }

    std::array<std::byte, 8> scratch{};
    scratch.fill(kGarbage);
    std::span<const std::byte> decoded{scratch.data(), scratch.size()};
    DecoderCursor<Order> dec{enc.WrittenSpan()};
    CHECK(VarDataReader<LengthType, Order>::Read(dec, &decoded) ==
          CodecStatus::kOk);
    CHECK(dec.Position() == prefix + payload.size());
    CHECK(dec.Remaining() == 0);
    CHECK(decoded.size() == payload.size());
    for (std::size_t i = 0; i < payload.size(); ++i) {
        CHECK(decoded[i] == payload[i]);
    }
}

template <typename LengthType, Endianness Order>
void CheckRoundTrip(std::size_t offset, std::span<const std::byte> payload) {
    std::array<std::byte, 256> buffer{};
    buffer.fill(kSentinel);
    const std::span<std::byte> enc_span{buffer.data() + offset,
                                        buffer.size() - offset};
    EncoderCursor<Order> enc{enc_span};
    CHECK(VarDataWriter<LengthType, Order>::Write(enc, payload) ==
          CodecStatus::kOk);
    CHECK(enc.Position() == sizeof(LengthType) + payload.size());
    CheckSentinel(buffer.data(), 0, offset);
    CheckSentinel(buffer.data(), offset + sizeof(LengthType) + payload.size(),
                  buffer.size());

    const std::size_t encoded_len = enc.Written();
    std::array<std::byte, 128> backing{};
    backing.fill(kGarbage);
    for (std::size_t i = 0; i < encoded_len; ++i) {
        backing[i] = buffer[offset + i];
    }
    const std::span<const std::byte> encoded{backing.data(), encoded_len};

    {
        DecoderCursor<Order> dec{encoded};
        std::span<const std::byte> decoded{};
        CHECK(VarDataReader<LengthType, Order>::Read(dec, &decoded) ==
              CodecStatus::kOk);
        CHECK(dec.Position() == encoded_len);
        CHECK(dec.Remaining() == 0);
        CHECK(decoded.size() == payload.size());
        CHECK(decoded.data() == encoded.data() + sizeof(LengthType));
        if (!payload.empty()) {
            CHECK(std::memcmp(decoded.data(), payload.data(), payload.size()) ==
                  0);
        }
    }

    {
        DecoderCursor<Order> dec{encoded};
        VarDataReader<LengthType, Order> reader{dec};
        std::span<const std::byte> decoded{};
        CHECK(reader.Read(&decoded) == CodecStatus::kOk);
        CHECK(dec.Position() == encoded_len);
        CHECK(decoded.size() == payload.size());
        if (!payload.empty()) {
            CHECK(std::memcmp(decoded.data(), payload.data(), payload.size()) ==
                  0);
        }
    }
}

template <typename LengthType, Endianness Order>
void CheckStringRoundTrip(std::size_t offset, std::string_view text) {
    std::array<std::byte, 128> buffer{};
    buffer.fill(kSentinel);
    const std::span<std::byte> enc_span{buffer.data() + offset,
                                        buffer.size() - offset};
    EncoderCursor<Order> enc{enc_span};
    CHECK(VarDataWriter<LengthType, Order>::WriteString(enc, text) ==
          CodecStatus::kOk);
    CHECK(enc.Position() == sizeof(LengthType) + text.size());
    CheckSentinel(buffer.data(), 0, offset);
    CheckSentinel(buffer.data(), offset + sizeof(LengthType) + text.size(),
                  buffer.size());

    const std::span<const std::byte> encoded{enc.WrittenSpan()};
    {
        DecoderCursor<Order> dec{encoded};
        std::string_view decoded{"stale"};
        CHECK(VarDataReader<LengthType, Order>::ReadString(dec, &decoded) ==
              CodecStatus::kOk);
        CHECK(dec.Position() == encoded.size());
        CHECK(decoded.size() == text.size());
        CHECK(decoded == text);
    }
    {
        DecoderCursor<Order> dec{encoded};
        VarDataReader<LengthType, Order> reader{dec};
        std::string_view decoded{"stale"};
        CHECK(reader.ReadString(&decoded) == CodecStatus::kOk);
        CHECK(dec.Position() == encoded.size());
        CHECK(decoded == text);
    }
}

template <typename LengthType, Endianness Order>
void CheckMaliciousFullLength() {
    constexpr LengthType kMaxLen = std::numeric_limits<LengthType>::max();
    std::array<std::byte, 16> wire{};
    wire.fill(kSentinel);
    StoreUnaligned<LengthType, Order>(wire.data(), kMaxLen);
    for (std::size_t i = 0; i < 8; ++i) {
        wire[sizeof(LengthType) + i] = std::byte{0x11};
    }

    const std::span<const std::byte> full{wire};
    std::array<std::byte, 4> guard{};
    guard.fill(kGarbage);
    const std::span<const std::byte> untouched{guard};

    {
        DecoderCursor<Order> dec{full};
        std::span<const std::byte> out = untouched;
        CHECK(VarDataReader<LengthType, Order>::Read(dec, &out) ==
              CodecStatus::kTruncated);
        CHECK(dec.Position() == 0);
        CHECK(out.data() == untouched.data());
        CHECK(out.size() == untouched.size());
    }
    {
        DecoderCursor<Order> dec{full};
        VarDataReader<LengthType, Order> reader{dec};
        std::span<const std::byte> out = untouched;
        CHECK(reader.Read(&out) == CodecStatus::kTruncated);
        CHECK(dec.Position() == 0);
        CHECK(out.data() == untouched.data());
        CHECK(out.size() == untouched.size());
    }
    {
        DecoderCursor<Order> dec{full};
        std::string_view stale{"keep"};
        CHECK(VarDataReader<LengthType, Order>::ReadString(dec, &stale) ==
              CodecStatus::kTruncated);
        CHECK(dec.Position() == 0);
        CHECK(stale == "keep");
    }

    // Payload short by one byte.
    {
        constexpr LengthType kLen = static_cast<LengthType>(8);
        std::array<std::byte, 32> truncated{};
        truncated.fill(kSentinel);
        StoreUnaligned<LengthType, Order>(truncated.data(), kLen);
        const std::span<const std::byte> span{truncated.data(),
                                              sizeof(LengthType) + kLen - 1};
        DecoderCursor<Order> dec{span};
        std::span<const std::byte> out = untouched;
        CHECK(VarDataReader<LengthType, Order>::Read(dec, &out) ==
              CodecStatus::kTruncated);
        CHECK(dec.Position() == 0);
        CHECK(out.data() == untouched.data());
        CHECK(out.size() == untouched.size());
    }
}

template <typename LengthType, Endianness Order>
void CheckPrefixTruncation() {
    for (std::size_t n = 0; n < sizeof(LengthType); ++n) {
        std::array<std::byte, 8> buffer{};
        buffer.fill(kGarbage);
        const std::span<const std::byte> span{buffer.data(), n};
        DecoderCursor<Order> dec{span};
        std::array<std::byte, 4> guard{};
        const std::span<const std::byte> untouched{guard};
        std::span<const std::byte> out = untouched;
        CHECK(VarDataReader<LengthType, Order>::Read(dec, &out) ==
              CodecStatus::kTruncated);
        CHECK(dec.Position() == 0);
        CHECK(out.data() == untouched.data());
        CHECK(out.size() == untouched.size());

        DecoderCursor<Order> dec_str{span};
        std::string_view stale{"keep"};
        CHECK(VarDataReader<LengthType, Order>::ReadString(dec_str, &stale) ==
              CodecStatus::kTruncated);
        CHECK(dec_str.Position() == 0);
        CHECK(stale == "keep");
    }
}

template <typename LengthType, Endianness Order>
void CheckWriteFailures() {
    // Not enough space: no prefix, no payload, no sentinel pollution.
    {
        std::array<std::byte, 16> buffer{};
        buffer.fill(kSentinel);
        std::array<std::byte, 13> payload{};
        payload.fill(std::byte{0x7E});
        EncoderCursor<Order> enc{buffer};
        if constexpr (sizeof(LengthType) + 13 > 16) {
            CHECK(VarDataWriter<LengthType, Order>::Write(
                      enc, std::span<const std::byte>{payload}) ==
                  CodecStatus::kOverflow);
            CHECK(enc.Position() == 0);
            CheckSentinel(buffer.data(), 0, buffer.size());
        } else {
            CHECK(VarDataWriter<LengthType, Order>::Write(
                      enc, std::span<const std::byte>{payload}) ==
                  CodecStatus::kOk);
            CHECK(enc.Position() == sizeof(LengthType) + payload.size());
            CheckSentinel(buffer.data(), enc.Position(), buffer.size());
        }
    }

    // Exact-fit succeeds; one byte short fails with zero pollution.
    {
        constexpr std::size_t kPayloadSize = 8;
        constexpr std::size_t kExact = sizeof(LengthType) + kPayloadSize;
        std::array<std::byte, kExact> buffer{};
        buffer.fill(kSentinel);
        std::array<std::byte, kPayloadSize> payload{};
        payload.fill(std::byte{0x33});
        EncoderCursor<Order> enc{buffer};
        CHECK(VarDataWriter<LengthType, Order>::Write(
                  enc, std::span<const std::byte>{payload}) == CodecStatus::kOk);
        CHECK(enc.Position() == kExact);
        CheckSentinel(buffer.data(), enc.Position(), buffer.size());
    }
    {
        constexpr std::size_t kPayloadSize = 8;
        constexpr std::size_t kShort = sizeof(LengthType) + kPayloadSize - 1;
        std::array<std::byte, kShort> buffer{};
        buffer.fill(kSentinel);
        std::array<std::byte, kPayloadSize> payload{};
        payload.fill(std::byte{0x33});
        EncoderCursor<Order> enc{buffer};
        CHECK(VarDataWriter<LengthType, Order>::Write(
                  enc, std::span<const std::byte>{payload}) ==
              CodecStatus::kOverflow);
        CHECK(enc.Position() == 0);
        CheckSentinel(buffer.data(), 0, buffer.size());
    }

    // Empty prefix space fails even for an empty payload.
    {
        std::array<std::byte, sizeof(LengthType) - 1> buffer{};
        buffer.fill(kSentinel);
        EncoderCursor<Order> enc{buffer};
        CHECK(VarDataWriter<LengthType, Order>::Write(
                  enc, std::span<const std::byte>{}) == CodecStatus::kOverflow);
        CHECK(enc.Position() == 0);
        CheckSentinel(buffer.data(), 0, buffer.size());
    }

    // Configured max_var_data_length rejects before touching the buffer.
    {
        std::array<std::byte, 32> buffer{};
        buffer.fill(kSentinel);
        std::array<std::byte, 5> payload{};
        payload.fill(std::byte{0x44});
        EncoderCursor<Order> enc{buffer};
        CHECK(VarDataWriter<LengthType, Order>::Write(
                  enc, std::span<const std::byte>{payload}, 4) ==
              CodecStatus::kOverflow);
        CHECK(enc.Position() == 0);
        CheckSentinel(buffer.data(), 0, buffer.size());
    }

    // Writing while inside a fixed block is rejected.
    {
        std::array<std::byte, 32> buffer{};
        buffer.fill(kSentinel);
        EncoderCursor<Order> enc{buffer};
        CHECK(enc.EnterBlock(8) == CodecStatus::kOk);
        std::array<std::byte, 2> payload{};
        CHECK(VarDataWriter<LengthType, Order>::Write(
                  enc, std::span<const std::byte>{payload}) ==
              CodecStatus::kInvalidLength);
        CHECK(enc.Position() == 0);
        CHECK(enc.FinishBlock() == CodecStatus::kOk);
        CheckSentinel(buffer.data(), 0, buffer.size());
    }
}

template <typename LengthType, Endianness Order>
void CheckWriteLengthOverflow() {
    if constexpr (sizeof(LengthType) == 2) {
        constexpr std::size_t kMaxPayload = 65535;
        std::vector<std::byte> buffer(kMaxPayload + sizeof(LengthType) + 8,
                                      kSentinel);
        std::vector<std::byte> source(kMaxPayload + 1, std::byte{0x5A});
        EncoderCursor<Order> enc{buffer};
        CHECK(VarDataWriter<LengthType, Order>::Write(
                  enc, std::span<const std::byte>{source}) ==
              CodecStatus::kOverflow);
        CHECK(enc.Position() == 0);
        CHECK(buffer[0] == kSentinel);
        CHECK(buffer[buffer.size() - 1] == kSentinel);
    }
}

template <typename LengthType, Endianness Order>
void CheckReaderErrors() {
    {
        std::array<std::byte, 16> buffer{};
        buffer.fill(kGarbage);
        DecoderCursor<Order> dec{buffer};
        CHECK(dec.EnterBlock(8, 0) == CodecStatus::kOk);
        std::span<const std::byte> out{};
        CHECK(VarDataReader<LengthType, Order>::Read(dec, &out) ==
              CodecStatus::kInvalidLength);
        CHECK(dec.Position() == 0);
        CHECK(dec.FinishBlock() == CodecStatus::kOk);
    }

    {
        std::array<std::byte, 16> buffer{};
        DecoderCursor<Order> dec{buffer};
        CHECK(VarDataReader<LengthType, Order>::Read(dec, nullptr) ==
              CodecStatus::kInvalidLength);
        CHECK(dec.Position() == 0);
        CHECK(VarDataReader<LengthType, Order>::ReadString(dec, nullptr) ==
              CodecStatus::kInvalidLength);
        CHECK(dec.Position() == 0);
    }

    {
        std::array<std::byte, 32> buffer{};
        buffer.fill(kSentinel);
        EncoderCursor<Order> enc{buffer};
        std::array<std::byte, 5> payload{};
        CHECK(VarDataWriter<LengthType, Order>::Write(
                  enc, std::span<const std::byte>{payload}) == CodecStatus::kOk);

        std::array<std::byte, 3> guard{};
        guard.fill(kGarbage);
        const std::span<const std::byte> untouched{guard};
        DecoderCursor<Order> dec{enc.WrittenSpan()};
        std::span<const std::byte> out = untouched;
        CHECK(VarDataReader<LengthType, Order>::Read(dec, &out, 4) ==
              CodecStatus::kInvalidLength);
        CHECK(dec.Position() == 0);
        CHECK(out.data() == untouched.data());
        CHECK(out.size() == untouched.size());
    }
}

template <typename LengthType, Endianness Order>
void CheckLargePayloadBoundary() {
    // 2B prefixes hit the hard 65535-byte ceiling; 4B prefixes use a large but
    // allocatable payload to exercise multi-megabyte lengths.
    constexpr std::size_t kPayloadSize =
        sizeof(LengthType) == 2 ? std::size_t{65535} : std::size_t{1} << 20;

    std::vector<std::byte> buffer(kPayloadSize + sizeof(LengthType), kSentinel);
    std::vector<std::byte> payload(kPayloadSize);
    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<std::byte>(i & 0xFFU);
    }

    EncoderCursor<Order> enc{buffer};
    CHECK(VarDataWriter<LengthType, Order>::Write(
              enc, std::span<const std::byte>{payload}) == CodecStatus::kOk);
    CHECK(enc.Position() == kPayloadSize + sizeof(LengthType));

    DecoderCursor<Order> dec{enc.WrittenSpan()};
    std::span<const std::byte> decoded{};
    CHECK(VarDataReader<LengthType, Order>::Read(dec, &decoded) ==
          CodecStatus::kOk);
    CHECK(decoded.size() == kPayloadSize);
    CHECK(dec.Position() == enc.Written());
}

template <typename LengthType, Endianness Order, std::size_t Offset>
void CheckGroupWithVarData() {
    constexpr std::uint16_t kBlockLen = 8;
    constexpr std::uint16_t kItemCount = 3;
    const std::array<std::string_view, kItemCount> kPayloads{
        "first-item", "", "a-much-longer-third-item-payload"};

    std::array<std::byte, 512> buffer{};
    buffer.fill(kSentinel);
    const std::span<std::byte> enc_span{buffer.data() + Offset,
                                        buffer.size() - Offset};

    EncoderCursor<Order> enc{enc_span};
    RepeatingGroupWriter<Order> group_writer{enc};
    CHECK(group_writer.BeginGroup(kBlockLen) == CodecStatus::kOk);
    for (std::uint16_t i = 0; i < kItemCount; ++i) {
        FixedBlockWriter<Order> item;
        CHECK(group_writer.Next(&item) == CodecStatus::kOk);
        CHECK(item.template WriteScalar<std::uint32_t>(0, 100U + i) ==
              CodecStatus::kOk);
        CHECK(item.template WriteScalar<std::uint32_t>(4, 2000U + i * 7U) ==
              CodecStatus::kOk);
        CHECK(VarDataWriter<LengthType, Order>::WriteString(
                  enc, kPayloads[i]) == CodecStatus::kOk);
    }
    CHECK(group_writer.Finish() == CodecStatus::kOk);
    CHECK(group_writer.Count() == kItemCount);
    CheckSentinel(buffer.data(), 0, Offset);
    CheckSentinel(buffer.data(), Offset + enc.Written(), buffer.size());

    DecoderCursor<Order> dec{enc.WrittenSpan()};
    NestedRepeatingGroupReader<Order> group_reader{dec};
    CHECK(group_reader.Begin() == CodecStatus::kOk);
    CHECK(group_reader.NumInGroup() == kItemCount);
    CHECK(group_reader.BlockLength() == kBlockLen);
    for (std::uint16_t i = 0; i < kItemCount; ++i) {
        FixedBlockReader<Order> item;
        CHECK(group_reader.Next(&item) == CodecStatus::kOk);
        std::uint32_t id{0};
        std::uint32_t value{0};
        CHECK(item.template ReadScalar<std::uint32_t>(0, &id) ==
              CodecStatus::kOk);
        CHECK(item.template ReadScalar<std::uint32_t>(4, &value) ==
              CodecStatus::kOk);
        CHECK(id == 100U + i);
        CHECK(value == 2000U + i * 7U);

        std::string_view payload{"stale"};
        CHECK(VarDataReader<LengthType, Order>::ReadString(dec, &payload) ==
              CodecStatus::kOk);
        CHECK(payload == kPayloads[i]);
    }
    CHECK(group_reader.Finish() == CodecStatus::kOk);
    CHECK(dec.Position() == enc.Written());
    CHECK(dec.Remaining() == 0);
}

template <typename LengthType>
void RunForLengthType() {
    const std::array<std::byte, 5> kPayload{
        std::byte{0xDE}, std::byte{0xAD}, std::byte{0xBE},
        std::byte{0xEF}, std::byte{0x01}};
    const std::array<std::byte, 1> kSingle{std::byte{0x42}};

    for (const std::size_t offset : {std::size_t{0}, std::size_t{1},
                                     std::size_t{3}, std::size_t{7}}) {
        CheckExplicitLayout<LengthType, Endianness::kLittle>(offset, kPayload);
        CheckExplicitLayout<LengthType, Endianness::kBig>(offset, kPayload);
        CheckRoundTrip<LengthType, Endianness::kLittle>(offset, kPayload);
        CheckRoundTrip<LengthType, Endianness::kBig>(offset, kPayload);
        CheckRoundTrip<LengthType, Endianness::kLittle>(offset, kSingle);
        CheckRoundTrip<LengthType, Endianness::kBig>(offset, kSingle);
        CheckRoundTrip<LengthType, Endianness::kLittle>(
            offset, std::span<const std::byte>{});
        CheckRoundTrip<LengthType, Endianness::kBig>(
            offset, std::span<const std::byte>{});

        CheckStringRoundTrip<LengthType, Endianness::kLittle>(
            offset, "hello-var-data");
        CheckStringRoundTrip<LengthType, Endianness::kBig>(offset,
                                                           "hello-var-data");
        CheckStringRoundTrip<LengthType, Endianness::kLittle>(
            offset, std::string_view{});
        CheckStringRoundTrip<LengthType, Endianness::kBig>(offset,
                                                           std::string_view{});
    }

    CheckMaliciousFullLength<LengthType, Endianness::kLittle>();
    CheckMaliciousFullLength<LengthType, Endianness::kBig>();
    CheckPrefixTruncation<LengthType, Endianness::kLittle>();
    CheckPrefixTruncation<LengthType, Endianness::kBig>();
    CheckWriteFailures<LengthType, Endianness::kLittle>();
    CheckWriteFailures<LengthType, Endianness::kBig>();
    CheckWriteLengthOverflow<LengthType, Endianness::kLittle>();
    CheckWriteLengthOverflow<LengthType, Endianness::kBig>();
    CheckReaderErrors<LengthType, Endianness::kLittle>();
    CheckReaderErrors<LengthType, Endianness::kBig>();
    CheckLargePayloadBoundary<LengthType, Endianness::kLittle>();
    CheckLargePayloadBoundary<LengthType, Endianness::kBig>();

    CheckGroupWithVarData<LengthType, Endianness::kLittle, 0>();
    CheckGroupWithVarData<LengthType, Endianness::kBig, 0>();
    CheckGroupWithVarData<LengthType, Endianness::kLittle, 3>();
    CheckGroupWithVarData<LengthType, Endianness::kBig, 7>();
}

void CheckEmptyNullSpanExplicitly() {
    std::span<const std::byte> null_span{};
    CHECK(null_span.data() == nullptr);
    CHECK(null_span.size() == 0);

    std::array<std::byte, 8> buffer{};
    buffer.fill(kSentinel);
    EncoderCursor<Endianness::kLittle> enc{buffer};
    CHECK(VarDataWriter32<Endianness::kLittle>::Write(enc, null_span) ==
          CodecStatus::kOk);
    CHECK(enc.Position() == 4);
    CHECK(buffer[0] == std::byte{0});
    CHECK(buffer[1] == std::byte{0});
    CHECK(buffer[2] == std::byte{0});
    CHECK(buffer[3] == std::byte{0});
    CheckSentinel(buffer.data(), 4, buffer.size());

    DecoderCursor<Endianness::kLittle> dec{enc.WrittenSpan()};
    std::span<const std::byte> decoded{};
    CHECK(VarDataReader32<Endianness::kLittle>::Read(dec, &decoded) ==
          CodecStatus::kOk);
    CHECK(decoded.size() == 0);
    CHECK(dec.Position() == 4);

    std::string_view empty_text{};
    CHECK(empty_text.data() == nullptr);
    buffer.fill(kSentinel);
    EncoderCursor<Endianness::kBig> enc16{buffer};
    CHECK(VarDataWriter16<Endianness::kBig>::WriteString(enc16, empty_text) ==
          CodecStatus::kOk);
    CHECK(enc16.Position() == 2);
    CHECK(buffer[0] == std::byte{0});
    CHECK(buffer[1] == std::byte{0});
    CheckSentinel(buffer.data(), 2, buffer.size());

    DecoderCursor<Endianness::kBig> dec16{enc16.WrittenSpan()};
    std::string_view decoded_text{"stale"};
    CHECK(VarDataReader16<Endianness::kBig>::ReadString(dec16,
                                                        &decoded_text) ==
          CodecStatus::kOk);
    CHECK(decoded_text.empty());
    CHECK(decoded_text == std::string_view{});
    CHECK(dec16.Position() == 2);
}

}  // namespace

int main() {
    RunForLengthType<std::uint16_t>();
    RunForLengthType<std::uint32_t>();
    CheckEmptyNullSpanExplicitly();

    if (g_failures != 0) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("var_data_test: all checks passed\n");
    return 0;
}
