#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>

#include <te/sbe/repeating_group.h>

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
using te::sbe::EncodeGroupHeader;
using te::sbe::DecodeGroupHeader;
using te::sbe::FixedBlockReader;
using te::sbe::FixedBlockWriter;
using te::sbe::FlatRepeatingGroupReader;
using te::sbe::GroupHeader;
using te::sbe::kDefaultMaxGroupCount;
using te::sbe::kDefaultMaxGroupDepth;
using te::sbe::NestedRepeatingGroupReader;
using te::sbe::RepeatingGroupReader;
using te::sbe::RepeatingGroupWriter;

constexpr std::byte kSentinel{0xA5};

template <Endianness Order>
void CheckGroupHeaderCodec() {
    constexpr GroupHeader kHeader{0x1234, 0x5678};
    std::array<std::byte, 16> buffer{};

    for (const std::size_t offset : {std::size_t{0}, std::size_t{1}, std::size_t{3},
                                     std::size_t{7}}) {
        buffer.fill(kSentinel);
        const std::span<std::byte> slot{buffer.data() + offset,
                                        GroupHeader::kEncodedBytes};
        CHECK(EncodeGroupHeader<Order>(kHeader, slot) == CodecStatus::kOk);
        for (std::size_t i = 0; i < offset; ++i) {
            CHECK(buffer[i] == kSentinel);
        }
        for (std::size_t i = offset + GroupHeader::kEncodedBytes;
             i < buffer.size(); ++i) {
            CHECK(buffer[i] == kSentinel);
        }
        if constexpr (Order == Endianness::kLittle) {
            CHECK(buffer[offset + 0] == std::byte{0x34});
            CHECK(buffer[offset + 1] == std::byte{0x12});
            CHECK(buffer[offset + 2] == std::byte{0x78});
            CHECK(buffer[offset + 3] == std::byte{0x56});
        } else {
            CHECK(buffer[offset + 0] == std::byte{0x12});
            CHECK(buffer[offset + 1] == std::byte{0x34});
            CHECK(buffer[offset + 2] == std::byte{0x56});
            CHECK(buffer[offset + 3] == std::byte{0x78});
        }

        GroupHeader decoded{};
        CHECK(DecodeGroupHeader<Order>(slot, &decoded) == CodecStatus::kOk);
        CHECK(decoded.block_length == kHeader.block_length);
        CHECK(decoded.num_in_group == kHeader.num_in_group);
    }

    std::array<std::byte, 4> tiny{};
    tiny.fill(kSentinel);
    for (std::size_t n = 0; n < 4; ++n) {
        GroupHeader decoded{};
        CHECK(DecodeGroupHeader<Order>(
                  std::span<const std::byte>{tiny.data(), n}, &decoded) ==
              CodecStatus::kTruncated);
        CHECK(EncodeGroupHeader<Order>(
                  kHeader, std::span<std::byte>{tiny.data(), n}) ==
              CodecStatus::kOverflow);
    }
    CHECK(DecodeGroupHeader<Order>(tiny, nullptr) == CodecStatus::kInvalidLength);
    CHECK(DecodeGroupHeader<Order>(std::span<const std::byte>{tiny.data(), 3},
                                   nullptr) == CodecStatus::kInvalidLength);
}

template <Endianness Order>
void CheckFlatRoundTrip(std::size_t offset, std::uint16_t item_count) {
    constexpr std::uint16_t kBlockLen = 8;
    std::array<std::byte, 1024> buffer{};
    buffer.fill(kSentinel);
    const std::span<std::byte> span{buffer.data() + offset,
                                    buffer.size() - offset};

    EncoderCursor<Order> enc{span};
    RepeatingGroupWriter<Order> writer{enc};
    CHECK(writer.BeginGroup(kBlockLen) == CodecStatus::kOk);
    CHECK(writer.IsActive());
    CHECK(writer.Depth() == 1);
    CHECK(writer.BlockLength() == kBlockLen);

    FixedBlockWriter<Order> item;
    for (std::uint16_t i = 0; i < item_count; ++i) {
        CHECK(writer.Next(&item) == CodecStatus::kOk);
        CHECK(item.BlockLength() == kBlockLen);
        CHECK(item.template WriteScalar<std::uint32_t>(0, 1000U + i) ==
              CodecStatus::kOk);
        CHECK(item.template WriteScalar<std::uint32_t>(
                  4, 5000U + static_cast<std::uint32_t>(i) * 3U) ==
              CodecStatus::kOk);
    }
    CHECK(writer.Count() == item_count);
    CHECK(writer.Finish() == CodecStatus::kOk);
    CHECK(writer.IsFinished());

    const std::size_t total =
        GroupHeader::kEncodedBytes +
        static_cast<std::size_t>(item_count) * kBlockLen;
    CHECK(enc.Written() == total);

    GroupHeader written_header{};
    CHECK(DecodeGroupHeader<Order>(span.first(GroupHeader::kEncodedBytes),
                                   &written_header) == CodecStatus::kOk);
    CHECK(written_header.block_length == kBlockLen);
    CHECK(written_header.num_in_group == item_count);

    for (std::size_t i = 0; i < offset; ++i) {
        CHECK(buffer[i] == kSentinel);
    }
    for (std::size_t i = offset + total; i < buffer.size(); ++i) {
        CHECK(buffer[i] == kSentinel);
    }

    const std::span<const std::byte> data{buffer.data() + offset, total};
    DecoderCursor<Order> dec{data};
    FlatRepeatingGroupReader<Order> reader{dec};
    CHECK(reader.Begin() == CodecStatus::kOk);
    CHECK(reader.IsActive());
    CHECK(reader.NumInGroup() == item_count);
    CHECK(reader.BlockLength() == kBlockLen);
    CHECK(reader.Count() == 0);

    FixedBlockReader<Order> block;
    if (item_count == 0) {
        CHECK(reader.Next(&block) == CodecStatus::kInvalidLength);
    } else {
        for (std::uint16_t i = 0; i < item_count; ++i) {
            CHECK(reader.Next(&block) == CodecStatus::kOk);
            CHECK(block.BlockLength() == kBlockLen);
            std::uint32_t a = 0;
            std::uint32_t b = 0;
            CHECK(block.template ReadScalar<std::uint32_t>(0, &a) ==
                  CodecStatus::kOk);
            CHECK(block.template ReadScalar<std::uint32_t>(4, &b) ==
                  CodecStatus::kOk);
            CHECK(a == 1000U + i);
            CHECK(b == 5000U + static_cast<std::uint32_t>(i) * 3U);
            CHECK(reader.Count() == static_cast<std::uint16_t>(i + 1));
        }
    }
    CHECK(reader.Next(&block) == CodecStatus::kInvalidLength);
    CHECK(reader.Finish() == CodecStatus::kOk);
    CHECK(dec.Position() == total);
    CHECK(dec.Remaining() == 0);
    CHECK(reader.Finish() == CodecStatus::kInvalidLength);
    CHECK(reader.Next(&block) == CodecStatus::kInvalidLength);
}

