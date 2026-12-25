#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <span>
#include <string_view>

#include <te/sbe/batch_frame.h>
#include <te/sbe/bit_set.h>
#include <te/sbe/crc32c.h>
#include <te/sbe/endian.h>
#include <te/sbe/envelope.h>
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

using te::sbe::BatchFrameReader;
using te::sbe::BatchFrameWriter;
using te::sbe::BitSetView;
using te::sbe::CodecStatus;
using te::sbe::ComputeCrc32c;
using te::sbe::ConstBitSetView;
using te::sbe::Crc32cFinalize;
using te::sbe::Crc32cInit;
using te::sbe::Crc32cUpdate;
using te::sbe::DecoderCursor;
using te::sbe::DecodeMessageHeader;
using te::sbe::EncodeGroupHeader;
using te::sbe::Endianness;
using te::sbe::EnvelopeCodec;
using te::sbe::EnvelopeFrame;
using te::sbe::EnvelopeHeader;
using te::sbe::FixedBlockReader;
using te::sbe::FlatRepeatingGroupReader;
using te::sbe::GroupHeader;
using te::sbe::kDefaultMaxEnvelopePayloadBytes;
using te::sbe::kDefaultMaxGroupCount;
using te::sbe::kDefaultMaxGroupDepth;
using te::sbe::kDefaultMaxVarDataLength;
using te::sbe::MessageHeader;
using te::sbe::NestedRepeatingGroupReader;
using te::sbe::ReadBitSet;
using te::sbe::ReadFixedAscii;
using te::sbe::StoreUnaligned;
using te::sbe::ValidateMessageHeader;
using te::sbe::ValidateSchemaId;
using te::sbe::VarDataReader16;
using te::sbe::VarDataReader32;

constexpr std::uint64_t kIterations = 1000000ULL;
constexpr std::size_t kBufferSize = 256;
constexpr std::uint16_t kExpectedSchema = 0x0203;
constexpr std::uint16_t kExpectedTemplate = 0x0102;

constexpr std::size_t kStatusCount =
    static_cast<std::size_t>(CodecStatus::kDivideByZero) + 1U;

std::uint64_t g_status_counts[kStatusCount] = {};
std::uint64_t g_sink_accum = 0;
volatile std::uint64_t g_sink_observe = 0;

inline void Record(CodecStatus status) noexcept {
    ++g_status_counts[static_cast<unsigned>(status)];
    g_sink_accum ^= static_cast<std::uint64_t>(static_cast<unsigned>(status)) *
                    0x9E3779B97F4A7C15ULL;
}

inline void SinkBits(std::uint32_t bits) noexcept {
    g_sink_accum = std::rotr(g_sink_accum, 7) ^ static_cast<std::uint64_t>(bits);
}

inline void SinkBits(std::uint64_t bits) noexcept {
    g_sink_accum = std::rotr(g_sink_accum, 11) ^ bits;
}

inline void SinkBytes(std::span<const std::byte> bytes) noexcept {
    std::uint64_t h = static_cast<std::uint64_t>(bytes.size()) * 0x100000001B3ULL;
    const std::size_t limit = bytes.size() < 8U ? bytes.size() : 8U;
    for (std::size_t i = 0; i < limit; ++i) {
        h = (h ^ static_cast<std::uint64_t>(std::to_integer<unsigned>(bytes[i]))) *
            0x100000001B3ULL;
    }
    SinkBits(h);
}

inline void SinkString(std::string_view text) noexcept {
    if (text.empty()) {
        return;
    }
    SinkBytes(std::span<const std::byte>{
        reinterpret_cast<const std::byte*>(text.data()), text.size()});
}

void FlipRandomBit(struct Rng& rng, std::byte* data, std::size_t size) noexcept;

struct Rng {
    std::uint64_t state;

    [[nodiscard]] std::uint64_t Next() noexcept {
        state += 0x9E3779B97F4A7C15ULL;
        std::uint64_t z = state;
        z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31U);
    }

    [[nodiscard]] std::size_t BelowSize(std::size_t bound) noexcept {
        if (bound == 0U) {
            return 0U;
        }
        return static_cast<std::size_t>(Next() % static_cast<std::uint64_t>(bound));
    }

    [[nodiscard]] std::uint32_t Below32(std::uint32_t bound) noexcept {
        if (bound == 0U) {
            return 0U;
        }
        return static_cast<std::uint32_t>(Next() %
                                          static_cast<std::uint64_t>(bound));
    }
};

void FlipRandomBit(Rng& rng, std::byte* data, std::size_t size) noexcept {
    if (size == 0U) {
        return;
    }
    const std::size_t index = rng.BelowSize(size);
    const unsigned mask = 1U << rng.Below32(8U);
    data[index] = static_cast<std::byte>(
        std::to_integer<unsigned>(data[index]) ^ mask);
}

void FillRandom(Rng& rng, std::byte* dst, std::size_t size) noexcept {
    std::size_t i = 0;
    while (i + 8U <= size) {
        const std::uint64_t word = rng.Next();
        const std::array<std::byte, 8> bytes{
            static_cast<std::byte>(word & 0xFFU),
            static_cast<std::byte>((word >> 8U) & 0xFFU),
            static_cast<std::byte>((word >> 16U) & 0xFFU),
            static_cast<std::byte>((word >> 24U) & 0xFFU),
            static_cast<std::byte>((word >> 32U) & 0xFFU),
            static_cast<std::byte>((word >> 40U) & 0xFFU),
            static_cast<std::byte>((word >> 48U) & 0xFFU),
            static_cast<std::byte>((word >> 56U) & 0xFFU)};
        for (std::size_t k = 0; k < 8U; ++k) {
            dst[i + k] = bytes[k];
        }
        i += 8U;
    }
    if (i < size) {
        std::uint64_t word = rng.Next();
        while (i < size) {
            dst[i] = static_cast<std::byte>(word & 0xFFU);
            word >>= 8U;
            ++i;
        }
    }
}

