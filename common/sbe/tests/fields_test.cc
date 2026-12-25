#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <span>
#include <string_view>

#include <te/sbe/fields.h>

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
using te::sbe::FieldDesc;
using te::sbe::FixedBlockReader;
using te::sbe::FixedBlockWriter;
using te::sbe::MessageHeader;
using te::sbe::ReadDecimal;
using te::sbe::ReadField;
using te::sbe::ReadFixedAscii;
using te::sbe::RoundingMode;
using te::sbe::ScaledDecimal;
using te::sbe::WriteDecimal;
using te::sbe::WriteField;
using te::sbe::WriteFixedAscii;

constexpr std::byte kSentinel{0xA5};
constexpr std::size_t kSizeMax = std::numeric_limits<std::size_t>::max();

void CheckSentinelRange(const std::byte* data, std::size_t begin, std::size_t end) {
    for (std::size_t i = begin; i < end; ++i) {
        CHECK(data[i] == kSentinel);
    }
}

void TestFieldDescStatics() {
    using IntField = FieldDesc<8, std::int64_t>;
    using VersionedField = FieldDesc<4, std::uint16_t, 2, 777>;
    using FloatField = FieldDesc<16, float, 1, 1.25F>;
    using DoubleField = FieldDesc<24, double, 3, -2.5>;

    static_assert(IntField::kOffset == 8);
    static_assert(IntField::kSinceVersion == 0);
    static_assert(IntField::kSize == sizeof(std::int64_t));
    static_assert(IntField::kDefaultValue == std::int64_t{0});
    static_assert(std::is_same_v<IntField::ValueType, std::int64_t>);

    static_assert(VersionedField::kOffset == 4);
    static_assert(VersionedField::kSinceVersion == 2);
    static_assert(VersionedField::kSize == sizeof(std::uint16_t));
    static_assert(VersionedField::kDefaultValue == 777);
    static_assert(std::is_same_v<VersionedField::ValueType, std::uint16_t>);

    static_assert(FloatField::kSize == sizeof(float));
    static_assert(FloatField::kSinceVersion == 1);
    static_assert(FloatField::kDefaultValue == 1.25F);

    static_assert(DoubleField::kSize == sizeof(double));
    static_assert(DoubleField::kSinceVersion == 3);
    static_assert(DoubleField::kDefaultValue == -2.5);

    CHECK(IntField::kOffset == 8);
    CHECK(VersionedField::kDefaultValue == 777);
    CHECK(FloatField::kDefaultValue == 1.25F);
    CHECK(DoubleField::kDefaultValue == -2.5);
}