template <Endianness Order>
void CheckFlatRandomAccess() {
    constexpr std::uint16_t kCount = 100;
    constexpr std::uint16_t kBlockLen = 8;
    constexpr std::size_t kOffset = 3;
    std::array<std::byte, 1024> buffer{};
    buffer.fill(kSentinel);
    const std::span<std::byte> span{buffer.data() + kOffset,
                                    buffer.size() - kOffset};

    EncoderCursor<Order> enc{span};
    RepeatingGroupWriter<Order> writer{enc};
    CHECK(writer.BeginGroup(kBlockLen) == CodecStatus::kOk);
    for (std::uint16_t i = 0; i < kCount; ++i) {
        FixedBlockWriter<Order> item;
        CHECK(writer.Next(&item) == CodecStatus::kOk);
        CHECK(item.template WriteScalar<std::uint16_t>(0, i) ==
              CodecStatus::kOk);
        CHECK(item.template WriteScalar<std::uint16_t>(
                  2, static_cast<std::uint16_t>(i + 10)) == CodecStatus::kOk);
        CHECK(item.template WriteScalar<std::uint32_t>(
                  4, static_cast<std::uint32_t>(i) * 7U) == CodecStatus::kOk);
    }
    CHECK(writer.Finish() == CodecStatus::kOk);
    const std::size_t total =
        GroupHeader::kEncodedBytes + static_cast<std::size_t>(kCount) * kBlockLen;
    CHECK(enc.Written() == total);

    const std::span<const std::byte> data{buffer.data() + kOffset, total};

    DecoderCursor<Order> dec{data};
    FlatRepeatingGroupReader<Order> reader{dec};
    CHECK(reader.Begin() == CodecStatus::kOk);
    for (const std::uint16_t idx : {std::uint16_t{0}, std::uint16_t{1},
                                    std::uint16_t{50}, std::uint16_t{99}}) {
        FixedBlockReader<Order> item;
        CHECK(reader.ItemAt(idx, &item) == CodecStatus::kOk);
        std::uint16_t a = 0;
        std::uint16_t b = 0;
        std::uint32_t c = 0;
        CHECK(item.template ReadScalar<std::uint16_t>(0, &a) == CodecStatus::kOk);
        CHECK(item.template ReadScalar<std::uint16_t>(2, &b) == CodecStatus::kOk);
        CHECK(item.template ReadScalar<std::uint32_t>(4, &c) == CodecStatus::kOk);
        CHECK(a == idx);
        CHECK(b == static_cast<std::uint16_t>(idx + 10));
        CHECK(c == static_cast<std::uint32_t>(idx) * 7U);
    }
    CHECK(dec.Position() == GroupHeader::kEncodedBytes);

    FixedBlockReader<Order> item;
    CHECK(reader.ItemAt(kCount, &item) == CodecStatus::kInvalidLength);
    CHECK(reader.ItemAt(0, nullptr) == CodecStatus::kInvalidLength);
    CHECK(reader.SkipAll() == CodecStatus::kOk);
    CHECK(dec.Position() == total);
    CHECK(reader.Count() == kCount);
    CHECK(reader.Next(&item) == CodecStatus::kInvalidLength);
    CHECK(reader.SkipAll() == CodecStatus::kOk);
    CHECK(dec.Position() == total);
    CHECK(reader.Finish() == CodecStatus::kOk);
    CHECK(dec.Remaining() == 0);

    DecoderCursor<Order> dec2{data};
    FlatRepeatingGroupReader<Order> reader2{dec2};
    CHECK(reader2.Begin() == CodecStatus::kOk);
    for (std::uint16_t i = 0; i < 3; ++i) {
        CHECK(reader2.Next(&item) == CodecStatus::kOk);
        std::uint16_t value = 0;
        CHECK(item.template ReadScalar<std::uint16_t>(0, &value) ==
              CodecStatus::kOk);
        CHECK(value == i);
    }
    CHECK(dec2.Position() ==
          GroupHeader::kEncodedBytes + std::size_t{3} * kBlockLen);
    FixedBlockReader<Order> last;
    CHECK(reader2.ItemAt(99, &last) == CodecStatus::kOk);
    std::uint16_t last_value = 0;
    CHECK(last.template ReadScalar<std::uint16_t>(0, &last_value) ==
          CodecStatus::kOk);
    CHECK(last_value == 99);
    CHECK(reader2.SkipAll() == CodecStatus::kOk);
    CHECK(dec2.Position() == total);
    CHECK(reader2.Finish() == CodecStatus::kOk);

    DecoderCursor<Order> dec3{data};
    FlatRepeatingGroupReader<Order> reader3{dec3};
    CHECK(reader3.Begin() == CodecStatus::kOk);
    CHECK(reader3.Next(&item) == CodecStatus::kOk);
    CHECK(reader3.Finish() == CodecStatus::kOk);
    CHECK(dec3.Position() == total);
    CHECK(!reader3.IsActive());
}

