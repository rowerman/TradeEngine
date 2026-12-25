#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string_view>

#include <te/sbe/bit_set.h>
#include <te/sbe/endian.h>
#include <te/sbe/fields.h>
#include <te/sbe/fixed_block.h>
#include <te/sbe/message_header.h>
#include <te/sbe/repeating_group.h>
#include <te/sbe/status.h>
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
using te::sbe::ConstBitSetView;
using te::sbe::DecoderCursor;
using te::sbe::EncoderCursor;
using te::sbe::Endianness;
using te::sbe::FieldDesc;
using te::sbe::FixedBlockReader;
using te::sbe::FixedBlockWriter;
using te::sbe::FlatRepeatingGroupReader;
using te::sbe::GroupHeader;
using te::sbe::MessageHeader;
using te::sbe::NestedRepeatingGroupReader;
using te::sbe::ReadBitSetRaw;
using te::sbe::ReadDecimal;
using te::sbe::ReadField;
using te::sbe::ReadFixedAscii;
using te::sbe::RepeatingGroupWriter;
using te::sbe::ScaledDecimal;
using te::sbe::WriteBitSet;
using te::sbe::WriteDecimal;
using te::sbe::WriteField;
using te::sbe::WriteFixedAscii;

using D100 = ScaledDecimal<100>;

inline constexpr std::uint64_t kNewScalarDefault = 0x1122334455667788ULL;
inline constexpr std::uint32_t kBitsDefault = 0xA5A5F0F0U;
inline constexpr D100 kDecimalDefault{-987654};

using OldAField = FieldDesc<0, std::uint32_t>;
using OldBField = FieldDesc<4, std::uint32_t>;
using NewScalarField = FieldDesc<8, std::uint64_t, 2, kNewScalarDefault>;

inline constexpr std::uint32_t kOuterNewDefault = 0x13572468U;
inline constexpr std::uint32_t kInnerSince1Default = 0x0BADF00DU;
inline constexpr std::uint32_t kInnerNewDefault = 0x24681357U;
inline constexpr std::uint32_t kLeafSince1Default = 0x1BADB002U;
inline constexpr std::uint64_t kLeafNewDefault = 0x0F1E2D3C4B5A6978ULL;

using OuterNewField = FieldDesc<4, std::uint32_t, 2, kOuterNewDefault>;
using InnerSince1Field = FieldDesc<4, std::uint32_t, 1, kInnerSince1Default>;
using InnerNewField = FieldDesc<8, std::uint32_t, 2, kInnerNewDefault>;
using LeafSince1Field = FieldDesc<4, std::uint32_t, 1, kLeafSince1Default>;
using LeafNewField = FieldDesc<8, std::uint64_t, 2, kLeafNewDefault>;

template <Endianness Order>
void WriteRawHeader(std::span<std::byte> buffer, std::size_t& pos,
                    std::uint16_t block_length, std::uint16_t num_in_group) {
    const GroupHeader header{block_length, num_in_group};
    CHECK(te::sbe::EncodeGroupHeader<Order>(
              header, buffer.subspan(pos, GroupHeader::kEncodedBytes)) ==
          CodecStatus::kOk);
    pos += GroupHeader::kEncodedBytes;
}

template <Endianness Order, typename T>
void WriteRawScalar(std::span<std::byte> buffer, std::size_t& pos, T value) {
    te::sbe::StoreUnaligned<T, Order>(buffer.data() + pos, value);
    pos += sizeof(T);
}

template <Endianness Order>
void WriteRawScalar32(std::span<std::byte> buffer, std::size_t& pos,
                      std::uint32_t value) {
    WriteRawScalar<Order, std::uint32_t>(buffer, pos, value);
}

template <Endianness Order>
void WriteRawScalar64(std::span<std::byte> buffer, std::size_t& pos, std::uint64_t value) {
    WriteRawScalar<Order, std::uint64_t>(buffer, pos, value);
}

void WriteGarbage(std::span<std::byte> buffer, std::size_t& pos, std::size_t len) {
    constexpr std::array<std::byte, 3> kPattern{
        std::byte{0xDD}, std::byte{0xEE}, std::byte{0xFF}};
    for (std::size_t i = 0; i < len; ++i) {
        buffer[pos + i] = kPattern[i % kPattern.size()];
    }
    pos += len;
}

bool IsGarbageAt(std::span<const std::byte> buffer, std::size_t offset, std::size_t len) {
    for (std::size_t i = 0; i < len; ++i) {
        const std::byte b = buffer[offset + i];
        if (b != std::byte{0xDD} && b != std::byte{0xEE} && b != std::byte{0xFF}) {
            return false;
        }
    }
    return true;
}