template <Endianness Order>
void TestFieldRoundTrip() {
    using IntField = FieldDesc<0, std::int32_t>;
    using U16Field = FieldDesc<4, std::uint16_t, 1, 0xABCD>;
    using FloatField = FieldDesc<6, float, 1, -3.5F>;
    using DoubleField = FieldDesc<10, double>;
    using TailField = FieldDesc<18, std::int64_t, 2, -1234567>;
    using OverflowField = FieldDesc<20, std::int64_t>;
    using FarVersionedField = FieldDesc<24, std::int64_t, 1, -99>;

    constexpr std::size_t kBlockLen = 26;
    std::array<std::byte, 64> buffer{};
    buffer.fill(kSentinel);
    const std::span<std::byte> block_span{buffer.data() + 3, kBlockLen};
    FixedBlockWriter<Order> writer{block_span};
    writer.ZeroFill();

    CHECK(WriteField<IntField>(writer, -987654321) == CodecStatus::kOk);
    CHECK(WriteField<U16Field>(writer, std::uint16_t{0x1234}) == CodecStatus::kOk);
    CHECK(WriteField<FloatField>(writer, 6.25F) == CodecStatus::kOk);
    CHECK(WriteField<DoubleField>(writer, -1234.5) == CodecStatus::kOk);
    CHECK(WriteField<TailField>(writer, std::int64_t{42}) == CodecStatus::kOk);
    CHECK(WriteField<OverflowField>(writer, std::int64_t{42}) ==
          CodecStatus::kOverflow);

    std::int32_t int_out = 0;
    std::uint16_t u16_out = 0;
    float float_out = 0.0F;
    double double_out = 0.0;
    std::int64_t tail_out = 0;
    std::int64_t far_out = 0;

    // Acting version 1: U16/Float present, Tail (since 2) still defaults even
    // though the underlying bytes hold a value.
    const FixedBlockReader<Order> reader_v1{block_span, 1};
    CHECK(ReadField<IntField>(reader_v1, &int_out) == CodecStatus::kOk);
    CHECK(int_out == -987654321);
    CHECK(ReadField<U16Field>(reader_v1, &u16_out) == CodecStatus::kOk);
    CHECK(u16_out == 0x1234);
    CHECK(ReadField<FloatField>(reader_v1, &float_out) == CodecStatus::kOk);
    CHECK(float_out == 6.25F);
    CHECK(ReadField<DoubleField>(reader_v1, &double_out) == CodecStatus::kOk);
    CHECK(double_out == -1234.5);
    tail_out = 99;
    CHECK(ReadField<TailField>(reader_v1, &tail_out) == CodecStatus::kOk);
    CHECK(tail_out == -1234567);
    far_out = 77;
    CHECK(ReadField<FarVersionedField>(reader_v1, &far_out) == CodecStatus::kTruncated);
    CHECK(far_out == 77);

    // Acting version 0: versioned fields return their defaults before bounds checks.
    const FixedBlockReader<Order> reader_v0{block_span, 0};
    u16_out = 0;
    float_out = 0.0F;
    CHECK(ReadField<U16Field>(reader_v0, &u16_out) == CodecStatus::kOk);
    CHECK(u16_out == 0xABCD);
    CHECK(ReadField<FloatField>(reader_v0, &float_out) == CodecStatus::kOk);
    CHECK(float_out == -3.5F);
    tail_out = 7;
    CHECK(ReadField<TailField>(reader_v0, &tail_out) == CodecStatus::kOk);
    CHECK(tail_out == -1234567);
    far_out = 7;
    CHECK(ReadField<FarVersionedField>(reader_v0, &far_out) == CodecStatus::kOk);
    CHECK(far_out == -99);
    CHECK(ReadField<IntField>(reader_v0, &int_out) == CodecStatus::kOk);
    CHECK(int_out == -987654321);

    // Acting version 2: tail field is present, far field is past acting_block_len.
    const FixedBlockReader<Order> reader_v2{block_span, 2};
    tail_out = 55;
    CHECK(ReadField<TailField>(reader_v2, &tail_out) == CodecStatus::kOk);
    CHECK(tail_out == 42);
    far_out = 55;
    CHECK(ReadField<FarVersionedField>(reader_v2, &far_out) == CodecStatus::kTruncated);
    CHECK(far_out == 55);
}

void TestFieldCursorAndEvolution() {
    using OldField = FieldDesc<0, std::int32_t>;
    using NewField = FieldDesc<4, std::int64_t, 1, -12345>;
    using FarField = FieldDesc<12, std::uint32_t, 0>;

    std::array<std::byte, 32> buffer{};
    buffer.fill(kSentinel);
    EncoderCursor<> enc{buffer};
    MessageHeader header{
        .block_length = 4,
        .template_id = 1,
        .schema_id = 2,
        .version = 1,
    };
    CHECK(enc.WriteHeader(header) == CodecStatus::kOk);
    CHECK(enc.EnterBlock(4, true) == CodecStatus::kOk);
    CHECK(WriteField<OldField>(enc, std::int32_t{-777}) == CodecStatus::kOk);
    CHECK(WriteField<NewField>(enc, std::int64_t{999}) == CodecStatus::kOverflow);
    CHECK(enc.FinishBlock() == CodecStatus::kOk);

    // Garbage after the v1 block must not leak into a v0 default.
    buffer[MessageHeader::kEncodedBytes + 4] = std::byte{0x5A};
    buffer[MessageHeader::kEncodedBytes + 5] = std::byte{0x6B};

    std::int32_t old_out = 0;
    std::int64_t new_out = 0;
    std::uint32_t far_out = 0;

    DecoderCursor<> dec{std::span<const std::byte>{buffer.data(), 12}};
    CHECK(ReadField<OldField>(dec, &old_out) == CodecStatus::kInvalidLength);
    MessageHeader decoded{};
    CHECK(dec.ReadHeader(&decoded) == CodecStatus::kOk);
    CHECK(dec.EnterBlock(decoded.block_length, decoded.version) == CodecStatus::kOk);

    CHECK(ReadField<OldField>(dec, &old_out) == CodecStatus::kOk);
    CHECK(old_out == -777);

    // acting_version 1 >= since_version 1 but offset past block -> kTruncated.
    new_out = 88;
    CHECK(ReadField<NewField>(dec, &new_out) == CodecStatus::kTruncated);
    CHECK(new_out == 88);

    // Even since_version 0 and offset 12 is past the 4-byte block -> kTruncated.
    CHECK(ReadField<FarField>(dec, &far_out) == CodecStatus::kTruncated);

    // Same block read with acting_version 0 returns default for versioned field.
    DecoderCursor<> dec_v0{std::span<const std::byte>{buffer.data(), 12}};
    CHECK(dec_v0.ReadHeader(&decoded) == CodecStatus::kOk);
    CHECK(dec_v0.EnterBlock(decoded.block_length, 0) == CodecStatus::kOk);
    new_out = 0;
    CHECK(ReadField<NewField>(dec_v0, &new_out) == CodecStatus::kOk);
    CHECK(new_out == -12345);
    CHECK(ReadField<OldField>(dec_v0, &old_out) == CodecStatus::kOk);
    CHECK(old_out == -777);
}