template <Endianness Order>
void CheckFlatValidation() {
    std::array<std::byte, 64> buffer{};
    buffer.fill(std::byte{0});

    // Malicious num_in_group = 65535 exceeds the default max_group_count.
    {
        const GroupHeader header{4, 65535};
        CHECK(EncodeGroupHeader<Order>(header, buffer) == CodecStatus::kOk);
        DecoderCursor<Order> dec{std::span<const std::byte>{buffer.data(), 4}};
        FlatRepeatingGroupReader<Order> reader{dec};
        CHECK(reader.Begin() == CodecStatus::kGroupCountOverflow);
        CHECK(dec.Position() == 0);
        CHECK(!reader.IsActive());
    }

    // Configurable max_group_count.
    {
        const GroupHeader header{2, 5};
        CHECK(EncodeGroupHeader<Order>(header, buffer) == CodecStatus::kOk);
        const std::span<const std::byte> data{buffer.data(), 4 + 10};
        DecoderCursor<Order> dec{data};
        FlatRepeatingGroupReader<Order> limited{dec, 4};
        CHECK(limited.Begin() == CodecStatus::kGroupCountOverflow);
        CHECK(dec.Position() == 0);
        FlatRepeatingGroupReader<Order> allowed{dec, 5};
        CHECK(allowed.Begin() == CodecStatus::kOk);
        CHECK(allowed.Finish() == CodecStatus::kOk);
        CHECK(dec.Position() == 14);
    }

    // Zero block length with non-zero item count is rejected.
    {
        const GroupHeader header{0, 5};
        CHECK(EncodeGroupHeader<Order>(header, buffer) == CodecStatus::kOk);
        DecoderCursor<Order> dec{std::span<const std::byte>{buffer.data(), 4}};
        FlatRepeatingGroupReader<Order> reader{dec};
        CHECK(reader.Begin() == CodecStatus::kInvalidLength);
        CHECK(dec.Position() == 0);
    }

    // Empty group is valid even with zero block length.
    {
        const GroupHeader header{0, 0};
        CHECK(EncodeGroupHeader<Order>(header, buffer) == CodecStatus::kOk);
        DecoderCursor<Order> dec{std::span<const std::byte>{buffer.data(), 4}};
        FlatRepeatingGroupReader<Order> reader{dec};
        CHECK(reader.Begin() == CodecStatus::kOk);
        CHECK(reader.NumInGroup() == 0);
        FixedBlockReader<Order> item;
        CHECK(reader.Next(&item) == CodecStatus::kInvalidLength);
        CHECK(reader.Finish() == CodecStatus::kOk);
        CHECK(dec.Position() == 4);
    }

    // Body shorter than num_in_group * block_length.
    {
        std::array<std::byte, 4 + 39> data{};
        const GroupHeader header{4, 10};
        CHECK(EncodeGroupHeader<Order>(header, data) == CodecStatus::kOk);
        DecoderCursor<Order> dec{data};
        FlatRepeatingGroupReader<Order> reader{dec};
        CHECK(reader.Begin() == CodecStatus::kTruncated);
        CHECK(dec.Position() == 0);
    }

    // Truncated header (0..3 bytes).
    {
        std::array<std::byte, 4> data{};
        for (std::size_t n = 0; n < 4; ++n) {
            DecoderCursor<Order> dec{
                std::span<const std::byte>{data.data(), n}};
            FlatRepeatingGroupReader<Order> reader{dec};
            CHECK(reader.Begin() == CodecStatus::kTruncated);
            CHECK(dec.Position() == 0);
        }
    }

    // 64-bit product precheck must not wrap with large 16-bit factors.
    {
        const GroupHeader header{65535, 65534};
        CHECK(EncodeGroupHeader<Order>(header, buffer) == CodecStatus::kOk);
        DecoderCursor<Order> dec{
            std::span<const std::byte>{buffer.data(), 4 + 64}};
        FlatRepeatingGroupReader<Order> reader{dec, 65535};
        CHECK(reader.Begin() == CodecStatus::kTruncated);
        CHECK(dec.Position() == 0);
    }

    // Nested reader also enforces max_group_count.
    {
        const GroupHeader header{4, 65535};
        CHECK(EncodeGroupHeader<Order>(header, buffer) == CodecStatus::kOk);
        DecoderCursor<Order> dec{std::span<const std::byte>{buffer.data(), 4}};
        NestedRepeatingGroupReader<Order> reader{dec};
        CHECK(reader.Begin() == CodecStatus::kGroupCountOverflow);
        CHECK(dec.Position() == 0);
    }
}