template <Endianness Order>
void DecodeFixedBlock(const DecoderCursor<Order>& cursor) {
    std::uint32_t u32 = 0;
    std::uint16_t u16 = 0;
    std::uint64_t u64 = 0;
    float f = 0.0F;
    double d = 0.0;

    Record(cursor.template ReadScalar<std::uint32_t>(0, 0U, 0U, &u32));
    SinkBits(u32);
    Record(cursor.template ReadScalar<std::uint16_t>(4, 1U, std::uint16_t{0}, &u16));
    SinkBits(static_cast<std::uint32_t>(u16));
    Record(cursor.template ReadScalar<float>(8, 0U, 0.0F, &f));
    SinkBits(std::bit_cast<std::uint32_t>(f));
    Record(cursor.template ReadScalar<double>(16, 2U, 0.0, &d));
    SinkBits(std::bit_cast<std::uint64_t>(d));
    Record(cursor.template ReadScalar<std::uint64_t>(24, 3U, std::uint64_t{0}, &u64));
    SinkBits(u64);

    std::string_view ascii{};
    Record(ReadFixedAscii<Order>(cursor, 20, 8, 1U, &ascii));
    SinkString(ascii);

    ConstBitSetView<16, Order> bits{};
    const CodecStatus bit_status = ReadBitSet<16, Order>(cursor, 0, &bits);
    Record(bit_status);
    if (bit_status == CodecStatus::kOk) {
        bool bit = false;
        Record(bits.TryTest(3, &bit));
        SinkBits(static_cast<std::uint32_t>(bit ? 1U : 0U));
        SinkBits(static_cast<std::uint32_t>(bits.Raw()));
    }

    ConstBitSetView<64, Order> wide_bits{};
    const CodecStatus wide_status =
        ConstBitSetView<64, Order>::TryCreate(cursor.CurrentBlock().Bytes(), &wide_bits);
    Record(wide_status);
    if (wide_status == CodecStatus::kOk) {
        bool bit = false;
        Record(wide_bits.TryTest(63, &bit));
        SinkBits(static_cast<std::uint32_t>(bit ? 1U : 0U));
    }

    std::span<const std::byte> raw{};
    const CodecStatus raw_status = cursor.ReadBytes(0, 8, &raw);
    Record(raw_status);
    if (raw_status == CodecStatus::kOk) {
        SinkBytes(raw);
    }
}

template <Endianness Order>
void DecodeFull(std::span<const std::byte> bytes, std::uint16_t expected_schema,
                std::uint16_t expected_template) {
    MessageHeader direct{};
    Record(DecodeMessageHeader<Order>(bytes, &direct));
    Record(ValidateSchemaId(direct, expected_schema));
    Record(ValidateMessageHeader(direct, expected_schema, expected_template));

    DecoderCursor<Order> cursor{bytes};
    MessageHeader header{};
    const CodecStatus header_status = cursor.ReadHeader(&header);
    Record(header_status);
    if (header_status != CodecStatus::kOk) {
        return;
    }

    Record(ValidateSchemaId(header, expected_schema));
    Record(ValidateMessageHeader(header, expected_schema, expected_template));

    const CodecStatus block_status =
        cursor.EnterBlock(header.block_length, header.version);
    Record(block_status);
    if (block_status == CodecStatus::kOk) {
        DecodeFixedBlock<Order>(cursor);
        Record(cursor.FinishBlock());
    }
    if (cursor.IsInBlock()) {
        return;
    }

    {
        std::span<const std::byte> payload{};
        const CodecStatus status = VarDataReader16<Order>::Read(cursor, &payload, 64U);
        Record(status);
        if (status == CodecStatus::kOk) {
            SinkBytes(payload);
        }
    }
    {
        std::span<const std::byte> payload{};
        const CodecStatus status = VarDataReader32<Order>::Read(cursor, &payload, 64U);
        Record(status);
        if (status == CodecStatus::kOk) {
            SinkBytes(payload);
        }
    }

    {
        FlatRepeatingGroupReader<Order> group{cursor, kDefaultMaxGroupCount,
                                              header.version};
        const CodecStatus begin_status = group.Begin();
        Record(begin_status);
        if (begin_status == CodecStatus::kOk) {
            FixedBlockReader<Order> item{};
            for (int i = 0; i < 2; ++i) {
                const CodecStatus next_status = group.Next(&item);
                Record(next_status);
                if (next_status != CodecStatus::kOk) {
                    break;
                }
                SinkBytes(item.Bytes());
            }
            Record(group.Finish());
        }
    }

    if (!cursor.IsInBlock()) {
        NestedRepeatingGroupReader<Order> group{
            cursor, 0U, kDefaultMaxGroupDepth, kDefaultMaxGroupCount, header.version};
        const CodecStatus begin_status = group.Begin();
        Record(begin_status);
        if (begin_status == CodecStatus::kOk) {
            FixedBlockReader<Order> item{};
            for (int i = 0; i < 2; ++i) {
                const CodecStatus next_status = group.Next(&item);
                Record(next_status);
                if (next_status != CodecStatus::kOk) {
                    break;
                }
                SinkBytes(item.Bytes());
            }
            Record(group.Finish());
        }
    }
}

template <Endianness Order>
void FuzzRandomMessage(Rng& rng, std::array<std::byte, kBufferSize>& buf) {
    const std::size_t offset = rng.BelowSize(8U);
    const std::size_t len = rng.BelowSize(193U);
    FillRandom(rng, buf.data() + offset, len);
    DecodeFull<Order>(std::span<const std::byte>{buf.data() + offset, len},
                      kExpectedSchema, kExpectedTemplate);
}