void TestFixedAsciiRead() {
    auto expect_read = [](std::string_view stored, std::string_view expected) {
        std::array<std::byte, 32> buffer{};
        for (std::size_t i = 0; i < stored.size(); ++i) {
            buffer[i] = static_cast<std::byte>(static_cast<unsigned char>(stored[i]));
        }
        const FixedBlockReader<> reader{
            std::span<const std::byte>{buffer.data(), stored.size()}, 0};
        std::string_view out{"sentinel"};
        CHECK(ReadFixedAscii(reader, 0, stored.size(), &out) == CodecStatus::kOk);
        CHECK(out == expected);
        if (!out.empty()) {
            CHECK(out.data() == reinterpret_cast<const char*>(buffer.data()));
        }
    };

    expect_read("A B", "A B");
    expect_read(" AB", " AB");
    expect_read("A B \0 ", "A B");
    expect_read("AB \0  ", "AB");
    expect_read("  AB  ", "  AB");
    expect_read("", "");
    expect_read("    ", "");
    expect_read(std::string_view{"\0\0\0", 3}, "");
    expect_read("ABCD", "ABCD");

    // Out-of-bounds reads return kTruncated and leave output untouched.
    std::array<std::byte, 16> buffer{};
    const FixedBlockReader<> reader{std::span<const std::byte>{buffer.data(), 4}, 0};
    std::string_view out{"keep"};
    CHECK(ReadFixedAscii(reader, 2, 4, &out) == CodecStatus::kTruncated);
    CHECK(out == "keep");
    CHECK(ReadFixedAscii(reader, 0, 5, &out) == CodecStatus::kTruncated);
    CHECK(out == "keep");
    CHECK(ReadFixedAscii(reader, kSizeMax, 1, &out) == CodecStatus::kTruncated);
    CHECK(out == "keep");
    CHECK(ReadFixedAscii(reader, 0, 0, nullptr) == CodecStatus::kInvalidLength);

    // Version check happens before bounds check: older acting version yields empty.
    const FixedBlockReader<> old_reader{std::span<const std::byte>{buffer.data(), 4}, 0};
    out = "keep";
    CHECK(ReadFixedAscii(old_reader, 100, 10, 1, &out) == CodecStatus::kOk);
    CHECK(out.empty());
    out = "keep";
    CHECK(ReadFixedAscii(old_reader, 100, 10, 0, &out) == CodecStatus::kTruncated);
    CHECK(out == "keep");
}