template <Endianness Order>
void CheckNestedRoundTrip(std::size_t offset) {
    constexpr std::uint16_t kOuterCount = 4;
    constexpr std::uint16_t kOuterBlock = 4;
    constexpr std::uint16_t kInnerBlock = 2;
    std::array<std::byte, 1024> buffer{};
    buffer.fill(kSentinel);
    const std::span<std::byte> span{buffer.data() + offset,
                                    buffer.size() - offset};

    EncoderCursor<Order> enc{span};
    RepeatingGroupWriter<Order> outer{enc};
    CHECK(outer.BeginGroup(kOuterBlock) == CodecStatus::kOk);
    CHECK(outer.Depth() == 1);

    std::uint16_t total_inner = 0;
    for (std::uint16_t o = 0; o < kOuterCount; ++o) {
        FixedBlockWriter<Order> ow;
        CHECK(outer.Next(&ow) == CodecStatus::kOk);
        CHECK(ow.template WriteScalar<std::uint32_t>(0, 1000U + o) ==
              CodecStatus::kOk);

        RepeatingGroupWriter<Order> inner;
        CHECK(outer.BeginNestedGroup(&inner, kInnerBlock) == CodecStatus::kOk);
        CHECK(inner.Depth() == 2);

        FixedBlockWriter<Order> blocked;
        CHECK(outer.Next(&blocked) == CodecStatus::kInvalidLength);
        CHECK(outer.Finish() == CodecStatus::kInvalidLength);
        RepeatingGroupWriter<Order> second_child;
        CHECK(outer.BeginNestedGroup(&second_child, 1) ==
              CodecStatus::kInvalidLength);

        const std::uint16_t inner_count =
            static_cast<std::uint16_t>(o + 1);
        total_inner = static_cast<std::uint16_t>(total_inner + inner_count);
        for (std::uint16_t k = 0; k < inner_count; ++k) {
            FixedBlockWriter<Order> iw;
            CHECK(inner.Next(&iw) == CodecStatus::kOk);
            CHECK(iw.template WriteScalar<std::uint16_t>(
                      0, static_cast<std::uint16_t>(o * 100U + k)) ==
                  CodecStatus::kOk);
        }
        CHECK(inner.Count() == inner_count);
        CHECK(inner.Finish() == CodecStatus::kOk);
        CHECK(inner.IsFinished());
    }
    CHECK(outer.Count() == kOuterCount);
    CHECK(outer.Finish() == CodecStatus::kOk);
    CHECK(outer.IsFinished());

    const std::size_t total =
        GroupHeader::kEncodedBytes +
        static_cast<std::size_t>(kOuterCount) * kOuterBlock +
        static_cast<std::size_t>(kOuterCount) * GroupHeader::kEncodedBytes +
        static_cast<std::size_t>(total_inner) * kInnerBlock;
    CHECK(enc.Written() == total);

    GroupHeader outer_header{};
    CHECK(DecodeGroupHeader<Order>(span.first(GroupHeader::kEncodedBytes),
                                   &outer_header) == CodecStatus::kOk);
    CHECK(outer_header.block_length == kOuterBlock);
    CHECK(outer_header.num_in_group == kOuterCount);

    for (std::size_t i = 0; i < offset; ++i) {
        CHECK(buffer[i] == kSentinel);
    }
    for (std::size_t i = offset + total; i < buffer.size(); ++i) {
        CHECK(buffer[i] == kSentinel);
    }

    const std::span<const std::byte> data{buffer.data() + offset, total};
    DecoderCursor<Order> dec{data};
    RepeatingGroupReader<Order> reader{dec};
    CHECK(reader.Begin() == CodecStatus::kOk);
    CHECK(reader.Depth() == 1);
    CHECK(reader.NumInGroup() == kOuterCount);
    CHECK(reader.BlockLength() == kOuterBlock);

    for (std::uint16_t o = 0; o < kOuterCount; ++o) {
        FixedBlockReader<Order> item;
        CHECK(reader.Next(&item) == CodecStatus::kOk);
        std::uint32_t v = 0;
        CHECK(item.template ReadScalar<std::uint32_t>(0, &v) ==
              CodecStatus::kOk);
        CHECK(v == 1000U + o);
        CHECK(reader.Count() == static_cast<std::uint16_t>(o + 1));

        NestedRepeatingGroupReader<Order> inner;
        CHECK(reader.EnterNestedGroup(&inner) == CodecStatus::kOk);
        CHECK(inner.Depth() == 2);
        CHECK(inner.NumInGroup() == static_cast<std::uint16_t>(o + 1));
        CHECK(inner.BlockLength() == kInnerBlock);

        FixedBlockReader<Order> blocked;
        CHECK(reader.Next(&blocked) == CodecStatus::kInvalidLength);
        CHECK(reader.Finish() == CodecStatus::kInvalidLength);

        for (std::uint16_t k = 0; k < static_cast<std::uint16_t>(o + 1); ++k) {
            FixedBlockReader<Order> iitem;
            CHECK(inner.Next(&iitem) == CodecStatus::kOk);
            std::uint16_t iv = 0;
            CHECK(iitem.template ReadScalar<std::uint16_t>(0, &iv) ==
                  CodecStatus::kOk);
            CHECK(iv == static_cast<std::uint16_t>(o * 100U + k));
        }
        FixedBlockReader<Order> extra;
        CHECK(inner.Next(&extra) == CodecStatus::kInvalidLength);
        CHECK(inner.Finish() == CodecStatus::kOk);
        CHECK(!inner.IsActive());
        CHECK(inner.Depth() == 0);
    }

    FixedBlockReader<Order> out;
    CHECK(reader.Next(&out) == CodecStatus::kInvalidLength);
    CHECK(reader.Finish() == CodecStatus::kOk);
    CHECK(dec.Position() == total);
    CHECK(dec.Remaining() == 0);
    CHECK(reader.Finish() == CodecStatus::kInvalidLength);
}