template <Endianness Order>
std::size_t BuildValidIshMessage(Rng& rng, std::byte* dst) {
    constexpr std::size_t kBlockLen = 32;
    constexpr std::uint16_t kTemplate = kExpectedTemplate;
    constexpr std::uint16_t kSchema = kExpectedSchema;
    constexpr std::uint16_t kVersion = 2;

    StoreUnaligned<std::uint16_t, Order>(dst + MessageHeader::kBlockLengthOffset,
                                         static_cast<std::uint16_t>(kBlockLen));
    StoreUnaligned<std::uint16_t, Order>(dst + MessageHeader::kTemplateIdOffset, kTemplate);
    StoreUnaligned<std::uint16_t, Order>(dst + MessageHeader::kSchemaIdOffset, kSchema);
    StoreUnaligned<std::uint16_t, Order>(dst + MessageHeader::kVersionOffset, kVersion);
    FillRandom(rng, dst + MessageHeader::kEncodedBytes, kBlockLen);

    const std::size_t group_offset = MessageHeader::kEncodedBytes + kBlockLen;
    StoreUnaligned<std::uint16_t, Order>(dst + group_offset, 4U);
    StoreUnaligned<std::uint16_t, Order>(dst + group_offset + 2U, 2U);
    FillRandom(rng, dst + group_offset + 4U, 8U);

    const std::size_t var_offset = group_offset + 4U + 8U;
    StoreUnaligned<std::uint16_t, Order>(dst + var_offset, 4U);
    FillRandom(rng, dst + var_offset + 2U, 4U);
    return var_offset + 2U + 4U;
}

template <Endianness Order>
void FuzzMutatedHeader(Rng& rng, std::array<std::byte, kBufferSize>& buf) {
    const std::size_t offset = rng.BelowSize(8U);
    std::byte* base = buf.data() + offset;
    std::size_t size = BuildValidIshMessage<Order>(rng, base);
    const std::uint32_t kind = rng.Below32(8U);
    switch (kind) {
        case 0: {
            static constexpr std::uint16_t kBadBlock[] = {0U, 4U, 31U, 33U, 64U, 65535U};
            StoreUnaligned<std::uint16_t, Order>(base + 0U,
                                                 kBadBlock[rng.BelowSize(6U)]);
        } break;
        case 1: {
            static constexpr std::uint16_t kBadVersion[] = {0U, 1U, 2U, 3U, 7U, 65535U};
            StoreUnaligned<std::uint16_t, Order>(base + 6U,
                                                 kBadVersion[rng.BelowSize(6U)]);
        } break;
        case 2: {
            const std::size_t group_offset = MessageHeader::kEncodedBytes + 32U;
            StoreUnaligned<std::uint16_t, Order>(
                base + group_offset, static_cast<std::uint16_t>(rng.Next()));
            static constexpr std::uint16_t kCounts[] = {0U, 1U, 2U, 65535U};
            StoreUnaligned<std::uint16_t, Order>(
                base + group_offset + 2U, kCounts[rng.BelowSize(4U)]);
        } break;
        case 3: {
            static constexpr std::uint16_t kBadLengths[] = {0U, 1U, 4U, 8U, 65535U};
            StoreUnaligned<std::uint16_t, Order>(
                base + MessageHeader::kEncodedBytes + 32U + 4U + 8U,
                kBadLengths[rng.BelowSize(5U)]);
        } break;
        case 4: {
            size = rng.BelowSize(size + 1U);
        } break;
        case 5: {
            StoreUnaligned<std::uint16_t, Order>(
                base + MessageHeader::kSchemaIdOffset,
                static_cast<std::uint16_t>(kExpectedSchema ^
                                           (1U << rng.Below32(3U))));
        } break;
        case 6: {
            StoreUnaligned<std::uint16_t, Order>(
                base + MessageHeader::kTemplateIdOffset,
                static_cast<std::uint16_t>(kExpectedTemplate ^
                                           (1U << rng.Below32(3U))));
        } break;
        default: {
            const std::uint32_t flips = 1U + rng.Below32(4U);
            for (std::uint32_t i = 0; i < flips; ++i) {
                FlipRandomBit(rng, base, size);
            }
        } break;
    }
    DecodeFull<Order>(std::span<const std::byte>{base, size}, kExpectedSchema,
                      kExpectedTemplate);
}