void TestFixedAsciiWrite() {
    std::array<std::byte, 16> buffer{};
    buffer.fill(kSentinel);
    FixedBlockWriter<> writer{std::span<std::byte>{buffer.data() + 2, 8}};

    CHECK(WriteFixedAscii(writer, 0, 4, "A B", ' ') == CodecStatus::kOk);
    std::string_view out;
    const FixedBlockReader<> reader{std::span<const std::byte>{buffer.data() + 2, 8}, 0};
    CHECK(ReadFixedAscii(reader, 0, 4, &out) == CodecStatus::kOk);
    CHECK(out == "A B");
    CHECK(buffer[2] == std::byte{'A'});
    CHECK(buffer[3] == std::byte{' '});
    CHECK(buffer[4] == std::byte{'B'});
    CHECK(buffer[5] == std::byte{' '});

    CHECK(WriteFixedAscii(writer, 4, 4, "XY") == CodecStatus::kOk);
    CHECK(buffer[6] == std::byte{'X'});
    CHECK(buffer[7] == std::byte{'Y'});
    CHECK(buffer[8] == std::byte{0});
    CHECK(buffer[9] == std::byte{0});

    // Overlong value rejects without writing anything.
    buffer.fill(kSentinel);
    CHECK(WriteFixedAscii(writer, 0, 4, "ABCDE") == CodecStatus::kOverflow);
    CheckSentinelRange(buffer.data(), 0, buffer.size());

    // Out-of-range offsets/lengths reject without writing anything.
    CHECK(WriteFixedAscii(writer, 6, 4, "ABCD") == CodecStatus::kOverflow);
    CHECK(WriteFixedAscii(writer, 5, 4, "") == CodecStatus::kOverflow);
    CHECK(WriteFixedAscii(writer, kSizeMax, 1, "A") == CodecStatus::kOverflow);
    CheckSentinelRange(buffer.data(), 0, buffer.size());

    // Zero length accepts empty value only.
    CHECK(WriteFixedAscii(writer, 8, 0, "") == CodecStatus::kOk);
    CHECK(WriteFixedAscii(writer, 8, 0, "A") == CodecStatus::kOverflow);

    // Cursor round-trip and out-of-block rejection.
    std::array<std::byte, 32> msg{};
    EncoderCursor<> enc{msg};
    const MessageHeader header{
        .block_length = 6,
        .template_id = 1,
        .schema_id = 1,
        .version = 0,
    };
    CHECK(WriteFixedAscii(enc, 0, 4, "A B") == CodecStatus::kInvalidLength);
    CHECK(enc.WriteHeader(header) == CodecStatus::kOk);
    CHECK(enc.EnterBlock(6, true) == CodecStatus::kOk);
    CHECK(WriteFixedAscii(enc, 0, 4, "A B", ' ') == CodecStatus::kOk);
    CHECK(WriteFixedAscii(enc, 4, 2, "Z") == CodecStatus::kOk);
    CHECK(enc.FinishBlock() == CodecStatus::kOk);

    DecoderCursor<> dec{std::span<const std::byte>{msg.data(), 14}};
    MessageHeader decoded{};
    CHECK(dec.ReadHeader(&decoded) == CodecStatus::kOk);
    std::string_view before;
    CHECK(ReadFixedAscii(dec, 0, 4, &before) == CodecStatus::kInvalidLength);
    CHECK(dec.EnterBlock(decoded.block_length, decoded.version) == CodecStatus::kOk);
    CHECK(ReadFixedAscii(dec, 0, 4, &before) == CodecStatus::kOk);
    CHECK(before == "A B");
    std::string_view after;
    CHECK(ReadFixedAscii(dec, 4, 2, &after) == CodecStatus::kOk);
    CHECK(after == "Z");
    std::string_view versioned{"keep"};
    CHECK(ReadFixedAscii(dec, 4, 2, 1, &versioned) == CodecStatus::kOk);
    CHECK(versioned.empty());
}

void TestScaledDecimalBasics() {
    using D100 = ScaledDecimal<100>;
    using D10000 = ScaledDecimal<10000>;

    static_assert(D100::kScale == 100);
    static_assert(D100::ScaleFactor() == 100);
    static_assert(D10000::kScale == 10000);
    static_assert(D10000::ScaleFactor() == 10000);

    constexpr D100 zero{};
    static_assert(zero.RawMantissa() == 0);
    static_assert(D100{12345}.RawMantissa() == 12345);
    static_assert(D100{12345} == D100{12345});
    static_assert(D100{12345} > D100{12344});
    static_assert(D100{-5} < D100{5});

    CHECK(D100{125}.ToDouble() == 1.25);
    CHECK(D100{-250}.ToDouble() == -2.5);
    CHECK(D10000{12500}.ToDouble() == 1.25);
    CHECK(D10000{-7500}.ToDouble() == -0.75);

    D100 d{};
    CHECK(D100::FromInt(42, &d) == CodecStatus::kOk);
    CHECK(d.RawMantissa() == 4200);
    CHECK(D100::FromInt(-7, &d) == CodecStatus::kOk);
    CHECK(d.RawMantissa() == -700);
    CHECK(D100::FromInt(0, &d) == CodecStatus::kOk);
    CHECK(d.RawMantissa() == 0);

    constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
    constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();

    CHECK(D100::FromInt(92233720368547758, &d) == CodecStatus::kOk);
    CHECK(d.RawMantissa() == 9223372036854775800);
    d = D100{777};
    CHECK(D100::FromInt(92233720368547759, &d) == CodecStatus::kOverflow);
    CHECK(d.RawMantissa() == 777);
    CHECK(D100::FromInt(kMax, &d) == CodecStatus::kOverflow);
    CHECK(d.RawMantissa() == 777);
    CHECK(D100::FromInt(-92233720368547758, &d) == CodecStatus::kOk);
    CHECK(d.RawMantissa() == -9223372036854775800);
    d = D100{777};
    CHECK(D100::FromInt(-92233720368547759, &d) == CodecStatus::kOverflow);
    CHECK(d.RawMantissa() == 777);
    CHECK(D100::FromInt(kMin, &d) == CodecStatus::kOverflow);
    CHECK(d.RawMantissa() == 777);

    D10000 dw{0};
    CHECK(D10000::FromInt(123457, &dw) == CodecStatus::kOk);
    CHECK(dw.RawMantissa() == 1234570000);
    CHECK(D10000::FromInt(922337203685477, &dw) == CodecStatus::kOk);
    CHECK(dw.RawMantissa() == 9223372036854770000);
    dw = D10000{555};
    CHECK(D10000::FromInt(922337203685478, &dw) == CodecStatus::kOverflow);
    CHECK(dw.RawMantissa() == 555);
    CHECK(D10000::FromInt(kMax, &dw) == CodecStatus::kOverflow);
    CHECK(dw.RawMantissa() == 555);
    CHECK(D10000::FromInt(-922337203685477, &dw) == CodecStatus::kOk);
    CHECK(dw.RawMantissa() == -9223372036854770000);
    dw = D10000{555};
    CHECK(D10000::FromInt(-922337203685478, &dw) == CodecStatus::kOverflow);
    CHECK(dw.RawMantissa() == 555);
    CHECK(D10000::FromInt(kMin, &dw) == CodecStatus::kOverflow);
    CHECK(dw.RawMantissa() == 555);
}