template <Endianness Order>
void CheckWriterMaxDepth() {
    std::array<std::byte, 512> buffer{};
    buffer.fill(kSentinel);
    EncoderCursor<Order> enc{buffer};

    RepeatingGroupWriter<Order> root{enc};
    std::array<RepeatingGroupWriter<Order>, 8> children{};
    RepeatingGroupWriter<Order>* levels[9] = {
        &root,       &children[0], &children[1], &children[2], &children[3],
        &children[4], &children[5], &children[6], &children[7]};
    CHECK(root.BeginGroup(1) == CodecStatus::kOk);
    CHECK(root.Depth() == 1);

    for (std::size_t d = 1; d <= 8; ++d) {
        FixedBlockWriter<Order> item;
        CHECK(levels[d - 1]->Next(&item) == CodecStatus::kOk);
        const CodecStatus status =
            levels[d - 1]->BeginNestedGroup(levels[d], 1);
        if (d < 8) {
            CHECK(status == CodecStatus::kOk);
            CHECK(levels[d]->Depth() == d + 1);
            CHECK(levels[d]->IsActive());
        } else {
            CHECK(status == CodecStatus::kMaxDepthExceeded);
            CHECK(!levels[d]->IsActive());
            CHECK(levels[d]->Depth() == 0);
        }
    }

    // Depth 8 writer is still usable after the rejected depth-9 child.
    CHECK(levels[7]->Count() == 1);
    CHECK(levels[7]->Finish() == CodecStatus::kOk);
    for (std::size_t d = 7; d-- > 0;) {
        CHECK(levels[d]->Finish() == CodecStatus::kOk);
    }
    CHECK(enc.Written() == 8 * (GroupHeader::kEncodedBytes + 1));
}

template <Endianness Order>
void CheckReaderMaxDepth() {
    constexpr std::size_t kLevels = 9;
    std::array<std::byte, 128> buffer{};
    buffer.fill(std::byte{0});

    std::size_t pos = 0;
    for (std::size_t level = 0; level < kLevels; ++level) {
        const GroupHeader header{1, 1};
        CHECK(EncodeGroupHeader<Order>(
                  header, std::span<std::byte>{buffer.data() + pos,
                                               GroupHeader::kEncodedBytes}) ==
              CodecStatus::kOk);
        pos += GroupHeader::kEncodedBytes;
        buffer[pos] = static_cast<std::byte>(level + 1);
        ++pos;
    }
    const std::size_t total = pos;

    DecoderCursor<Order> dec{std::span<const std::byte>{buffer.data(), total}};
    NestedRepeatingGroupReader<Order> root{dec};
    std::array<NestedRepeatingGroupReader<Order>, 8> children{};
    NestedRepeatingGroupReader<Order>* levels[9] = {
        &root,       &children[0], &children[1], &children[2], &children[3],
        &children[4], &children[5], &children[6], &children[7]};
    CHECK(root.Begin() == CodecStatus::kOk);
    CHECK(root.Depth() == 1);

    for (std::size_t d = 0; d < 8; ++d) {
        FixedBlockReader<Order> item;
        CHECK(levels[d]->Next(&item) == CodecStatus::kOk);
        std::uint8_t value = 0;
        CHECK(item.template ReadScalar<std::uint8_t>(0, &value) ==
              CodecStatus::kOk);
        CHECK(value == d + 1);

        const CodecStatus status =
            levels[d]->EnterNestedGroup(levels[d + 1]);
        if (d < 7) {
            CHECK(status == CodecStatus::kOk);
            CHECK(levels[d + 1]->Depth() == d + 2);
        } else {
            CHECK(status == CodecStatus::kMaxDepthExceeded);
            CHECK(!levels[d + 1]->IsActive());
        }
    }

    // Depth 8 reader still finishes cleanly after the depth-9 rejection.
    CHECK(levels[7]->Count() == 1);
    CHECK(levels[7]->Finish() == CodecStatus::kOk);
    for (std::size_t d = 7; d-- > 0;) {
        CHECK(levels[d]->Finish() == CodecStatus::kOk);
    }
    CHECK(dec.Position() == 8 * (GroupHeader::kEncodedBytes + 1));
    CHECK(dec.Remaining() == GroupHeader::kEncodedBytes + 1);
}