template <Endianness Order>
void FuzzGroups(Rng& rng, std::array<std::byte, kBufferSize>& buf,
                std::uint64_t sample) {
    const unsigned sub = static_cast<unsigned>(sample % 6U);
    std::byte* base = buf.data();
    if (sub < 4U) {
        GroupHeader header{};
        if (sub == 0U) {
            header = GroupHeader{0U, 65535U};
        } else if (sub == 1U) {
            header = GroupHeader{0U, 1U};
        } else if (sub == 2U) {
            header = GroupHeader{4U, 65535U};
        } else {
            header = GroupHeader{0U, 1U};
        }
        const std::size_t len = 4U + rng.BelowSize(61U);
        FillRandom(rng, base + 4U, len - 4U);
        Record(EncodeGroupHeader<Order>(
            header, std::span<std::byte>{base, GroupHeader::kEncodedBytes}));
        const std::span<const std::byte> data{base, len};
        if (sub == 3U) {
            DecoderCursor<Order> cursor{data};
            FlatRepeatingGroupReader<Order> group{cursor, 65535U, 0U};
            Record(group.Begin());
        } else {
            DecoderCursor<Order> cursor{data};
            FlatRepeatingGroupReader<Order> group{cursor, kDefaultMaxGroupCount, 0U};
            const CodecStatus begin = group.Begin();
            Record(begin);
            if (begin == CodecStatus::kOk) {
                FixedBlockReader<Order> item{};
                const CodecStatus next = group.Next(&item);
                Record(next);
                if (next == CodecStatus::kOk) {
                    SinkBytes(item.Bytes());
                }
                Record(group.Finish());
            }

            DecoderCursor<Order> nested_cursor{data};
            NestedRepeatingGroupReader<Order> nested{
                nested_cursor, 0U, kDefaultMaxGroupDepth, kDefaultMaxGroupCount, 0U};
            const CodecStatus nested_begin = nested.Begin();
            Record(nested_begin);
            if (nested_begin == CodecStatus::kOk) {
                FixedBlockReader<Order> item{};
                for (int i = 0; i < 3; ++i) {
                    const CodecStatus next = nested.Next(&item);
                    Record(next);
                    if (next != CodecStatus::kOk) {
                        break;
                    }
                    SinkBytes(item.Bytes());
                }
                Record(nested.Finish());
            }
        }
        return;
    }

    const std::size_t offset = rng.BelowSize(4U);
    const std::size_t len = rng.BelowSize(65U);
    FillRandom(rng, base + offset, len);
    const std::span<const std::byte> data{base + offset, len};

    DecoderCursor<Order> cursor{data};
    FlatRepeatingGroupReader<Order> group{
        cursor, kDefaultMaxGroupCount, static_cast<std::uint16_t>(rng.Below32(4U))};
    const CodecStatus begin = group.Begin();
    Record(begin);
    if (begin == CodecStatus::kOk) {
        FixedBlockReader<Order> item{};
        for (int i = 0; i < 3; ++i) {
            const CodecStatus next = group.Next(&item);
            Record(next);
            if (next != CodecStatus::kOk) {
                break;
            }
            SinkBytes(item.Bytes());
        }
        Record(group.Finish());
    }

    DecoderCursor<Order> nested_cursor{data};
    const std::size_t enclosing_depth = rng.BelowSize(12U);
    NestedRepeatingGroupReader<Order> nested{
        nested_cursor, enclosing_depth, kDefaultMaxGroupDepth, kDefaultMaxGroupCount, 0U};
    const CodecStatus nested_begin = nested.Begin();
    Record(nested_begin);
    if (nested_begin == CodecStatus::kOk) {
        FixedBlockReader<Order> item{};
        for (int i = 0; i < 3; ++i) {
            const CodecStatus next = nested.Next(&item);
            Record(next);
            if (next != CodecStatus::kOk) {
                break;
            }
            SinkBytes(item.Bytes());
        }
        NestedRepeatingGroupReader<Order> child;
        const CodecStatus enter = nested.EnterNestedGroup(&child);
        Record(enter);
        if (enter == CodecStatus::kOk) {
            FixedBlockReader<Order> child_item{};
            const CodecStatus child_next = child.Next(&child_item);
            Record(child_next);
            if (child_next == CodecStatus::kOk) {
                SinkBytes(child_item.Bytes());
            }
            Record(child.Finish());
        }
        Record(nested.Finish());
    }
}

template <Endianness Order>
void DescendNested(NestedRepeatingGroupReader<Order>* parent, std::size_t level) {
    if (level > kDefaultMaxGroupDepth + 2U) {
        return;
    }
    NestedRepeatingGroupReader<Order> child;
    const CodecStatus enter = parent->EnterNestedGroup(&child);
    Record(enter);
    if (enter != CodecStatus::kOk) {
        return;
    }
    FixedBlockReader<Order> item{};
    const CodecStatus next = child.Next(&item);
    Record(next);
    if (next != CodecStatus::kOk) {
        return;
    }
    SinkBytes(item.Bytes());
    DescendNested<Order>(&child, level + 1U);
    Record(child.Finish());
}

template <Endianness Order>
void FuzzNestedBomb(Rng& rng, std::array<std::byte, kBufferSize>& buf,
                    std::uint64_t sample) {
    constexpr std::size_t kLevels = 12;
    for (std::size_t i = 0; i < kLevels; ++i) {
        const GroupHeader header{0U, 1U};
        Record(EncodeGroupHeader<Order>(
            header, std::span<std::byte>{buf.data() + i * GroupHeader::kEncodedBytes,
                                         GroupHeader::kEncodedBytes}));
    }
    const std::span<const std::byte> data{buf.data(),
                                          kLevels * GroupHeader::kEncodedBytes};
    DecoderCursor<Order> cursor{data};
    NestedRepeatingGroupReader<Order> root{
        cursor, 0U, kDefaultMaxGroupDepth, kDefaultMaxGroupCount, 0U};
    const CodecStatus begin = root.Begin();
    Record(begin);
    if (begin == CodecStatus::kOk) {
        FixedBlockReader<Order> item{};
        const CodecStatus next = root.Next(&item);
        Record(next);
        if (next == CodecStatus::kOk) {
            DescendNested<Order>(&root, 1U);
        }
        Record(root.Finish());
    }

    {
        DecoderCursor<Order> deep_cursor{data};
        NestedRepeatingGroupReader<Order> probe{
            deep_cursor, kDefaultMaxGroupDepth, kDefaultMaxGroupDepth,
            kDefaultMaxGroupCount, 0U};
        Record(probe.Begin());
    }

    if ((sample & 1U) == 0U) {
        const std::size_t len = rng.BelowSize(33U);
        FillRandom(rng, buf.data(), len);
        DecoderCursor<Order> random_cursor{std::span<const std::byte>{buf.data(), len}};
        NestedRepeatingGroupReader<Order> nested{
            random_cursor, rng.BelowSize(10U), kDefaultMaxGroupDepth,
            kDefaultMaxGroupCount, 0U};
        const CodecStatus nested_begin = nested.Begin();
        Record(nested_begin);
        if (nested_begin == CodecStatus::kOk) {
            FixedBlockReader<Order> item{};
            Record(nested.Next(&item));
            Record(nested.Finish());
        }
    }
}