// v1 message (version = 1, block_length = 32) whose tail padding [8, 32) holds
// non-zero garbage that lines up with v2's since_version = 2 fields.
template <Endianness Order>
void TestV1MessageDecodedByV2Schema() {
    constexpr std::uint16_t kBlockLen = 32;
    constexpr std::size_t kBlockStart = MessageHeader::kEncodedBytes;
    std::array<std::byte, 64> buffer{};
    buffer.fill(std::byte{0x5A});
    const std::size_t msg_bytes = kBlockStart + kBlockLen;

    const MessageHeader header{
        .block_length = kBlockLen,
        .template_id = 7,
        .schema_id = 9,
        .version = 1,
    };
    {
        EncoderCursor<Order> enc{std::span<std::byte>{buffer.data(), msg_bytes}};
        CHECK(enc.WriteHeader(header) == CodecStatus::kOk);
        CHECK(enc.EnterBlock(kBlockLen, true) == CodecStatus::kOk);
        CHECK(WriteField<OldAField>(enc, 0x11112222U) == CodecStatus::kOk);
        CHECK(WriteField<OldBField>(enc, 0x33334444U) == CodecStatus::kOk);
        CHECK(enc.FinishBlock() == CodecStatus::kOk);
    }

    // Fill the entire v1 tail (covering all v2 new fields) with garbage.
    std::size_t garbage_pos = kBlockStart + 8;
    WriteGarbage(buffer, garbage_pos, kBlockLen - 8);
    CHECK(garbage_pos == msg_bytes);
    CHECK(IsGarbageAt(std::span<const std::byte>{buffer.data() + kBlockStart + 8,
                                                   kBlockLen - 8},
                      0, kBlockLen - 8));

    // Sanity: the garbage really would decode to non-default values.
    CHECK(te::sbe::LoadUnaligned<std::uint64_t, Order>(buffer.data() + kBlockStart + 8) !=
          kNewScalarDefault);
    CHECK(te::sbe::LoadUnaligned<std::int64_t, Order>(buffer.data() + kBlockStart + 16) !=
          kDecimalDefault.RawMantissa());
    CHECK(te::sbe::LoadUnaligned<std::uint32_t, Order>(buffer.data() + kBlockStart + 28) !=
          kBitsDefault);

    DecoderCursor<Order> dec{std::span<const std::byte>{buffer.data(), msg_bytes}};
    MessageHeader decoded{};
    CHECK(dec.ReadHeader(&decoded) == CodecStatus::kOk);
    CHECK(decoded.version == 1);
    CHECK(decoded.block_length == kBlockLen);
    CHECK(dec.EnterBlock(decoded.block_length, decoded.version) == CodecStatus::kOk);

    std::uint32_t a = 0;
    std::uint32_t b = 0;
    CHECK(ReadField<OldAField>(dec, &a) == CodecStatus::kOk);
    CHECK(a == 0x11112222U);
    CHECK(ReadField<OldBField>(dec, &b) == CodecStatus::kOk);
    CHECK(b == 0x33334444U);

    // v2 scalar: acting_version (1) < since_version (2) -> DefaultValue, not garbage.
    std::uint64_t scalar = 0xDEADBEEFDEADBEEFULL;
    CHECK(ReadField<NewScalarField>(dec, &scalar) == CodecStatus::kOk);
    CHECK(scalar == kNewScalarDefault);

    // v2 ScaledDecimal: default wins over garbage.
    D100 decimal{777};
    CHECK(ReadDecimal<D100>(dec, 16, 2, kDecimalDefault, &decimal) == CodecStatus::kOk);
    CHECK(decimal.RawMantissa() == kDecimalDefault.RawMantissa());

    // v2 FixedAscii: empty, not the garbage bytes.
    std::string_view ascii{"sentinel"};
    CHECK(ReadFixedAscii(dec, 24, 4, 2, &ascii) == CodecStatus::kOk);
    CHECK(ascii.empty());

    // v2 BitSet: raw default, and no view into old padding bytes.
    std::uint32_t bits = 0xDEADBEEFU;
    CHECK(ReadBitSetRaw<32>(dec, 28, 2, kBitsDefault, &bits) == CodecStatus::kOk);
    CHECK(bits == kBitsDefault);

    // Same guarantees through the FixedBlockReader overloads.
    const FixedBlockReader<Order> block = dec.CurrentBlock();
    std::uint64_t block_scalar = 0xDEADBEEFDEADBEEFULL;
    CHECK(ReadField<NewScalarField>(block, &block_scalar) == CodecStatus::kOk);
    CHECK(block_scalar == kNewScalarDefault);
    D100 block_decimal{777};
    CHECK(ReadDecimal<D100>(block, 16, 2, kDecimalDefault, &block_decimal) ==
          CodecStatus::kOk);
    CHECK(block_decimal.RawMantissa() == kDecimalDefault.RawMantissa());
    std::string_view block_ascii{"sentinel"};
    CHECK(ReadFixedAscii(block, 24, 4, 2, &block_ascii) == CodecStatus::kOk);
    CHECK(block_ascii.empty());
    std::uint32_t block_bits = 0xDEADBEEFU;
    CHECK(ReadBitSetRaw<32>(block, 28, 2, kBitsDefault, &block_bits) ==
          CodecStatus::kOk);
    CHECK(block_bits == kBitsDefault);

    // Contrast: the raw zero-copy view on the same old block would expose garbage,
    // which is exactly why ReadBitSetRaw gates on acting_version first.
    ConstBitSetView<32, Order> garbage_view;
    CHECK(te::sbe::ReadBitSet<32>(block, 28, &garbage_view) == CodecStatus::kOk);
    CHECK(garbage_view.Raw() ==
          te::sbe::LoadUnaligned<std::uint32_t, Order>(buffer.data() + kBlockStart + 28));
    CHECK(garbage_view.Raw() != kBitsDefault);
}