template <Endianness Order>
void CheckNestedCursorVarDataPosition() {
    constexpr GroupHeader kOuterHeader{2, 2};
    constexpr GroupHeader kInnerHeader{1, 2};
    std::array<std::byte, 64> buffer{};
    buffer.fill(kSentinel);

    // Outer header, then item 0 (2B fixed), VarData (2B len + 3B payload),
    // inner group header, two inner items (1B each), item 1 (2B fixed),
    // VarData (2B len + 2B payload).
    std::size_t pos = 0;
    CHECK(EncodeGroupHeader<Order>(
              kOuterHeader,
              std::span<std::byte>{buffer.data() + pos,
                                   GroupHeader::kEncodedBytes}) ==
          CodecStatus::kOk);
    pos += GroupHeader::kEncodedBytes;

    te::sbe::StoreUnaligned<std::uint16_t, Order>(buffer.data() + pos, 100);
    pos += 2;
    te::sbe::StoreUnaligned<std::uint16_t, Order>(buffer.data() + pos, 3);
    pos += 2;
    buffer[pos++] = std::byte{0xAA};
    buffer[pos++] = std::byte{0xBB};
    buffer[pos++] = std::byte{0xCC};
    const std::size_t after_var0 = pos;

    CHECK(EncodeGroupHeader<Order>(
              kInnerHeader,
              std::span<std::byte>{buffer.data() + pos,
                                   GroupHeader::kEncodedBytes}) ==
          CodecStatus::kOk);
    pos += GroupHeader::kEncodedBytes;
    buffer[pos++] = std::byte{7};
    buffer[pos++] = std::byte{8};

    te::sbe::StoreUnaligned<std::uint16_t, Order>(buffer.data() + pos, 200);
    pos += 2;
    te::sbe::StoreUnaligned<std::uint16_t, Order>(buffer.data() + pos, 2);
    pos += 2;
    buffer[pos++] = std::byte{0xDD};
    buffer[pos++] = std::byte{0xEE};
    const std::size_t total = pos;

    const std::span<const std::byte> data{buffer.data(), total};
    DecoderCursor<Order> dec{data};
    NestedRepeatingGroupReader<Order> outer{dec};
    CHECK(outer.Begin() == CodecStatus::kOk);
    CHECK(dec.Position() == GroupHeader::kEncodedBytes);

    // Item 0 fixed block is consumed by Next; cursor sits at VarData.
    FixedBlockReader<Order> item;
    CHECK(outer.Next(&item) == CodecStatus::kOk);
    CHECK(dec.Position() == GroupHeader::kEncodedBytes + 2);
    std::uint16_t v0 = 0;
    CHECK(item.template ReadScalar<std::uint16_t>(0, &v0) == CodecStatus::kOk);
    CHECK(v0 == 100);

    const std::uint16_t len0 = te::sbe::LoadUnaligned<std::uint16_t, Order>(
        dec.RemainingSpan().data());
    CHECK(len0 == 3);
    CHECK(dec.Advance(2) == CodecStatus::kOk);
    const std::span<const std::byte> payload0 = dec.RemainingSpan().first(len0);
    CHECK(payload0.size() == 3);
    CHECK(payload0[0] == std::byte{0xAA});
    CHECK(payload0[1] == std::byte{0xBB});
    CHECK(payload0[2] == std::byte{0xCC});
    CHECK(dec.Advance(len0) == CodecStatus::kOk);
    CHECK(dec.Position() == after_var0);

    NestedRepeatingGroupReader<Order> inner;
    CHECK(outer.EnterNestedGroup(&inner) == CodecStatus::kOk);
    CHECK(inner.Depth() == 2);
    CHECK(inner.NumInGroup() == 2);
    CHECK(inner.BlockLength() == 1);

    FixedBlockReader<Order> inner_item;
    CHECK(inner.Next(&inner_item) == CodecStatus::kOk);
    std::uint8_t iv0 = 0;
    CHECK(inner_item.template ReadScalar<std::uint8_t>(0, &iv0) ==
          CodecStatus::kOk);
    CHECK(iv0 == 7);
    CHECK(inner.Next(&inner_item) == CodecStatus::kOk);
    std::uint8_t iv1 = 0;
    CHECK(inner_item.template ReadScalar<std::uint8_t>(0, &iv1) ==
          CodecStatus::kOk);
    CHECK(iv1 == 8);
    CHECK(inner.Finish() == CodecStatus::kOk);
    CHECK(dec.Position() == after_var0 + GroupHeader::kEncodedBytes + 2);

    // Outer item 1 follows immediately; Next lands exactly on its VarData.
    CHECK(outer.Next(&item) == CodecStatus::kOk);
    std::uint16_t v1 = 0;
    CHECK(item.template ReadScalar<std::uint16_t>(0, &v1) == CodecStatus::kOk);
    CHECK(v1 == 200);
    const std::size_t item1_var_pos =
        after_var0 + GroupHeader::kEncodedBytes + 2 + 2;
    CHECK(dec.Position() == item1_var_pos);

    const std::uint16_t len1 = te::sbe::LoadUnaligned<std::uint16_t, Order>(
        dec.RemainingSpan().data());
    CHECK(len1 == 2);
    CHECK(dec.Advance(2) == CodecStatus::kOk);
    CHECK(dec.RemainingSpan()[0] == std::byte{0xDD});
    CHECK(dec.RemainingSpan()[1] == std::byte{0xEE});
    CHECK(dec.Advance(len1) == CodecStatus::kOk);
    CHECK(dec.Position() == total);
    CHECK(dec.Remaining() == 0);
    CHECK(outer.Finish() == CodecStatus::kOk);
    CHECK(dec.Position() == total);

    // Nested groups allow block_length == 0 with num_in_group > 0.
    std::array<std::byte, GroupHeader::kEncodedBytes> zero_body{};
    CHECK(EncodeGroupHeader<Order>(
              GroupHeader{0, 2},
              std::span<std::byte>{zero_body.data(),
                                   GroupHeader::kEncodedBytes}) ==
          CodecStatus::kOk);
    DecoderCursor<Order> zdec{std::span<const std::byte>{zero_body.data(),
                                                         zero_body.size()}};
    NestedRepeatingGroupReader<Order> zreader{zdec};
    CHECK(zreader.Begin() == CodecStatus::kOk);
    CHECK(zreader.Next(&item) == CodecStatus::kOk);
    CHECK(item.BlockLength() == 0);
    CHECK(zreader.Next(&item) == CodecStatus::kOk);
    CHECK(zreader.Next(&item) == CodecStatus::kInvalidLength);
    CHECK(zreader.Finish() == CodecStatus::kOk);
    CHECK(zdec.Position() == GroupHeader::kEncodedBytes);
}