template <Endianness Order>
void FuzzSNaNAndBits(Rng& rng, std::array<std::byte, kBufferSize>& buf) {
    constexpr std::uint32_t kFloatSNaN = 0x7F800001U;
    constexpr std::uint64_t kDoubleSNaN = 0x7FF0000000000001ULL;
    constexpr std::uint32_t kNegFloatSNaN = 0xFFA00001U;
    constexpr std::uint64_t kNegDoubleSNaN = 0xFFF0000000000001ULL;

    const std::size_t offset = rng.BelowSize(8U);
    std::byte* base = buf.data() + offset;
    FillRandom(rng, base, 32U);

    const std::uint32_t float_bits =
        rng.Below32(3U) == 0U ? kNegFloatSNaN : kFloatSNaN;
    const std::uint64_t double_bits =
        rng.Below32(3U) == 0U ? kNegDoubleSNaN : kDoubleSNaN;
    StoreUnaligned<std::uint32_t, Order>(base + 0U, float_bits);
    StoreUnaligned<std::uint64_t, Order>(base + 4U, double_bits);
    StoreUnaligned<std::uint32_t, Order>(base + 12U, kFloatSNaN);
    StoreUnaligned<std::uint64_t, Order>(base + 16U, kDoubleSNaN);

    const std::span<const std::byte> block_bytes{base, 32U};
    const std::uint16_t acting_version = static_cast<std::uint16_t>(rng.Below32(4U));

    DecoderCursor<Order> cursor{block_bytes};
    const CodecStatus enter = cursor.EnterBlock(32U, acting_version);
    Record(enter);
    if (enter == CodecStatus::kOk) {
        float f = 0.0F;
        double d = 0.0;
        float f2 = 0.0F;

        Record(cursor.template ReadScalar<float>(0U, 0U, 0.0F, &f));
        SinkBits(std::bit_cast<std::uint32_t>(f));
        if (std::bit_cast<std::uint32_t>(f) != float_bits) {
            ++g_failures;
        }
        Record(cursor.template ReadScalar<double>(4U, 0U, 0.0, &d));
        SinkBits(std::bit_cast<std::uint64_t>(d));
        if (std::bit_cast<std::uint64_t>(d) != double_bits) {
            ++g_failures;
        }
        Record(cursor.template ReadScalar<float>(12U, 0U, 0.0F, &f2));
        SinkBits(std::bit_cast<std::uint32_t>(f2));
        if (std::bit_cast<std::uint32_t>(f2) != kFloatSNaN) {
            ++g_failures;
        }

        Record(cursor.template ReadScalar<float>(0U, 5U, 1.0F, &f));
        SinkBits(std::bit_cast<std::uint32_t>(f));

        FixedBlockReader<Order> block{block_bytes, acting_version};
        Record(block.template ReadScalar<double>(16U, 0U, 0.0, &d));
        SinkBits(std::bit_cast<std::uint64_t>(d));
        if (std::bit_cast<std::uint64_t>(d) != kDoubleSNaN) {
            ++g_failures;
        }
    }

    std::array<std::byte, 8> bitset_bytes{};
    FillRandom(rng, bitset_bytes.data(), bitset_bytes.size());
    BitSetView<32, Order> bits;
    const CodecStatus create = BitSetView<32, Order>::TryCreate(
        std::span<std::byte>{bitset_bytes.data(), bitset_bytes.size()}, &bits);
    Record(create);
    if (create == CodecStatus::kOk) {
        Record(bits.TrySet(rng.BelowSize(32U), rng.Below32(2U) != 0U));
        bool bit = false;
        Record(bits.TryTest(rng.BelowSize(32U), &bit));
        SinkBits(static_cast<std::uint32_t>(bit ? 1U : 0U));
        SinkBits(bits.Raw());
    }
    BitSetView<32, Order> too_small;
    Record(BitSetView<32, Order>::TryCreate(
        std::span<std::byte>{bitset_bytes.data(), 3U}, &too_small));
}