void TestScaledDecimalAddSub() {
    using D100 = ScaledDecimal<100>;

    constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
    constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();

    const D100 a{123};
    const D100 b{456};
    D100 out{9999};
    CHECK(a.CheckedAdd(b, &out) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == 579);
    CHECK(a.CheckedSub(b, &out) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == -333);
    CHECK(D100{-500}.CheckedAdd(D100{500}, &out) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == 0);
    CHECK(a.CheckedAdd(D100{0}, &out) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == 123);

    const D100 max{kMax};
    const D100 min{kMin};
    const D100 one{1};
    const D100 neg_one{-1};

    out = D100{4242};
    CHECK(max.CheckedAdd(one, &out) == CodecStatus::kOverflow);
    CHECK(out.RawMantissa() == 4242);
    CHECK(min.CheckedAdd(neg_one, &out) == CodecStatus::kOverflow);
    CHECK(out.RawMantissa() == 4242);
    CHECK(min.CheckedSub(one, &out) == CodecStatus::kOverflow);
    CHECK(out.RawMantissa() == 4242);
    CHECK(max.CheckedSub(neg_one, &out) == CodecStatus::kOverflow);
    CHECK(out.RawMantissa() == 4242);

    CHECK(max.CheckedAdd(neg_one, &out) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == kMax - 1);
    CHECK(min.CheckedAdd(one, &out) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == kMin + 1);
    CHECK(min.CheckedSub(neg_one, &out) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == kMin + 1);
    CHECK(max.CheckedSub(one, &out) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == kMax - 1);

    CHECK(a.CheckedAdd(b, nullptr) == CodecStatus::kInvalidLength);
    CHECK(a.CheckedSub(b, nullptr) == CodecStatus::kInvalidLength);

    CHECK((a + b).RawMantissa() == 579);
    CHECK((a - b).RawMantissa() == -333);
    CHECK((max + one).RawMantissa() == kMax);
    CHECK((min - one).RawMantissa() == kMin);
}