// Forged/truncated v2 messages: acting_version == 2 >= since_version == 2 but the
// bytes run past acting_block_length -> strictly kTruncated, never defaulted,
// and *out is left untouched.
template <Endianness Order>
void TestTruncatedV2FieldsReject() {
    constexpr std::uint16_t kBlockLen = 12;
    constexpr std::size_t kBlockStart = MessageHeader::kEncodedBytes;

    {
        std::array<std::byte, 64> buffer{};
        buffer.fill(std::byte{0x5A});
        const std::size_t msg_bytes = kBlockStart + kBlockLen;
        const MessageHeader header{
            .block_length = kBlockLen,
            .template_id = 7,
            .schema_id = 9,
            .version = 2,
        };
        EncoderCursor<Order> enc{std::span<std::byte>{buffer.data(), msg_bytes}};
        CHECK(enc.WriteHeader(header) == CodecStatus::kOk);
        CHECK(enc.EnterBlock(kBlockLen, true) == CodecStatus::kOk);
        CHECK(WriteField<OldAField>(enc, 0x11112222U) == CodecStatus::kOk);
        CHECK(WriteField<OldBField>(enc, 0x33334444U) == CodecStatus::kOk);
        // 4 of the 8 new-scalar bytes are present and non-zero.
        CHECK(enc.template WriteScalar<std::uint32_t>(8, 0xFFFFFFFFU) == CodecStatus::kOk);
        CHECK(enc.FinishBlock() == CodecStatus::kOk);

        DecoderCursor<Order> dec{std::span<const std::byte>{buffer.data(), msg_bytes}};
        MessageHeader decoded{};
        CHECK(dec.ReadHeader(&decoded) == CodecStatus::kOk);
        CHECK(decoded.version == 2);
        CHECK(decoded.block_length == kBlockLen);
        CHECK(dec.EnterBlock(decoded.block_length, decoded.version) == CodecStatus::kOk);

        std::uint32_t a = 0;
        std::uint32_t b = 0;
        CHECK(ReadField<OldAField>(dec, &a) == CodecStatus::kOk);
        CHECK(a == 0x11112222U);
        CHECK(ReadField<OldBField>(dec, &b) == CodecStatus::kOk);
        CHECK(b == 0x33334444U);

        // Offset 8, size 8, block_length 12 (partial overlap) -> kTruncated.
        std::uint64_t scalar = 0xA0A0A0A0A0A0A0A0ULL;
        CHECK(ReadField<NewScalarField>(dec, &scalar) == CodecStatus::kTruncated);
        CHECK(scalar == 0xA0A0A0A0A0A0A0A0ULL);

        // Entirely beyond the block -> kTruncated.
        D100 decimal{777};
        CHECK(ReadDecimal<D100>(dec, 16, 2, kDecimalDefault, &decimal) ==
              CodecStatus::kTruncated);
        CHECK(decimal.RawMantissa() == 777);

        std::string_view ascii{"keep"};
        CHECK(ReadFixedAscii(dec, 24, 4, 2, &ascii) == CodecStatus::kTruncated);
        CHECK(ascii == "keep");

        std::uint32_t bits = 0xCAFEBABEU;
        CHECK(ReadBitSetRaw<32>(dec, 28, 2, kBitsDefault, &bits) ==
              CodecStatus::kTruncated);
        CHECK(bits == 0xCAFEBABEU);

        // Partial overlap for the 4-byte bitset: offset 10, size 4, block 12.
        std::uint32_t partial_bits = 0x12345678U;
        CHECK(ReadBitSetRaw<32>(dec, 10, 2, kBitsDefault, &partial_bits) ==
              CodecStatus::kTruncated);
        CHECK(partial_bits == 0x12345678U);
    }

    // Boundary: block_length exactly equals the start of a since_version = 2 field.
    for (const std::uint16_t block_len : {std::uint16_t{8}, std::uint16_t{12}}) {
        std::array<std::byte, 64> buffer{};
        buffer.fill(std::byte{0x5A});
        const std::size_t msg_bytes = kBlockStart + block_len;
        const MessageHeader header{
            .block_length = block_len,
            .template_id = 7,
            .schema_id = 9,
            .version = 2,
        };
        EncoderCursor<Order> enc{std::span<std::byte>{buffer.data(), msg_bytes}};
        CHECK(enc.WriteHeader(header) == CodecStatus::kOk);
        CHECK(enc.EnterBlock(block_len, true) == CodecStatus::kOk);
        CHECK(WriteField<OldAField>(enc, 0x11112222U) == CodecStatus::kOk);
        CHECK(WriteField<OldBField>(enc, 0x33334444U) == CodecStatus::kOk);
        if (block_len > 8) {
            CHECK(enc.template WriteScalar<std::uint32_t>(8, 0xFFFFFFFFU) == CodecStatus::kOk);
        }
        CHECK(enc.FinishBlock() == CodecStatus::kOk);

        DecoderCursor<Order> dec{std::span<const std::byte>{buffer.data(), msg_bytes}};
        MessageHeader decoded{};
        CHECK(dec.ReadHeader(&decoded) == CodecStatus::kOk);
        CHECK(dec.EnterBlock(decoded.block_length, decoded.version) == CodecStatus::kOk);

        std::uint64_t scalar = 0x9999999999999999ULL;
        CHECK(ReadField<NewScalarField>(dec, &scalar) == CodecStatus::kTruncated);
        CHECK(scalar == 0x9999999999999999ULL);

        D100 decimal{123456};
        CHECK(ReadDecimal<D100>(dec, 16, 2, kDecimalDefault, &decimal) ==
              CodecStatus::kTruncated);
        CHECK(decimal.RawMantissa() == 123456);

        std::string_view ascii{"keep"};
        CHECK(ReadFixedAscii(dec, 24, 4, 2, &ascii) == CodecStatus::kTruncated);
        CHECK(ascii == "keep");

        std::uint32_t bits = 0x77777777U;
        CHECK(ReadBitSetRaw<32>(dec, 28, 2, kBitsDefault, &bits) ==
              CodecStatus::kTruncated);
        CHECK(bits == 0x77777777U);
    }

    // Exact end boundary: ascii fits at 24..28, bitset at 28..32 does not.
    {
        constexpr std::uint16_t kPartialBlock = 28;
        std::array<std::byte, 64> buffer{};
        buffer.fill(std::byte{0x5A});
        const std::size_t msg_bytes = kBlockStart + kPartialBlock;
        const MessageHeader header{
            .block_length = kPartialBlock,
            .template_id = 7,
            .schema_id = 9,
            .version = 2,
        };
        EncoderCursor<Order> enc{std::span<std::byte>{buffer.data(), msg_bytes}};
        CHECK(enc.WriteHeader(header) == CodecStatus::kOk);
        CHECK(enc.EnterBlock(kPartialBlock, true) == CodecStatus::kOk);
        CHECK(WriteField<OldAField>(enc, 0x11112222U) == CodecStatus::kOk);
        CHECK(WriteField<OldBField>(enc, 0x33334444U) == CodecStatus::kOk);
        CHECK(WriteField<NewScalarField>(enc, kNewScalarDefault) == CodecStatus::kOk);
        CHECK(WriteDecimal(enc, 16, D100{1000}) == CodecStatus::kOk);
        CHECK(WriteFixedAscii(enc, 24, 4, "OKAY") == CodecStatus::kOk);
        CHECK(enc.FinishBlock() == CodecStatus::kOk);

        DecoderCursor<Order> dec{std::span<const std::byte>{buffer.data(), msg_bytes}};
        MessageHeader decoded{};
        CHECK(dec.ReadHeader(&decoded) == CodecStatus::kOk);
        CHECK(dec.EnterBlock(decoded.block_length, decoded.version) == CodecStatus::kOk);

        std::uint64_t scalar = 0;
        CHECK(ReadField<NewScalarField>(dec, &scalar) == CodecStatus::kOk);
        CHECK(scalar == kNewScalarDefault);
        D100 decimal{0};
        CHECK(ReadDecimal<D100>(dec, 16, 2, kDecimalDefault, &decimal) == CodecStatus::kOk);
        CHECK(decimal.RawMantissa() == 1000);
        std::string_view ascii;
        CHECK(ReadFixedAscii(dec, 24, 4, 2, &ascii) == CodecStatus::kOk);
        CHECK(ascii == "OKAY");
        std::uint32_t bits = 0x42424242U;
        CHECK(ReadBitSetRaw<32>(dec, 28, 2, kBitsDefault, &bits) ==
              CodecStatus::kTruncated);
        CHECK(bits == 0x42424242U);
    }

    // Cursor overload rejects before touching *out when not inside a block.
    {
        std::array<std::byte, 16> buffer{};
        DecoderCursor<Order> not_in_block{
            std::span<const std::byte>{buffer.data(), buffer.size()}};
        std::uint32_t raw = 0x55AA55AAU;
        CHECK(ReadBitSetRaw<32>(not_in_block, 0, 0, kBitsDefault, &raw) ==
              CodecStatus::kInvalidLength);
        CHECK(raw == 0x55AA55AAU);
        CHECK(ReadBitSetRaw<32>(not_in_block, 0, 0, kBitsDefault, nullptr) ==
              CodecStatus::kInvalidLength);
    }
}