template <Endianness Order>
void FuzzVarData(Rng& rng, std::array<std::byte, kBufferSize>& buf,
                 std::uint64_t sample) {
    const unsigned sub = static_cast<unsigned>(sample % 7U);
    std::byte* base = buf.data();
    const std::size_t offset = rng.BelowSize(4U);
    std::byte* p = base + offset;

    switch (sub) {
        case 0U: {
            const std::size_t len = rng.BelowSize(65U);
            FillRandom(rng, p, len);
            const std::span<const std::byte> data{p, len};
            const std::size_t max16 =
                rng.Below32(2U) == 0U ? 16U : kDefaultMaxVarDataLength;
            const std::size_t max32 =
                rng.Below32(2U) == 0U ? 16U : kDefaultMaxVarDataLength;

            DecoderCursor<Order> c16{data};
            std::span<const std::byte> out{};
            const CodecStatus s16 = VarDataReader16<Order>::Read(c16, &out, max16);
            Record(s16);
            if (s16 == CodecStatus::kOk) {
                SinkBytes(out);
            }

            DecoderCursor<Order> c32{data};
            out = {};
            const CodecStatus s32 = VarDataReader32<Order>::Read(c32, &out, max32);
            Record(s32);
            if (s32 == CodecStatus::kOk) {
                SinkBytes(out);
            }

            DecoderCursor<Order> c2{data};
            VarDataReader16<Order> reader{c2, max16};
            out = {};
            const CodecStatus s = reader.Read(&out);
            Record(s);
            if (s == CodecStatus::kOk) {
                SinkBytes(out);
            }
        } break;
        case 1U: {
            StoreUnaligned<std::uint16_t, Order>(p,
                                                 std::numeric_limits<std::uint16_t>::max());
            FillRandom(rng, p + 2U, 8U);
            DecoderCursor<Order> c{std::span<const std::byte>{p, 10U}};
            std::span<const std::byte> out{};
            Record(VarDataReader16<Order>::Read(c, &out));
        } break;
        case 2U: {
            StoreUnaligned<std::uint32_t, Order>(p,
                                                 std::numeric_limits<std::uint32_t>::max());
            FillRandom(rng, p + 4U, 12U);
            DecoderCursor<Order> c{std::span<const std::byte>{p, 16U}};
            std::span<const std::byte> out{};
            Record(VarDataReader32<Order>::Read(c, &out));
        } break;
        case 3U: {
            StoreUnaligned<std::uint16_t, Order>(p,
                                                 std::numeric_limits<std::uint16_t>::max());
            FillRandom(rng, p + 2U, 16U);
            DecoderCursor<Order> c{std::span<const std::byte>{p, 18U}};
            std::span<const std::byte> out{};
            Record(VarDataReader16<Order>::Read(c, &out, 16U));
        } break;
        case 4U: {
            StoreUnaligned<std::uint32_t, Order>(p,
                                                 std::numeric_limits<std::uint32_t>::max());
            FillRandom(rng, p + 4U, 16U);
            DecoderCursor<Order> c{std::span<const std::byte>{p, 20U}};
            std::span<const std::byte> out{};
            Record(VarDataReader32<Order>::Read(c, &out, 32U));
        } break;
        case 5U: {
            const std::size_t available = rng.BelowSize(17U);
            const std::uint32_t payload =
                static_cast<std::uint32_t>(rng.BelowSize(available + 1U));
            FillRandom(rng, p + 2U, available);
            StoreUnaligned<std::uint16_t, Order>(p,
                                                 static_cast<std::uint16_t>(payload));
            DecoderCursor<Order> c{std::span<const std::byte>{p, 2U + available}};
            std::span<const std::byte> out{};
            const CodecStatus status = VarDataReader16<Order>::Read(c, &out);
            Record(status);
            if (status == CodecStatus::kOk) {
                SinkBytes(out);
            }
        } break;
        default: {
            const std::size_t tiny = static_cast<std::size_t>(sample % 4U);
            FillRandom(rng, p, 2U);
            DecoderCursor<Order> c16{std::span<const std::byte>{p, tiny}};
            std::span<const std::byte> out{};
            Record(VarDataReader16<Order>::Read(c16, &out));
            DecoderCursor<Order> c32{std::span<const std::byte>{p, tiny}};
            out = {};
            Record(VarDataReader32<Order>::Read(c32, &out));

            DecoderCursor<Order> in_block{std::span<const std::byte>{p, 4U}};
            Record(in_block.EnterBlock(0U, 0U));
            out = {};
            Record(VarDataReader16<Order>::Read(in_block, &out));
            Record(VarDataReader32<Order>::Read(in_block, &out));
        } break;
    }
}

template <Endianness Order>
void FuzzEnvelope(Rng& rng, std::array<std::byte, kBufferSize>& buf,
                  std::uint64_t sample) {
    const std::size_t offset = rng.BelowSize(8U);
    std::byte* base = buf.data() + offset;
    const std::size_t payload_len = rng.BelowSize(49U);
    std::array<std::byte, 48> payload_storage{};
    FillRandom(rng, payload_storage.data(), payload_len);
    const std::span<const std::byte> payload{payload_storage.data(), payload_len};
    const std::span<std::byte> frame_buffer{base,
                                            EnvelopeHeader::kEncodedBytes + payload_len};

    const unsigned sub = static_cast<unsigned>(sample % 9U);
    if (sub == 8U) {
        std::size_t written = 0;
        Record(EnvelopeCodec::Encode(frame_buffer, payload, rng.Next(), 0U,
                                     kDefaultMaxEnvelopePayloadBytes, &written));
        EnvelopeFrame frame{};
        const auto decode_status = EnvelopeCodec::DecodeFrame(
            std::span<const std::byte>{base, written}, &frame);
        Record(decode_status);
        if (decode_status == CodecStatus::kOk) {
            SinkBytes(frame.payload);
        }
        base[EnvelopeHeader::kCrc32cOffset] = std::byte{0x01};
        Record(EnvelopeCodec::DecodeFrame(
            std::span<const std::byte>{base, written}, &frame));
        return;
    }

    std::size_t written = 0;
    Record(EnvelopeCodec::Encode(frame_buffer, payload, rng.Next(),
                                 EnvelopeCodec::kFlagHasCrc32c,
                                 kDefaultMaxEnvelopePayloadBytes, &written));
    std::size_t decode_len = written;
    switch (sub) {
        case 0U:
            break;
        case 1U:
            decode_len = rng.BelowSize(written);
            break;
        case 2U:
            base[EnvelopeHeader::kMagicOffset] = static_cast<std::byte>(
                std::to_integer<unsigned>(base[EnvelopeHeader::kMagicOffset]) ^ 0x01U);
            break;
        case 3U:
            base[EnvelopeHeader::kVersionOffset] = static_cast<std::byte>(
                std::to_integer<unsigned>(base[EnvelopeHeader::kVersionOffset]) ^ 0x01U);
            break;
        case 4U:
            base[EnvelopeHeader::kFlagsOffset] = static_cast<std::byte>(
                std::to_integer<unsigned>(base[EnvelopeHeader::kFlagsOffset]) ^ 0x01U);
            break;
        case 5U:
            FlipRandomBit(rng, base, written);
            break;
        case 6U: {
            const std::size_t index = static_cast<std::size_t>(
                EnvelopeHeader::kCrc32cOffset) + rng.BelowSize(4U);
            base[index] = static_cast<std::byte>(
                std::to_integer<unsigned>(base[index]) ^ 0x01U);
        } break;
        default: {
            static constexpr std::uint32_t kBadSizes[] = {
                std::numeric_limits<std::uint32_t>::max(), 65U, 1000000U};
            StoreUnaligned<std::uint32_t, Endianness::kLittle>(
                base + EnvelopeHeader::kPayloadSizeOffset,
                kBadSizes[rng.BelowSize(3U)]);
        } break;
    }

    const std::size_t max_payload =
        rng.Below32(4U) == 0U ? 32U : kDefaultMaxEnvelopePayloadBytes;
    const std::span<const std::byte> data{base, decode_len};
    EnvelopeHeader header{};
    Record(EnvelopeCodec::DecodeHeader(data, &header, max_payload));
    EnvelopeFrame frame{};
    const CodecStatus decode_status =
        EnvelopeCodec::DecodeFrame(data, &frame, max_payload);
    Record(decode_status);
    if (decode_status == CodecStatus::kOk) {
        SinkBytes(frame.payload);
        SinkBits(static_cast<std::uint64_t>(frame.consumed_bytes));
    }
}