void TestScaledDecimalMul() {
    using D100 = ScaledDecimal<100>;
    using D10000 = ScaledDecimal<10000>;

    constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
    constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
    constexpr auto kTrunc = RoundingMode::kTruncateTowardZero;
    constexpr auto kHalf = RoundingMode::kRoundHalfAwayFromZero;

    D100 out{999};

    CHECK(D100{500}.CheckedMul(D100{300}, &out) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == 1500);
    CHECK(D100{-500}.CheckedMul(D100{300}, &out) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == -1500);
    CHECK(D100{0}.CheckedMul(D100{12345}, &out) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == 0);

    // 250 * 3 / 100 = 7.5
    CHECK(D100{250}.CheckedMul(D100{3}, &out) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == 7);
    CHECK(D100{250}.CheckedMul(D100{3}, &out, kHalf) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == 8);
    CHECK(D100{-250}.CheckedMul(D100{3}, &out) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == -7);
    CHECK(D100{-250}.CheckedMul(D100{3}, &out, kHalf) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == -8);
    CHECK(D100{250}.CheckedMul(D100{-3}, &out, kHalf) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == -8);
    CHECK(D100{-250}.CheckedMul(D100{-3}, &out, kHalf) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == 8);

    // Less than half rounds toward zero even in half-away mode.
    CHECK(D100{1}.CheckedMul(D100{149}, &out) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == 1);
    CHECK(D100{1}.CheckedMul(D100{149}, &out, kHalf) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == 1);
    CHECK(D100{-1}.CheckedMul(D100{149}, &out, kHalf) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == -1);

    // Scale 10000: 1 * 15000 / 10000 = 1.5
    D10000 out_w{999};
    CHECK(D10000{1}.CheckedMul(D10000{15000}, &out_w) == CodecStatus::kOk);
    CHECK(out_w.RawMantissa() == 1);
    CHECK(D10000{1}.CheckedMul(D10000{15000}, &out_w, kHalf) == CodecStatus::kOk);
    CHECK(out_w.RawMantissa() == 2);
    CHECK(D10000{-1}.CheckedMul(D10000{15000}, &out_w, kHalf) == CodecStatus::kOk);
    CHECK(out_w.RawMantissa() == -2);

    // Large operands whose product exceeds int64 but fits int128.
    CHECK(D10000{kMax}.CheckedMul(D10000{10000}, &out_w) == CodecStatus::kOk);
    CHECK(out_w.RawMantissa() == kMax);
    CHECK(D10000{kMin}.CheckedMul(D10000{10000}, &out_w) == CodecStatus::kOk);
    CHECK(out_w.RawMantissa() == kMin);
    CHECK(D10000{kMax}.CheckedMul(D10000{1}, &out_w, kTrunc) == CodecStatus::kOk);
    CHECK(out_w.RawMantissa() == 922337203685477);
    CHECK(D10000{kMax}.CheckedMul(D10000{1}, &out_w, kHalf) == CodecStatus::kOk);
    CHECK(out_w.RawMantissa() == 922337203685478);
    CHECK(D10000{3000000000}.CheckedMul(D10000{4000000000}, &out_w) ==
          CodecStatus::kOk);
    CHECK(out_w.RawMantissa() == 1200000000000000);

    // Results outside int64 range return kOverflow and keep output untouched.
    out = D100{4242};
    CHECK(D100{kMax}.CheckedMul(D100{200}, &out) == CodecStatus::kOverflow);
    CHECK(out.RawMantissa() == 4242);
    CHECK(D100{kMax}.CheckedMul(D100{-200}, &out) == CodecStatus::kOverflow);
    CHECK(out.RawMantissa() == 4242);
    CHECK(D100{kMin}.CheckedMul(D100{200}, &out) == CodecStatus::kOverflow);
    CHECK(out.RawMantissa() == 4242);
    CHECK(D100{kMin}.CheckedMul(D100{100}, &out) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == kMin);
    CHECK(D100{kMax}.CheckedMul(D100{100}, &out) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == kMax);

    CHECK(D100{1}.CheckedMul(D100{1}, nullptr) == CodecStatus::kInvalidLength);
}