// Complete v2 message (tail fields + RepeatingGroup + VarData) decoded by a v1
// schema: FinishBlock and group items advance by acting_block_length so the
// trailing group and VarData land at exact positions.
template <Endianness Order>
void TestV2MessageDecodedByV1Schema() {
    constexpr std::uint16_t kBlockLen = 32;
    constexpr std::uint16_t kItemBlockLen = 16;
    constexpr std::uint16_t kItemCount = 3;
    const std::array<std::byte, 5> payload{
        std::byte{0x10}, std::byte{0x20}, std::byte{0x30},
        std::byte{0x40}, std::byte{0x50}};
    constexpr std::array<std::uint32_t, kItemCount> kIds{10, 20, 30};
    constexpr std::array<std::uint32_t, kItemCount> kQtys{1, 2, 3};
    constexpr std::array<std::uint64_t, kItemCount> kExtras{
        0x1111111111111111ULL, 0x2222222222222222ULL, 0x3333333333333333ULL};

    std::array<std::byte, 256> buffer{};
    buffer.fill(std::byte{0x5A});

    const MessageHeader header{
        .block_length = kBlockLen,
        .template_id = 21,
        .schema_id = 22,
        .version = 2,
    };
    EncoderCursor<Order> enc{std::span<std::byte>{buffer.data(), buffer.size()}};
    CHECK(enc.WriteHeader(header) == CodecStatus::kOk);
    CHECK(enc.EnterBlock(kBlockLen, true) == CodecStatus::kOk);
    CHECK(WriteField<OldAField>(enc, 0xA1B2C3D4U) == CodecStatus::kOk);
    CHECK(WriteField<OldBField>(enc, 0x01020304U) == CodecStatus::kOk);
    CHECK(WriteField<NewScalarField>(enc, 0x5566778899AABBCCULL) == CodecStatus::kOk);
    CHECK(WriteDecimal(enc, 16, D100{123456}) == CodecStatus::kOk);
    CHECK(WriteFixedAscii(enc, 24, 4, "V2OK") == CodecStatus::kOk);
    CHECK(WriteBitSet<32>(enc, 28, std::uint32_t{0x12345678U}) == CodecStatus::kOk);
    CHECK(enc.FinishBlock() == CodecStatus::kOk);

    {
        RepeatingGroupWriter<Order> group{enc};
        CHECK(group.BeginGroup(kItemBlockLen) == CodecStatus::kOk);
        for (std::uint16_t i = 0; i < kItemCount; ++i) {
            FixedBlockWriter<Order> item;
            CHECK(group.Next(&item) == CodecStatus::kOk);
            CHECK(item.template WriteScalar<std::uint32_t>(0, kIds[i]) ==
                  CodecStatus::kOk);
            CHECK(item.template WriteScalar<std::uint32_t>(4, kQtys[i]) ==
                  CodecStatus::kOk);
            CHECK(item.template WriteScalar<std::uint64_t>(8, kExtras[i]) ==
                  CodecStatus::kOk);
        }
        CHECK(group.Finish() == CodecStatus::kOk);
    }
    CHECK(te::sbe::VarDataWriter16<Order>::Write(enc, payload) == CodecStatus::kOk);

    const std::size_t total = enc.Written();
    const std::size_t group_start = MessageHeader::kEncodedBytes + kBlockLen;
    const std::size_t var_pos = group_start + GroupHeader::kEncodedBytes +
                                static_cast<std::size_t>(kItemCount) * kItemBlockLen;
    CHECK(total == var_pos + sizeof(std::uint16_t) + payload.size());

    DecoderCursor<Order> dec{std::span<const std::byte>{buffer.data(), total}};
    MessageHeader decoded{};
    CHECK(dec.ReadHeader(&decoded) == CodecStatus::kOk);
    CHECK(decoded.version == 2);
    CHECK(decoded.block_length == kBlockLen);
    CHECK(dec.EnterBlock(decoded.block_length, decoded.version) == CodecStatus::kOk);

    std::uint32_t a = 0;
    std::uint32_t b = 0;
    CHECK(ReadField<OldAField>(dec, &a) == CodecStatus::kOk);
    CHECK(a == 0xA1B2C3D4U);
    CHECK(ReadField<OldBField>(dec, &b) == CodecStatus::kOk);
    CHECK(b == 0x01020304U);

    // v1 decoder skips the unknown v2 tail by acting_block_length.
    CHECK(dec.FinishBlock() == CodecStatus::kOk);
    CHECK(dec.Position() == group_start);

    FlatRepeatingGroupReader<Order> group{dec, te::sbe::kDefaultMaxGroupCount,
                                          decoded.version};
    CHECK(group.Begin() == CodecStatus::kOk);
    CHECK(group.BlockLength() == kItemBlockLen);
    CHECK(group.NumInGroup() == kItemCount);
    for (std::uint16_t i = 0; i < kItemCount; ++i) {
        FixedBlockReader<Order> item;
        CHECK(group.Next(&item) == CodecStatus::kOk);
        CHECK(item.BlockLength() == kItemBlockLen);
        CHECK(item.ActingVersion() == 2);
        std::uint32_t id = 0;
        std::uint32_t qty = 0;
        CHECK(ReadField<OldAField>(item, &id) == CodecStatus::kOk);
        CHECK(ReadField<OldBField>(item, &qty) == CodecStatus::kOk);
        CHECK(id == kIds[i]);
        CHECK(qty == kQtys[i]);
    }
    CHECK(group.Finish() == CodecStatus::kOk);
    CHECK(dec.Position() == var_pos);

    std::span<const std::byte> got{};
    CHECK(te::sbe::VarDataReader16<Order>::Read(dec, &got) == CodecStatus::kOk);
    CHECK(got.size() == payload.size());
    for (std::size_t i = 0; i < payload.size(); ++i) {
        CHECK(got[i] == payload[i]);
    }
    CHECK(dec.Position() == total);
    CHECK(dec.Remaining() == 0);
}