template <Endianness Order>
void FuzzEnvelopeRandom(Rng& rng, std::array<std::byte, kBufferSize>& buf) {
    const std::size_t offset = rng.BelowSize(8U);
    std::byte* base = buf.data() + offset;
    const std::size_t len = rng.BelowSize(65U);
    FillRandom(rng, base, len);
    if (rng.Below32(2U) == 0U && len >= EnvelopeHeader::kEncodedBytes) {
        StoreUnaligned<std::uint16_t, Endianness::kLittle>(
            base + EnvelopeHeader::kMagicOffset, te::sbe::kEnvelopeMagic);
        StoreUnaligned<std::uint8_t, Endianness::kLittle>(
            base + EnvelopeHeader::kVersionOffset, te::sbe::kEnvelopeVersion);
        const std::uint32_t choice = rng.Below32(4U);
        std::uint32_t payload_size = 0;
        if (choice == 0U) {
            payload_size = std::numeric_limits<std::uint32_t>::max();
        } else if (choice == 1U) {
            payload_size = static_cast<std::uint32_t>(rng.BelowSize(200U));
        } else if (choice == 2U) {
            payload_size = 0U;
        } else {
            payload_size = static_cast<std::uint32_t>(rng.BelowSize(8U));
        }
        StoreUnaligned<std::uint32_t, Endianness::kLittle>(
            base + EnvelopeHeader::kPayloadSizeOffset, payload_size);
    }
    const std::span<const std::byte> data{base, len};
    const std::size_t max_payload =
        rng.Below32(3U) == 0U ? rng.BelowSize(128U) : kDefaultMaxEnvelopePayloadBytes;
    EnvelopeHeader header{};
    Record(EnvelopeCodec::DecodeHeader(data, &header, max_payload));
    EnvelopeFrame frame{};
    const CodecStatus decode_status =
        EnvelopeCodec::DecodeFrame(data, &frame, max_payload);
    Record(decode_status);
    if (decode_status == CodecStatus::kOk) {
        SinkBytes(frame.payload);
    }
}

template <Endianness Order>
void FuzzBatch(Rng& rng, std::array<std::byte, kBufferSize>& buf,
               std::uint64_t sample) {
    const unsigned sub = static_cast<unsigned>(sample % 6U);
    std::byte* base = buf.data();
    if (sub == 0U || sub == 1U) {
        BatchFrameWriter<Order> writer{
            std::span<std::byte>{base, kBufferSize}};
        const std::size_t entry_count = 1U + rng.BelowSize(3U);
        std::array<std::byte, 64> entry{};
        for (std::size_t e = 0; e < entry_count; ++e) {
            const std::size_t entry_len = rng.BelowSize(65U);
            FillRandom(rng, entry.data(), entry_len);
            if (rng.Below32(3U) == 0U && entry_len >= 8U) {
                StoreUnaligned<std::uint16_t, Order>(
                    entry.data(), static_cast<std::uint16_t>(rng.Below32(64U)));
                StoreUnaligned<std::uint16_t, Order>(
                    entry.data() + 2U, static_cast<std::uint16_t>(rng.Below32(64U)));
            }
            Record(writer.Append(
                std::span<const std::byte>{entry.data(), entry_len}));
        }
        std::span<const std::byte> data = writer.Data();
        if (sub == 1U) {
            data = data.first(rng.BelowSize(data.size() + 1U));
        }
        BatchFrameReader<Order> reader{data};
        while (reader.HasNext()) {
            std::span<const std::byte> message{};
            const CodecStatus next_status = reader.Next(&message);
            Record(next_status);
            if (next_status != CodecStatus::kOk) {
                break;
            }
            MessageHeader msg_header{};
            Record(DecodeMessageHeader<Order>(message, &msg_header));
            EnvelopeHeader env_header{};
            Record(EnvelopeCodec::DecodeHeader(message, &env_header, 64U));
            SinkBytes(message);
        }
        return;
    }

    if (sub == 2U) {
        FillRandom(rng, base, 4U);
        const std::size_t truncated_len = static_cast<std::size_t>(sample % 4U);
        BatchFrameReader<Order> reader{
            std::span<const std::byte>{base, truncated_len}};
        std::span<const std::byte> message{};
        Record(reader.Next(&message));
        return;
    }

    if (sub == 3U) {
        StoreUnaligned<std::uint32_t, Order>(
            base, std::numeric_limits<std::uint32_t>::max());
        FillRandom(rng, base + 4U, 16U);
        const std::span<const std::byte> data{base, 20U};
        BatchFrameReader<Order> reader_default{data};
        std::span<const std::byte> message{};
        Record(reader_default.Next(&message));
        BatchFrameReader<Order> reader_huge{
            data, std::numeric_limits<std::uint32_t>::max()};
        Record(reader_huge.Next(&message));
        return;
    }

    if (sub == 4U) {
        const std::size_t offset = rng.BelowSize(4U);
        const std::size_t len = rng.BelowSize(65U);
        FillRandom(rng, base + offset, len);
        BatchFrameReader<Order> reader{
            std::span<const std::byte>{base + offset, len}};
        for (int i = 0; i < 4 && reader.HasNext(); ++i) {
            std::span<const std::byte> message{};
            const CodecStatus next_status = reader.Next(&message);
            Record(next_status);
            if (next_status != CodecStatus::kOk) {
                break;
            }
            SinkBytes(message);
        }
        return;
    }

    const std::uint32_t entry_len = rng.Below32(16U);
    const std::size_t total = 4U + static_cast<std::size_t>(entry_len);
    FillRandom(rng, base, total);
    StoreUnaligned<std::uint32_t, Order>(base, entry_len);
    const std::size_t cut = rng.BelowSize(total + 1U);
    BatchFrameReader<Order> reader{std::span<const std::byte>{base, cut}};
    std::span<const std::byte> message{};
    Record(reader.Next(&message));
}