void TestScaledDecimalDiv() {
    using D100 = ScaledDecimal<100>;
    using D10000 = ScaledDecimal<10000>;

    constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
    constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
    constexpr auto kHalf = RoundingMode::kRoundHalfAwayFromZero;

    D100 out{999};

    CHECK(D100{1500}.CheckedDiv(D100{200}, &out) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == 750);
    CHECK(D100{-1500}.CheckedDiv(D100{200}, &out) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == -750);
    CHECK(D100{1500}.CheckedDiv(D100{-200}, &out) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == -750);
    CHECK(D100{-1500}.CheckedDiv(D100{-200}, &out) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == 750);

    // 1 / 8 = 0.125 -> mantissa 12.5
    CHECK(D100{1}.CheckedDiv(D100{8}, &out) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == 12);
    CHECK(D100{1}.CheckedDiv(D100{8}, &out, kHalf) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == 13);
    CHECK(D100{-1}.CheckedDiv(D100{8}, &out) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == -12);
    CHECK(D100{-1}.CheckedDiv(D100{8}, &out, kHalf) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == -13);
    CHECK(D100{1}.CheckedDiv(D100{-8}, &out, kHalf) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == -13);
    CHECK(D100{-1}.CheckedDiv(D100{-8}, &out, kHalf) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == 13);

    // Non-half remainder: 1000 / 3 = 333.33
    CHECK(D100{10}.CheckedDiv(D100{3}, &out, kHalf) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == 333);
    CHECK(D100{-10}.CheckedDiv(D100{3}, &out, kHalf) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == -333);

    D10000 out_w{999};
    CHECK(D10000{3}.CheckedDiv(D10000{2}, &out_w) == CodecStatus::kOk);
    CHECK(out_w.RawMantissa() == 15000);
    CHECK(D10000{1}.CheckedDiv(D10000{20000}, &out_w, kHalf) == CodecStatus::kOk);
    CHECK(out_w.RawMantissa() == 1);

    // Divide by zero returns kDivideByZero and leaves output untouched.
    out = D100{4242};
    CHECK(D100{100}.CheckedDiv(D100{0}, &out) == CodecStatus::kDivideByZero);
    CHECK(out.RawMantissa() == 4242);
    CHECK(D100{0}.CheckedDiv(D100{0}, &out) == CodecStatus::kDivideByZero);
    CHECK(out.RawMantissa() == 4242);
    out_w = D10000{4242};
    CHECK(D10000{100}.CheckedDiv(D10000{0}, &out_w) == CodecStatus::kDivideByZero);
    CHECK(out_w.RawMantissa() == 4242);

    // Large numerators (a * Scale in int128) and exact large quotients.
    CHECK(D100{kMax}.CheckedDiv(D100{100}, &out) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == kMax);
    CHECK(D100{kMin}.CheckedDiv(D100{100}, &out) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == kMin);
    CHECK(D100{kMax}.CheckedDiv(D100{kMax}, &out, kHalf) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == 100);
    CHECK(D100{kMin}.CheckedDiv(D100{kMin}, &out) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == 100);
    CHECK(D100{kMax}.CheckedDiv(D100{-kMax}, &out) == CodecStatus::kOk);
    CHECK(out.RawMantissa() == -100);
    CHECK(D10000{kMax}.CheckedDiv(D10000{kMax}, &out_w) == CodecStatus::kOk);
    CHECK(out_w.RawMantissa() == 10000);
    CHECK(D10000{kMin}.CheckedDiv(D10000{kMin}, &out_w) == CodecStatus::kOk);
    CHECK(out_w.RawMantissa() == 10000);

    // Quotient outside int64 range returns kOverflow and keeps output untouched.
    out = D100{4242};
    CHECK(D100{kMax}.CheckedDiv(D100{1}, &out) == CodecStatus::kOverflow);
    CHECK(out.RawMantissa() == 4242);
    CHECK(D100{kMin}.CheckedDiv(D100{1}, &out) == CodecStatus::kOverflow);
    CHECK(out.RawMantissa() == 4242);
    CHECK(D100{kMin}.CheckedDiv(D100{-1}, &out) == CodecStatus::kOverflow);
    CHECK(out.RawMantissa() == 4242);
    CHECK(D100{kMax}.CheckedDiv(D100{-50}, &out) == CodecStatus::kOverflow);
    CHECK(out.RawMantissa() == 4242);

    // Rounding carry past INT64_MAX / INT64_MIN and extreme-denominator checks.
    using D1 = ScaledDecimal<1>;
    using D2 = ScaledDecimal<2>;
    constexpr auto kTrunc = RoundingMode::kTruncateTowardZero;
    D1 d1_out{77};
    CHECK(D1{kMax}.CheckedDiv(D1{kMin}, &d1_out, kHalf) == CodecStatus::kOk);
    CHECK(d1_out.RawMantissa() == -1);
    d1_out = D1{77};
    CHECK(D1{kMin}.CheckedDiv(D1{-1}, &d1_out) == CodecStatus::kOverflow);
    CHECK(d1_out.RawMantissa() == 77);
    CHECK(D100{kMin}.CheckedDiv(D100{-100}, &out) == CodecStatus::kOverflow);
    CHECK(D100{kMin}.CheckedMul(D100{-100}, &out) == CodecStatus::kOverflow);
    CHECK(D10000{-1}.CheckedDiv(D10000{20000}, &out_w, kHalf) == CodecStatus::kOk);
    CHECK(out_w.RawMantissa() == -1);
    CHECK(D10000{1}.CheckedDiv(D10000{-20000}, &out_w, kHalf) == CodecStatus::kOk);
    CHECK(out_w.RawMantissa() == -1);

    D2 d2_out{77};
    CHECK(D2{4294967295LL}.CheckedMul(D2{4294967297LL}, &d2_out, kTrunc) == CodecStatus::kOk);
    CHECK(d2_out.RawMantissa() == kMax);
    CHECK(D2{4294967295LL}.CheckedMul(D2{4294967297LL}, &d2_out, kHalf) == CodecStatus::kOverflow);
    CHECK(d2_out.RawMantissa() == kMax);
    CHECK(D2{-274177LL}.CheckedMul(D2{67280421310721LL}, &d2_out, kTrunc) == CodecStatus::kOk);
    CHECK(d2_out.RawMantissa() == kMin);
    CHECK(D2{-274177LL}.CheckedMul(D2{67280421310721LL}, &d2_out, kHalf) == CodecStatus::kOverflow);
    CHECK(d2_out.RawMantissa() == kMin);

    CHECK(D100{1}.CheckedDiv(D100{1}, nullptr) == CodecStatus::kInvalidLength);
}