// Flat group item-level bidirectional evolution.
template <Endianness Order>
void TestFlatGroupEvolution() {
    constexpr std::uint16_t kItemBlock = 24;
    constexpr std::uint16_t kItemCount = 2;
    std::array<std::byte, 128> buffer{};

    // Direction 1: v1 message (acting_version = 1) with garbage padding covering
    // the new v2 scalar (8..16) and ScaledDecimal (16..24); v2 schema must
    // return defaults instead of garbage.
    {
        std::size_t pos = 0;
        WriteRawHeader<Order>(buffer, pos, kItemBlock, kItemCount);
        for (std::uint16_t i = 0; i < kItemCount; ++i) {
            WriteRawScalar32<Order>(buffer, pos,
                                    static_cast<std::uint32_t>(0x1000U + i));
            WriteRawScalar32<Order>(buffer, pos,
                                    static_cast<std::uint32_t>(0x2000U + i));
            WriteGarbage(buffer, pos, kItemBlock - 8);
        }
        const std::size_t group_total = pos;
        CHECK(te::sbe::LoadUnaligned<std::uint64_t, Order>(buffer.data() + 4 + 8) !=
              kNewScalarDefault);
        CHECK(te::sbe::LoadUnaligned<std::int64_t, Order>(buffer.data() + 4 + 16) !=
              kDecimalDefault.RawMantissa());

        DecoderCursor<Order> dec{std::span<const std::byte>{buffer.data(), group_total}};
        FlatRepeatingGroupReader<Order> reader{dec, te::sbe::kDefaultMaxGroupCount, 1};
        CHECK(reader.Begin() == CodecStatus::kOk);

        // O(1) random indexing must also carry acting_version.
        FixedBlockReader<Order> random_item;
        CHECK(reader.ItemAt(1, &random_item) == CodecStatus::kOk);
        CHECK(random_item.ActingVersion() == 1);
        std::uint32_t ra = 0;
        std::uint32_t rb = 0;
        CHECK(ReadField<OldAField>(random_item, &ra) == CodecStatus::kOk);
        CHECK(ra == 0x1001U);
        CHECK(ReadField<OldBField>(random_item, &rb) == CodecStatus::kOk);
        CHECK(rb == 0x2001U);
        std::uint64_t rs = 0xDEADBEEFDEADBEEFULL;
        CHECK(ReadField<NewScalarField>(random_item, &rs) == CodecStatus::kOk);
        CHECK(rs == kNewScalarDefault);
        D100 rd{42};
        CHECK(ReadDecimal<D100>(random_item, 16, 2, kDecimalDefault, &rd) ==
              CodecStatus::kOk);
        CHECK(rd.RawMantissa() == kDecimalDefault.RawMantissa());
        CHECK(dec.Position() == GroupHeader::kEncodedBytes);

        for (std::uint16_t i = 0; i < kItemCount; ++i) {
            FixedBlockReader<Order> item;
            CHECK(reader.Next(&item) == CodecStatus::kOk);
            CHECK(item.ActingVersion() == 1);
            std::uint32_t a = 0;
            std::uint32_t b = 0;
            CHECK(ReadField<OldAField>(item, &a) == CodecStatus::kOk);
            CHECK(a == static_cast<std::uint32_t>(0x1000U + i));
            CHECK(ReadField<OldBField>(item, &b) == CodecStatus::kOk);
            CHECK(b == static_cast<std::uint32_t>(0x2000U + i));
            std::uint64_t scalar = 0xDEADBEEFDEADBEEFULL;
            CHECK(ReadField<NewScalarField>(item, &scalar) == CodecStatus::kOk);
            CHECK(scalar == kNewScalarDefault);
            D100 decimal{42};
            CHECK(ReadDecimal<D100>(item, 16, 2, kDecimalDefault, &decimal) ==
                  CodecStatus::kOk);
            CHECK(decimal.RawMantissa() == kDecimalDefault.RawMantissa());
        }
        CHECK(reader.Finish() == CodecStatus::kOk);
        CHECK(dec.Position() == group_total);
        CHECK(dec.Remaining() == 0);
    }

    // Direction 2: v2 items decoded with v1 schema (acting_version = 2); old
    // fields read correctly and Next/Finish advance by the v2 item block_length,
    // landing exactly on a trailing marker after the group.
    {
        constexpr std::array<std::uint64_t, kItemCount> kExtras{
            0xAAAA000000000000ULL, 0xBBBB111111111111ULL};
        constexpr std::array<std::int64_t, kItemCount> kDecimals{1000, 2000};
        std::size_t pos = 0;
        WriteRawHeader<Order>(buffer, pos, kItemBlock, kItemCount);
        for (std::uint16_t i = 0; i < kItemCount; ++i) {
            WriteRawScalar32<Order>(buffer, pos,
                                    static_cast<std::uint32_t>(0x3000U + i));
            WriteRawScalar32<Order>(buffer, pos,
                                    static_cast<std::uint32_t>(0x4000U + i));
            WriteRawScalar64<Order>(buffer, pos, kExtras[i]);
            WriteRawScalar<Order, std::int64_t>(buffer, pos, kDecimals[i]);
        }
        const std::size_t group_total = pos;
        WriteRawScalar32<Order>(buffer, pos, 0xCAFEBABEU);
        const std::size_t total_with_marker = pos;

        DecoderCursor<Order> dec{
            std::span<const std::byte>{buffer.data(), total_with_marker}};
        FlatRepeatingGroupReader<Order> reader{dec, te::sbe::kDefaultMaxGroupCount, 2};
        CHECK(reader.Begin() == CodecStatus::kOk);
        for (std::uint16_t i = 0; i < kItemCount; ++i) {
            FixedBlockReader<Order> item;
            CHECK(reader.Next(&item) == CodecStatus::kOk);
            CHECK(item.ActingVersion() == 2);
            CHECK(item.BlockLength() == kItemBlock);
            std::uint32_t a = 0;
            std::uint32_t b = 0;
            CHECK(ReadField<OldAField>(item, &a) == CodecStatus::kOk);
            CHECK(a == static_cast<std::uint32_t>(0x3000U + i));
            CHECK(ReadField<OldBField>(item, &b) == CodecStatus::kOk);
            CHECK(b == static_cast<std::uint32_t>(0x4000U + i));
        }
        CHECK(reader.Finish() == CodecStatus::kOk);
        CHECK(dec.Position() == group_total);
        CHECK(dec.Remaining() == 4);
        CHECK(te::sbe::LoadUnaligned<std::uint32_t, Order>(dec.RemainingSpan().data()) ==
              0xCAFEBABEU);
    }

    // Item-level truncation: acting_version = 2 with block_length too short for
    // the since_version = 2 fields -> kTruncated and *out unchanged.
    for (const std::uint16_t block_len : {std::uint16_t{8}, std::uint16_t{12}}) {
        std::array<std::byte, 64> tbuf{};
        std::size_t pos = 0;
        WriteRawHeader<Order>(tbuf, pos, block_len, 1);
        WriteRawScalar32<Order>(tbuf, pos, 0x5555U);
        WriteRawScalar32<Order>(tbuf, pos, 0x6666U);
        if (block_len > 8) {
            WriteGarbage(tbuf, pos, block_len - 8);
        }
        const std::size_t total = pos;

        DecoderCursor<Order> dec{std::span<const std::byte>{tbuf.data(), total}};
        FlatRepeatingGroupReader<Order> reader{dec, te::sbe::kDefaultMaxGroupCount, 2};
        CHECK(reader.Begin() == CodecStatus::kOk);
        FixedBlockReader<Order> item;
        CHECK(reader.Next(&item) == CodecStatus::kOk);
        CHECK(item.ActingVersion() == 2);
        std::uint32_t a = 0;
        std::uint32_t b = 0;
        CHECK(ReadField<OldAField>(item, &a) == CodecStatus::kOk);
        CHECK(a == 0x5555U);
        CHECK(ReadField<OldBField>(item, &b) == CodecStatus::kOk);
        CHECK(b == 0x6666U);

        std::uint64_t scalar = 0xDEADBEEFDEADBEEFULL;
        CHECK(ReadField<NewScalarField>(item, &scalar) == CodecStatus::kTruncated);
        CHECK(scalar == 0xDEADBEEFDEADBEEFULL);
        D100 decimal{321};
        CHECK(ReadDecimal<D100>(item, 16, 2, kDecimalDefault, &decimal) ==
              CodecStatus::kTruncated);
        CHECK(decimal.RawMantissa() == 321);
        std::string_view ascii{"keep"};
        CHECK(ReadFixedAscii(item, 16, 4, 2, &ascii) == CodecStatus::kTruncated);
        CHECK(ascii == "keep");
        std::uint32_t bits = 0x1357U;
        CHECK(ReadBitSetRaw<32>(item, 10, 2, kBitsDefault, &bits) ==
              CodecStatus::kTruncated);
        CHECK(bits == 0x1357U);

        CHECK(reader.Finish() == CodecStatus::kOk);
        CHECK(dec.Position() == total);
    }
}