template <Endianness Order>
void CheckWriterLockAndBackfill() {
    std::array<std::byte, 128> buffer{};
    buffer.fill(kSentinel);
    EncoderCursor<Order> enc{buffer};
    RepeatingGroupWriter<Order> writer{enc};

    CHECK(writer.Finish() == CodecStatus::kInvalidLength);
    FixedBlockWriter<Order> item;
    CHECK(writer.Next(&item) == CodecStatus::kInvalidLength);
    RepeatingGroupWriter<Order> child;
    CHECK(writer.BeginNestedGroup(&child, 2) == CodecStatus::kInvalidLength);
    CHECK(enc.Position() == 0);

    CHECK(writer.BeginGroup(4) == CodecStatus::kOk);
    CHECK(enc.Position() == GroupHeader::kEncodedBytes);
    CHECK(writer.BeginGroup(4) == CodecStatus::kInvalidLength);
    CHECK(enc.Position() == GroupHeader::kEncodedBytes);

    CHECK(writer.Next(&item) == CodecStatus::kOk);
    CHECK(item.template WriteScalar<std::uint16_t>(0, 7) == CodecStatus::kOk);
    CHECK(writer.Next(&item) == CodecStatus::kOk);
    CHECK(item.template WriteScalar<std::uint16_t>(0, 9) == CodecStatus::kOk);
    CHECK(writer.Count() == 2);
    CHECK(writer.Finish() == CodecStatus::kOk);
    CHECK(writer.IsFinished());
    CHECK(writer.NumInGroup() == 2);

    const std::size_t end_pos = enc.Written();
    CHECK(end_pos == GroupHeader::kEncodedBytes + std::size_t{2} * 4);
    GroupHeader header{};
    CHECK(DecodeGroupHeader<Order>(
              std::span<const std::byte>{buffer.data(),
                                         GroupHeader::kEncodedBytes},
              &header) == CodecStatus::kOk);
    CHECK(header.block_length == 4);
    CHECK(header.num_in_group == 2);

    // Finished writer is locked; no cross-level or cursor mutation allowed.
    CHECK(writer.Next(&item) == CodecStatus::kInvalidLength);
    CHECK(writer.Finish() == CodecStatus::kInvalidLength);
    CHECK(writer.BeginNestedGroup(&child, 2) == CodecStatus::kInvalidLength);
    CHECK(writer.BeginGroup(2) == CodecStatus::kInvalidLength);
    CHECK(enc.Position() == end_pos);
    for (std::size_t i = end_pos; i < buffer.size(); ++i) {
        CHECK(buffer[i] == kSentinel);
    }

    // Empty group backfills num_in_group = 0.
    std::array<std::byte, 16> zero{};
    zero.fill(kSentinel);
    EncoderCursor<Order> enc0{zero};
    RepeatingGroupWriter<Order> empty_writer{enc0};
    CHECK(empty_writer.BeginGroup(6) == CodecStatus::kOk);
    CHECK(empty_writer.Finish() == CodecStatus::kOk);
    CHECK(enc0.Written() == GroupHeader::kEncodedBytes);
    GroupHeader zero_header{};
    CHECK(DecodeGroupHeader<Order>(
              std::span<const std::byte>{zero.data(),
                                         GroupHeader::kEncodedBytes},
              &zero_header) == CodecStatus::kOk);
    CHECK(zero_header.block_length == 6);
    CHECK(zero_header.num_in_group == 0);
}