template <Endianness Order>
void TestScaledDecimalCodec() {
    using D100 = ScaledDecimal<100>;
    using D10000 = ScaledDecimal<10000>;

    constexpr std::size_t kBlockLen = 16;
    std::array<std::byte, 32> buffer{};
    buffer.fill(kSentinel);
    FixedBlockWriter<Order> writer{
        std::span<std::byte>{buffer.data() + 1, kBlockLen}};
    writer.ZeroFill();

    CHECK(WriteDecimal(writer, 0, D100{-12345}) == CodecStatus::kOk);
    CHECK(WriteDecimal(writer, 8, D10000{9876543210}) == CodecStatus::kOk);

    const FixedBlockReader<Order> reader{
        std::span<const std::byte>{buffer.data() + 1, kBlockLen}, 2};
    D100 d100{0};
    D10000 d10000{0};
    CHECK(ReadDecimal(reader, 0, &d100) == CodecStatus::kOk);
    CHECK(d100.RawMantissa() == -12345);
    CHECK(ReadDecimal(reader, 8, &d10000) == CodecStatus::kOk);
    CHECK(d10000.RawMantissa() == 9876543210);
    CHECK(ReadDecimal(reader, 12, &d10000) == CodecStatus::kTruncated);
    CHECK(d10000.RawMantissa() == 9876543210);

    // Version gate: since_version 3 > acting_version 2 returns default.
    D10000 gated{0};
    CHECK(ReadDecimal(reader, 8, 3, D10000{-55}, &gated) == CodecStatus::kOk);
    CHECK(gated.RawMantissa() == -55);
    CHECK(ReadDecimal(reader, 8, 2, D10000{-55}, &gated) == CodecStatus::kOk);
    CHECK(gated.RawMantissa() == 9876543210);

    // Cursor round-trip.
    std::array<std::byte, 64> msg{};
    EncoderCursor<Order> enc{msg};
    const MessageHeader header{
        .block_length = static_cast<std::uint16_t>(kBlockLen),
        .template_id = 7,
        .schema_id = 8,
        .version = 2,
    };
    CHECK(WriteDecimal(enc, 0, D100{1}) == CodecStatus::kInvalidLength);
    CHECK(enc.WriteHeader(header) == CodecStatus::kOk);
    CHECK(enc.EnterBlock(kBlockLen, true) == CodecStatus::kOk);
    CHECK(WriteDecimal(enc, 0, D100{-777}) == CodecStatus::kOk);
    CHECK(WriteDecimal(enc, 8, D10000{555555}) == CodecStatus::kOk);
    CHECK(enc.FinishBlock() == CodecStatus::kOk);

    DecoderCursor<Order> dec{
        std::span<const std::byte>{msg.data(), MessageHeader::kEncodedBytes + kBlockLen}};
    MessageHeader decoded{};
    CHECK(dec.ReadHeader(&decoded) == CodecStatus::kOk);
    D100 cursor_out{0};
    CHECK(ReadDecimal(dec, 0, &cursor_out) == CodecStatus::kInvalidLength);
    CHECK(dec.EnterBlock(decoded.block_length, decoded.version) == CodecStatus::kOk);
    CHECK(ReadDecimal(dec, 0, &cursor_out) == CodecStatus::kOk);
    CHECK(cursor_out.RawMantissa() == -777);
    D10000 cursor_out_w{0};
    CHECK(ReadDecimal(dec, 8, &cursor_out_w) == CodecStatus::kOk);
    CHECK(cursor_out_w.RawMantissa() == 555555);
    CHECK(ReadDecimal(dec, 8, 3, D10000{-91}, &cursor_out_w) == CodecStatus::kOk);
    CHECK(cursor_out_w.RawMantissa() == -91);
}

}  // namespace

int main() {
    TestFieldDescStatics();
    TestFieldRoundTrip<Endianness::kLittle>();
    TestFieldRoundTrip<Endianness::kBig>();
    TestFieldCursorAndEvolution();
    TestFixedAsciiRead();
    TestFixedAsciiWrite();
    TestScaledDecimalBasics();
    TestScaledDecimalAddSub();
    TestScaledDecimalMul();
    TestScaledDecimalDiv();
    TestScaledDecimalCodec<Endianness::kLittle>();
    TestScaledDecimalCodec<Endianness::kBig>();

    if (g_failures != 0) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    return 0;
}