// Nested group item-level evolution (outer -> inner -> leaf, i.e. two nested
// subgroups); acting_version must propagate down every level.
template <Endianness Order>
void TestNestedGroupEvolution() {
    constexpr std::uint16_t kOuterBlock = 8;
    constexpr std::uint16_t kInnerBlockV2 = 12;
    constexpr std::uint16_t kLeafBlock = 16;
    constexpr std::uint16_t kLeafCount = 2;
    std::array<std::byte, 160> buffer{};

    // Direction 1: v1 message (acting_version = 1) with garbage padding. Fields
    // with since_version = 1 must read real values at depth 2/3 (proving the
    // child inherited version 1, not 0), while since_version = 2 fields must
    // return defaults instead of garbage.
    {
        std::size_t pos = 0;
        WriteRawHeader<Order>(buffer, pos, kOuterBlock, 1);
        WriteRawScalar32<Order>(buffer, pos, 0x1001U);
        WriteRawScalar32<Order>(buffer, pos, 0xDDDDDDDDU);
        WriteRawHeader<Order>(buffer, pos, kInnerBlockV2, 1);
        WriteRawScalar32<Order>(buffer, pos, 0x2002U);
        WriteRawScalar32<Order>(buffer, pos, 0x11110001U);
        WriteRawScalar32<Order>(buffer, pos, 0xEEEEEEEEU);
        WriteRawHeader<Order>(buffer, pos, kLeafBlock, kLeafCount);
        for (std::uint16_t i = 0; i < kLeafCount; ++i) {
            WriteRawScalar32<Order>(buffer, pos,
                                    static_cast<std::uint32_t>(0x3003U + i));
            WriteRawScalar32<Order>(buffer, pos,
                                    static_cast<std::uint32_t>(0x22220003U + i));
            WriteGarbage(buffer, pos, kLeafBlock - 8);
        }
        const std::size_t total = pos;

        DecoderCursor<Order> dec{std::span<const std::byte>{buffer.data(), total}};
        NestedRepeatingGroupReader<Order> outer{
            dec, 0, te::sbe::kDefaultMaxGroupDepth,
            te::sbe::kDefaultMaxGroupCount, 1};
        CHECK(outer.Begin() == CodecStatus::kOk);
        FixedBlockReader<Order> outer_item;
        CHECK(outer.Next(&outer_item) == CodecStatus::kOk);
        CHECK(outer_item.ActingVersion() == 1);
        std::uint32_t oa = 0;
        CHECK(ReadField<OldAField>(outer_item, &oa) == CodecStatus::kOk);
        CHECK(oa == 0x1001U);
        std::uint32_t on = 0xDEADBEEFU;
        CHECK(ReadField<OuterNewField>(outer_item, &on) == CodecStatus::kOk);
        CHECK(on == kOuterNewDefault);

        NestedRepeatingGroupReader<Order> inner;
        CHECK(outer.EnterNestedGroup(&inner) == CodecStatus::kOk);
        CHECK(inner.Depth() == 2);
        FixedBlockReader<Order> inner_item;
        CHECK(inner.Next(&inner_item) == CodecStatus::kOk);
        CHECK(inner_item.ActingVersion() == 1);
        std::uint32_t ia = 0;
        CHECK(ReadField<OldAField>(inner_item, &ia) == CodecStatus::kOk);
        CHECK(ia == 0x2002U);
        std::uint32_t is1 = 0xDEADBEEFU;
        CHECK(ReadField<InnerSince1Field>(inner_item, &is1) == CodecStatus::kOk);
        CHECK(is1 == 0x11110001U);
        std::uint32_t in = 0xDEADBEEFU;
        CHECK(ReadField<InnerNewField>(inner_item, &in) == CodecStatus::kOk);
        CHECK(in == kInnerNewDefault);

        NestedRepeatingGroupReader<Order> leaf;
        CHECK(inner.EnterNestedGroup(&leaf) == CodecStatus::kOk);
        CHECK(leaf.Depth() == 3);
        for (std::uint16_t i = 0; i < kLeafCount; ++i) {
            FixedBlockReader<Order> leaf_item;
            CHECK(leaf.Next(&leaf_item) == CodecStatus::kOk);
            CHECK(leaf_item.ActingVersion() == 1);
            std::uint32_t la = 0;
            CHECK(ReadField<OldAField>(leaf_item, &la) == CodecStatus::kOk);
            CHECK(la == static_cast<std::uint32_t>(0x3003U + i));
            std::uint32_t ls1 = 0xDEADBEEFU;
            CHECK(ReadField<LeafSince1Field>(leaf_item, &ls1) == CodecStatus::kOk);
            CHECK(ls1 == static_cast<std::uint32_t>(0x22220003U + i));
            std::uint64_t ln = 0xDEADBEEFDEADBEEFULL;
            CHECK(ReadField<LeafNewField>(leaf_item, &ln) == CodecStatus::kOk);
            CHECK(ln == kLeafNewDefault);
        }
        CHECK(leaf.Finish() == CodecStatus::kOk);
        CHECK(inner.Finish() == CodecStatus::kOk);
        CHECK(outer.Finish() == CodecStatus::kOk);
        CHECK(dec.Position() == total);
    }

    // Direction 2: v2 nested data decoded with v1 schema at every level; old
    // fields and positions are exact across both nested depths, landing on the
    // marker after the outer group.
    {
        constexpr std::array<std::uint64_t, kLeafCount> kLeafExtras{
            0x1111222233334444ULL, 0x5555666677778888ULL};
        std::size_t pos = 0;
        WriteRawHeader<Order>(buffer, pos, kOuterBlock, 1);
        WriteRawScalar32<Order>(buffer, pos, 0x1001U);
        WriteRawScalar32<Order>(buffer, pos, 0xAAAA0001U);
        WriteRawHeader<Order>(buffer, pos, kInnerBlockV2, 1);
        WriteRawScalar32<Order>(buffer, pos, 0x2002U);
        WriteRawScalar32<Order>(buffer, pos, 0x11110001U);
        WriteRawScalar32<Order>(buffer, pos, 0xBBBB0002U);
        WriteRawHeader<Order>(buffer, pos, kLeafBlock, kLeafCount);
        for (std::uint16_t i = 0; i < kLeafCount; ++i) {
            WriteRawScalar32<Order>(buffer, pos,
                                    static_cast<std::uint32_t>(0x3003U + i));
            WriteRawScalar32<Order>(buffer, pos,
                                    static_cast<std::uint32_t>(0x22220003U + i));
            WriteRawScalar64<Order>(buffer, pos, kLeafExtras[i]);
        }
        const std::size_t group_total = pos;
        WriteRawScalar32<Order>(buffer, pos, 0xCAFEBABEU);
        const std::size_t total = pos;

        DecoderCursor<Order> dec{std::span<const std::byte>{buffer.data(), total}};
        NestedRepeatingGroupReader<Order> outer{
            dec, 0, te::sbe::kDefaultMaxGroupDepth,
            te::sbe::kDefaultMaxGroupCount, 2};
        CHECK(outer.Begin() == CodecStatus::kOk);
        FixedBlockReader<Order> outer_item;
        CHECK(outer.Next(&outer_item) == CodecStatus::kOk);
        CHECK(outer_item.ActingVersion() == 2);
        std::uint32_t oa = 0;
        CHECK(ReadField<OldAField>(outer_item, &oa) == CodecStatus::kOk);
        CHECK(oa == 0x1001U);
        std::uint32_t on = 0;
        CHECK(ReadField<OuterNewField>(outer_item, &on) == CodecStatus::kOk);
        CHECK(on == 0xAAAA0001U);

        NestedRepeatingGroupReader<Order> inner;
        CHECK(outer.EnterNestedGroup(&inner) == CodecStatus::kOk);
        FixedBlockReader<Order> inner_item;
        CHECK(inner.Next(&inner_item) == CodecStatus::kOk);
        CHECK(inner_item.ActingVersion() == 2);
        std::uint32_t ia = 0;
        CHECK(ReadField<OldAField>(inner_item, &ia) == CodecStatus::kOk);
        CHECK(ia == 0x2002U);
        std::uint32_t is1 = 0;
        CHECK(ReadField<InnerSince1Field>(inner_item, &is1) == CodecStatus::kOk);
        CHECK(is1 == 0x11110001U);
        std::uint32_t in = 0;
        CHECK(ReadField<InnerNewField>(inner_item, &in) == CodecStatus::kOk);
        CHECK(in == 0xBBBB0002U);

        NestedRepeatingGroupReader<Order> leaf;
        CHECK(inner.EnterNestedGroup(&leaf) == CodecStatus::kOk);
        CHECK(leaf.Depth() == 3);
        for (std::uint16_t i = 0; i < kLeafCount; ++i) {
            FixedBlockReader<Order> leaf_item;
            CHECK(leaf.Next(&leaf_item) == CodecStatus::kOk);
            CHECK(leaf_item.ActingVersion() == 2);
            std::uint32_t la = 0;
            CHECK(ReadField<OldAField>(leaf_item, &la) == CodecStatus::kOk);
            CHECK(la == static_cast<std::uint32_t>(0x3003U + i));
            std::uint32_t ls1 = 0;
            CHECK(ReadField<LeafSince1Field>(leaf_item, &ls1) == CodecStatus::kOk);
            CHECK(ls1 == static_cast<std::uint32_t>(0x22220003U + i));
            std::uint64_t ln = 0;
            CHECK(ReadField<LeafNewField>(leaf_item, &ln) == CodecStatus::kOk);
            CHECK(ln == kLeafExtras[i]);
        }
        CHECK(leaf.Finish() == CodecStatus::kOk);
        CHECK(inner.Finish() == CodecStatus::kOk);
        CHECK(outer.Finish() == CodecStatus::kOk);
        CHECK(dec.Position() == group_total);
        CHECK(dec.Remaining() == 4);
        CHECK(te::sbe::LoadUnaligned<std::uint32_t, Order>(dec.RemainingSpan().data()) ==
              0xCAFEBABEU);
    }

    // Direction 3: truncated v2 nested items (acting_version = 2) at depth 2 and
    // depth 3 must return kTruncated rather than a default, proving version
    // inheritance across both hops and the absence of a since_version > 0 exemption.
    {
        constexpr std::uint16_t kInnerTruncBlock = 8;
        constexpr std::uint16_t kLeafTruncBlock = 12;
        std::size_t pos = 0;
        WriteRawHeader<Order>(buffer, pos, kOuterBlock, 1);
        WriteRawScalar32<Order>(buffer, pos, 0x1001U);
        WriteRawScalar32<Order>(buffer, pos, 0xAAAA0001U);
        WriteRawHeader<Order>(buffer, pos, kInnerTruncBlock, 1);
        WriteRawScalar32<Order>(buffer, pos, 0x2002U);
        WriteRawScalar32<Order>(buffer, pos, 0x11110001U);
        WriteRawHeader<Order>(buffer, pos, kLeafTruncBlock, 1);
        WriteRawScalar32<Order>(buffer, pos, 0x3003U);
        WriteRawScalar32<Order>(buffer, pos, 0x22220003U);
        WriteRawScalar32<Order>(buffer, pos, 0xCCCCCCCCU);
        const std::size_t total = pos;

        DecoderCursor<Order> dec{std::span<const std::byte>{buffer.data(), total}};
        NestedRepeatingGroupReader<Order> outer{
            dec, 0, te::sbe::kDefaultMaxGroupDepth,
            te::sbe::kDefaultMaxGroupCount, 2};
        CHECK(outer.Begin() == CodecStatus::kOk);
        FixedBlockReader<Order> outer_item;
        CHECK(outer.Next(&outer_item) == CodecStatus::kOk);
        std::uint32_t oa = 0;
        CHECK(ReadField<OldAField>(outer_item, &oa) == CodecStatus::kOk);
        CHECK(oa == 0x1001U);
        std::uint32_t on = 0;
        CHECK(ReadField<OuterNewField>(outer_item, &on) == CodecStatus::kOk);
        CHECK(on == 0xAAAA0001U);

        NestedRepeatingGroupReader<Order> inner;
        CHECK(outer.EnterNestedGroup(&inner) == CodecStatus::kOk);
        FixedBlockReader<Order> inner_item;
        CHECK(inner.Next(&inner_item) == CodecStatus::kOk);
        CHECK(inner_item.ActingVersion() == 2);
        std::uint32_t ia = 0;
        CHECK(ReadField<OldAField>(inner_item, &ia) == CodecStatus::kOk);
        CHECK(ia == 0x2002U);
        std::uint32_t is1 = 0;
        CHECK(ReadField<InnerSince1Field>(inner_item, &is1) == CodecStatus::kOk);
        CHECK(is1 == 0x11110001U);
        std::uint32_t in = 0xDEADBEEFU;
        CHECK(ReadField<InnerNewField>(inner_item, &in) == CodecStatus::kTruncated);
        CHECK(in == 0xDEADBEEFU);

        NestedRepeatingGroupReader<Order> leaf;
        CHECK(inner.EnterNestedGroup(&leaf) == CodecStatus::kOk);
        FixedBlockReader<Order> leaf_item;
        CHECK(leaf.Next(&leaf_item) == CodecStatus::kOk);
        CHECK(leaf_item.ActingVersion() == 2);
        std::uint32_t la = 0;
        CHECK(ReadField<OldAField>(leaf_item, &la) == CodecStatus::kOk);
        CHECK(la == 0x3003U);
        std::uint32_t ls1 = 0;
        CHECK(ReadField<LeafSince1Field>(leaf_item, &ls1) == CodecStatus::kOk);
        CHECK(ls1 == 0x22220003U);
        std::uint64_t ln = 0xA5A5A5A5A5A5A5A5ULL;
        CHECK(ReadField<LeafNewField>(leaf_item, &ln) == CodecStatus::kTruncated);
        CHECK(ln == 0xA5A5A5A5A5A5A5A5ULL);

        CHECK(leaf.Finish() == CodecStatus::kOk);
        CHECK(inner.Finish() == CodecStatus::kOk);
        CHECK(outer.Finish() == CodecStatus::kOk);
        CHECK(dec.Position() == total);
    }
}

}  // namespace

int main() {
    TestV1MessageDecodedByV2Schema<Endianness::kLittle>();
    TestV1MessageDecodedByV2Schema<Endianness::kBig>();
    TestTruncatedV2FieldsReject<Endianness::kLittle>();
    TestTruncatedV2FieldsReject<Endianness::kBig>();
    TestV2MessageDecodedByV1Schema<Endianness::kLittle>();
    TestV2MessageDecodedByV1Schema<Endianness::kBig>();
    TestFlatGroupEvolution<Endianness::kLittle>();
    TestFlatGroupEvolution<Endianness::kBig>();
    TestNestedGroupEvolution<Endianness::kLittle>();
    TestNestedGroupEvolution<Endianness::kBig>();

    if (g_failures != 0) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    return 0;
}