template <Endianness Order>
void CheckTruncationAndOverflow() {
    // Writer header overflow.
    {
        std::array<std::byte, 3> small{};
        small.fill(kSentinel);
        EncoderCursor<Order> enc{small};
        RepeatingGroupWriter<Order> writer{enc};
        CHECK(writer.BeginGroup(4) == CodecStatus::kOverflow);
        CHECK(enc.Position() == 0);
        CHECK(!writer.IsActive());
        for (const std::byte b : small) {
            CHECK(b == kSentinel);
        }
    }

    // Writer body overflow (second item does not fit).
    {
        std::array<std::byte, GroupHeader::kEncodedBytes + 3> buffer{};
        buffer.fill(kSentinel);
        EncoderCursor<Order> enc{buffer};
        RepeatingGroupWriter<Order> writer{enc};
        CHECK(writer.BeginGroup(2) == CodecStatus::kOk);
        FixedBlockWriter<Order> item;
        CHECK(writer.Next(&item) == CodecStatus::kOk);
        CHECK(writer.Count() == 1);
        CHECK(writer.Next(&item) == CodecStatus::kOverflow);
        CHECK(writer.Count() == 1);
        CHECK(writer.Finish() == CodecStatus::kOk);
        CHECK(enc.Written() == GroupHeader::kEncodedBytes + 2);
        GroupHeader header{};
        CHECK(DecodeGroupHeader<Order>(
                  std::span<const std::byte>{buffer.data(),
                                             GroupHeader::kEncodedBytes},
                  &header) == CodecStatus::kOk);
        CHECK(header.num_in_group == 1);
        CHECK(buffer[GroupHeader::kEncodedBytes + 2] == kSentinel);
    }

    // Writer nested child header overflow.
    {
        std::array<std::byte, GroupHeader::kEncodedBytes + 2 + 2> buffer{};
        buffer.fill(kSentinel);
        EncoderCursor<Order> enc{buffer};
        RepeatingGroupWriter<Order> writer{enc};
        CHECK(writer.BeginGroup(2) == CodecStatus::kOk);
        FixedBlockWriter<Order> item;
        CHECK(writer.Next(&item) == CodecStatus::kOk);
        RepeatingGroupWriter<Order> child;
        CHECK(writer.BeginNestedGroup(&child, 1) == CodecStatus::kOverflow);
        CHECK(enc.Position() == GroupHeader::kEncodedBytes + 2);
        CHECK(!child.IsActive());
        CHECK(writer.Finish() == CodecStatus::kOk);
        CHECK(enc.Written() == GroupHeader::kEncodedBytes + 2);
    }

    // Reader broken header (0..3 bytes).
    {
        std::array<std::byte, 4> buffer{};
        for (std::size_t n = 0; n < 4; ++n) {
            DecoderCursor<Order> dec{
                std::span<const std::byte>{buffer.data(), n}};
            NestedRepeatingGroupReader<Order> reader{dec};
            CHECK(reader.Begin() == CodecStatus::kTruncated);
            CHECK(dec.Position() == 0);
        }
    }

    // Nested body truncated: second item missing; Finish also rejects unread items.
    {
        std::array<std::byte, 8> buffer{};
        buffer.fill(std::byte{0});
        const GroupHeader header{4, 2};
        CHECK(EncodeGroupHeader<Order>(header, buffer) == CodecStatus::kOk);
        DecoderCursor<Order> dec{buffer};
        NestedRepeatingGroupReader<Order> reader{dec};
        CHECK(reader.Begin() == CodecStatus::kOk);
        FixedBlockReader<Order> item;
        CHECK(reader.Next(&item) == CodecStatus::kOk);
        CHECK(item.BlockLength() == 4);
        CHECK(reader.Count() == 1);
        CHECK(reader.Finish() == CodecStatus::kInvalidLength);
        CHECK(reader.Next(&item) == CodecStatus::kTruncated);
        CHECK(reader.Finish() == CodecStatus::kInvalidLength);
    }

    // Nested body truncated: first item missing entirely.
    {
        std::array<std::byte, GroupHeader::kEncodedBytes> buffer{};
        const GroupHeader header{4, 1};
        CHECK(EncodeGroupHeader<Order>(header, buffer) == CodecStatus::kOk);
        DecoderCursor<Order> dec{buffer};
        NestedRepeatingGroupReader<Order> reader{dec};
        CHECK(reader.Begin() == CodecStatus::kOk);
        FixedBlockReader<Order> item;
        CHECK(reader.Next(&item) == CodecStatus::kTruncated);
        CHECK(dec.Position() == GroupHeader::kEncodedBytes);
    }
}

template <Endianness Order>
void CheckWriterCountLimit() {
    std::array<std::byte, 128> buffer{};
    buffer.fill(kSentinel);
    EncoderCursor<Order> enc{buffer};
    RepeatingGroupWriter<Order> writer{enc, 0, kDefaultMaxGroupDepth, 2};
    CHECK(writer.BeginGroup(1) == CodecStatus::kOk);
    FixedBlockWriter<Order> item;
    CHECK(writer.Next(&item) == CodecStatus::kOk);
    CHECK(writer.Next(&item) == CodecStatus::kOk);
    CHECK(writer.Next(&item) == CodecStatus::kGroupCountOverflow);
    CHECK(writer.Count() == 2);
    CHECK(writer.Finish() == CodecStatus::kOk);
    CHECK(enc.Written() == GroupHeader::kEncodedBytes + 2);
}

}  // namespace

int main() {
    static_assert(kDefaultMaxGroupDepth == 8);
    static_assert(kDefaultMaxGroupCount == 4096);
    static_assert(GroupHeader::kEncodedBytes == 4);

    CheckGroupHeaderCodec<Endianness::kLittle>();
    CheckGroupHeaderCodec<Endianness::kBig>();

    for (const std::size_t offset : {std::size_t{0}, std::size_t{1},
                                     std::size_t{3}, std::size_t{7}}) {
        for (const std::uint16_t count :
             {std::uint16_t{0}, std::uint16_t{1}, std::uint16_t{100}}) {
            CheckFlatRoundTrip<Endianness::kLittle>(offset, count);
            CheckFlatRoundTrip<Endianness::kBig>(offset, count);
        }
    }

    CheckFlatRandomAccess<Endianness::kLittle>();
    CheckFlatRandomAccess<Endianness::kBig>();
    CheckFlatValidation<Endianness::kLittle>();
    CheckFlatValidation<Endianness::kBig>();

    for (const std::size_t offset : {std::size_t{0}, std::size_t{1},
                                     std::size_t{3}, std::size_t{7}}) {
        CheckNestedRoundTrip<Endianness::kLittle>(offset);
        CheckNestedRoundTrip<Endianness::kBig>(offset);
    }

    CheckWriterMaxDepth<Endianness::kLittle>();
    CheckWriterMaxDepth<Endianness::kBig>();
    CheckReaderMaxDepth<Endianness::kLittle>();
    CheckReaderMaxDepth<Endianness::kBig>();
    CheckNestedCursorVarDataPosition<Endianness::kLittle>();
    CheckNestedCursorVarDataPosition<Endianness::kBig>();
    CheckWriterLockAndBackfill<Endianness::kLittle>();
    CheckWriterLockAndBackfill<Endianness::kBig>();
    CheckTruncationAndOverflow<Endianness::kLittle>();
    CheckTruncationAndOverflow<Endianness::kBig>();
    CheckWriterCountLimit<Endianness::kLittle>();
    CheckWriterCountLimit<Endianness::kBig>();

    if (g_failures != 0) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("repeating_group_test: all checks passed\n");
    return 0;
}