void FuzzCrc(Rng& rng, std::array<std::byte, kBufferSize>& buf) {
    const std::size_t offset = rng.BelowSize(8U);
    const std::size_t len = rng.BelowSize(193U);
    FillRandom(rng, buf.data() + offset, len);
    const std::span<const std::byte> data{buf.data() + offset, len};

    const std::uint32_t whole = ComputeCrc32c(data);
    SinkBits(whole);

    std::uint32_t state = Crc32cInit();
    std::size_t pos = 0;
    while (pos < len) {
        const std::size_t remaining = len - pos;
        const std::size_t chunk =
            (rng.Below32(2U) == 0U || remaining <= 1U)
                ? remaining
                : 1U + rng.BelowSize(remaining - 1U);
        state = Crc32cUpdate(state, data.data() + pos, chunk);
        pos += chunk;
    }
    const std::uint32_t incremental = Crc32cFinalize(state);
    SinkBits(incremental);
    if (incremental != whole) {
        ++g_failures;
    }

    if ((len & 1U) == 0U) {
        const std::uint32_t direct = ComputeCrc32c(data.data(), data.size());
        SinkBits(direct);
        if (direct != whole) {
            ++g_failures;
        }
    }
}

template <Endianness Order>
void RunStrategy(unsigned strategy, std::uint64_t sample, Rng& rng,
                 std::array<std::byte, kBufferSize>& buf) {
    switch (strategy) {
        case 0U:
            FuzzRandomMessage<Order>(rng, buf);
            break;
        case 1U:
            FuzzMutatedHeader<Order>(rng, buf);
            break;
        case 2U:
            FuzzGroups<Order>(rng, buf, sample);
            break;
        case 3U:
            FuzzNestedBomb<Order>(rng, buf, sample);
            break;
        case 4U:
            FuzzSNaNAndBits<Order>(rng, buf);
            break;
        case 5U:
            FuzzVarData<Order>(rng, buf, sample);
            break;
        case 6U:
            FuzzEnvelope<Order>(rng, buf, sample);
            break;
        case 7U:
            FuzzEnvelopeRandom<Order>(rng, buf);
            break;
        case 8U:
            FuzzBatch<Order>(rng, buf, sample);
            break;
        default:
            FuzzCrc(rng, buf);
            break;
    }
}

inline std::uint64_t Count(CodecStatus status) noexcept {
    return g_status_counts[static_cast<unsigned>(status)];
}

}  // namespace

int main() {
    // Fixed seed (0x9E3779B97F4A7C15) gives fully reproducible runs.
    Rng rng{0x9E3779B97F4A7C15ULL};
    std::array<std::byte, kBufferSize> buffer{};
    std::uint64_t completed = 0;

    for (std::uint64_t i = 0; i < kIterations; ++i) {
        const std::uint64_t tick = i / 10U;
        const unsigned strategy = static_cast<unsigned>(i % 10U);
        const std::uint64_t sample = tick / 2U;
        if ((tick & 1U) == 0U) {
            RunStrategy<Endianness::kLittle>(strategy, sample, rng, buffer);
        } else {
            RunStrategy<Endianness::kBig>(strategy, sample, rng, buffer);
        }
        ++completed;
    }
    g_sink_observe = g_sink_accum;

    CHECK(completed == kIterations);
    CHECK(g_failures == 0);
    CHECK(Count(CodecStatus::kOk) > 0U);
    CHECK(Count(CodecStatus::kTruncated) > 0U);
    CHECK(Count(CodecStatus::kNeedMoreData) > 0U);
    CHECK(Count(CodecStatus::kInvalidLength) > 0U);
    CHECK(Count(CodecStatus::kInvalidMagic) > 0U);
    CHECK(Count(CodecStatus::kVersionMismatch) > 0U);
    CHECK(Count(CodecStatus::kSchemaMismatch) > 0U);
    CHECK(Count(CodecStatus::kTemplateMismatch) > 0U);
    CHECK(Count(CodecStatus::kChecksumMismatch) > 0U);
    CHECK(Count(CodecStatus::kGroupCountOverflow) > 0U);
    CHECK(Count(CodecStatus::kMaxDepthExceeded) > 0U);

    if (g_failures != 0) {
        std::fprintf(stderr, "te_sbe_fuzz_decode_test: %d check(s) failed\n",
                     g_failures);
        return 1;
    }
    std::printf("te_sbe_fuzz_decode_test: 1,000,000 iterations passed\n");
    return 0;
}
