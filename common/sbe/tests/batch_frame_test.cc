#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include <te/sbe/batch_frame.h>
#include <te/sbe/endian.h>
#include <te/sbe/fixed_block.h>
#include <te/sbe/message_header.h>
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

using te::sbe::BatchFrameCodec;
using te::sbe::BatchFrameReader;
using te::sbe::BatchFrameWriter;
using te::sbe::CodecStatus;
using te::sbe::DecoderCursor;
using te::sbe::EncoderCursor;
using te::sbe::Endianness;
using te::sbe::FixedBlockReader;
using te::sbe::FixedBlockWriter;
using te::sbe::FlatRepeatingGroupReader;
using te::sbe::kBatchFrameEntryLengthPrefixBytes;
using te::sbe::kDefaultMaxBatchEntryBytes;
using te::sbe::kDefaultMaxGroupCount;
using te::sbe::kDefaultMaxGroupDepth;
using te::sbe::LoadUnaligned;
using te::sbe::MessageHeader;
using te::sbe::RepeatingGroupReader;
using te::sbe::RepeatingGroupWriter;
using te::sbe::StoreUnaligned;
using te::sbe::VarDataReader32;
using te::sbe::VarDataWriter32;

constexpr std::byte kSentinel{0xA5};

unsigned ByteValue(std::byte value) {
    return std::to_integer<unsigned>(value);
}

constexpr std::uint16_t kSchemaExecution = 100;
constexpr std::uint16_t kSchemaOrderBook = 200;
constexpr std::uint16_t kTemplateHeartbeat = 1;
constexpr std::uint16_t kTemplateTrade = 2;
constexpr std::uint16_t kTemplateFlatGroup = 1;
constexpr std::uint16_t kTemplateNestedGroup = 3;
constexpr std::uint16_t kBlockLength = 8;
constexpr std::uint16_t kFlatItemBlockLength = 8;
constexpr std::uint16_t kParentBlockLength = 4;
constexpr std::uint16_t kChildBlockLength = 4;

struct FlatItem {
    std::uint32_t price{0};
    std::uint16_t qty{0};
    std::uint16_t flags{0};
};

struct ChildItem {
    std::uint16_t a{0};
    std::uint16_t b{0};
};

struct ParentItem {
    std::uint32_t parent_id{0};
    std::vector<ChildItem> children;
};

struct ExpectedMessage {
    MessageHeader header{};
    std::uint32_t id{0};
    std::uint32_t tag{0};
    std::vector<std::byte> var_data;
    std::vector<FlatItem> flat_items;
    std::vector<ParentItem> parents;
};

template <Endianness Order>
CodecStatus EncodeMessage(EncoderCursor<Order>& enc,
                          const ExpectedMessage& message) {
    CodecStatus status = enc.WriteHeader(message.header);
    if (status != CodecStatus::kOk) {
        return status;
    }
    status = enc.EnterBlock(message.header.block_length);
    if (status != CodecStatus::kOk) {
        return status;
    }
    status = enc.template WriteScalar<std::uint32_t>(0, message.id);
    if (status != CodecStatus::kOk) {
        return status;
    }
    status = enc.template WriteScalar<std::uint32_t>(4, message.tag);
    if (status != CodecStatus::kOk) {
        return status;
    }
    status = enc.FinishBlock();
    if (status != CodecStatus::kOk) {
        return status;
    }

    if (message.header.schema_id == kSchemaOrderBook &&
        message.header.template_id == kTemplateFlatGroup) {
        RepeatingGroupWriter<Order> group{enc};
        status = group.BeginGroup(kFlatItemBlockLength);
        if (status != CodecStatus::kOk) {
            return status;
        }
        for (const FlatItem& item : message.flat_items) {
            FixedBlockWriter<Order> block;
            status = group.Next(&block);
            if (status != CodecStatus::kOk) {
                return status;
            }
            status = block.template WriteScalar<std::uint32_t>(0, item.price);
            if (status != CodecStatus::kOk) {
                return status;
            }
            status = block.template WriteScalar<std::uint16_t>(4, item.qty);
            if (status != CodecStatus::kOk) {
                return status;
            }
            status = block.template WriteScalar<std::uint16_t>(6, item.flags);
            if (status != CodecStatus::kOk) {
                return status;
            }
        }
        status = group.Finish();
        if (status != CodecStatus::kOk) {
            return status;
        }
    } else if (message.header.schema_id == kSchemaOrderBook &&
               message.header.template_id == kTemplateNestedGroup) {
        RepeatingGroupWriter<Order> parent{enc};
        status = parent.BeginGroup(kParentBlockLength);
        if (status != CodecStatus::kOk) {
            return status;
        }
        for (const ParentItem& parent_item : message.parents) {
            FixedBlockWriter<Order> parent_block;
            status = parent.Next(&parent_block);
            if (status != CodecStatus::kOk) {
                return status;
            }
            status =
                parent_block.template WriteScalar<std::uint32_t>(0, parent_item.parent_id);
            if (status != CodecStatus::kOk) {
                return status;
            }

            RepeatingGroupWriter<Order> child;
            status = parent.BeginNestedGroup(&child, kChildBlockLength);
            if (status != CodecStatus::kOk) {
                return status;
            }
            for (const ChildItem& child_item : parent_item.children) {
                FixedBlockWriter<Order> child_block;
                status = child.Next(&child_block);
                if (status != CodecStatus::kOk) {
                    return status;
                }
                status = child_block.template WriteScalar<std::uint16_t>(0, child_item.a);
                if (status != CodecStatus::kOk) {
                    return status;
                }
                status = child_block.template WriteScalar<std::uint16_t>(2, child_item.b);
                if (status != CodecStatus::kOk) {
                    return status;
                }
            }
            status = child.Finish();
            if (status != CodecStatus::kOk) {
                return status;
            }
        }
        status = parent.Finish();
        if (status != CodecStatus::kOk) {
            return status;
        }
    }

    return VarDataWriter32<Order>::Write(
        enc, std::span<const std::byte>{message.var_data.data(),
                                        message.var_data.size()});
}

template <Endianness Order>
void VerifyMessage(std::span<const std::byte> message,
                   const ExpectedMessage& expected) {
    DecoderCursor<Order> dec{message};
    MessageHeader header{};
    CHECK(dec.ReadHeader(&header) == CodecStatus::kOk);
    CHECK(header.block_length == expected.header.block_length);
    CHECK(header.template_id == expected.header.template_id);
    CHECK(header.schema_id == expected.header.schema_id);
    CHECK(header.version == expected.header.version);

    CHECK(dec.EnterBlock(header.block_length, header.version) == CodecStatus::kOk);
    std::uint32_t id = 0;
    std::uint32_t tag = 0;
    CHECK(dec.template ReadScalar<std::uint32_t>(0, &id) == CodecStatus::kOk);
    CHECK(dec.template ReadScalar<std::uint32_t>(4, &tag) == CodecStatus::kOk);
    CHECK(dec.FinishBlock() == CodecStatus::kOk);
    CHECK(id == expected.id);
    CHECK(tag == expected.tag);

    if (header.schema_id == kSchemaOrderBook &&
        header.template_id == kTemplateFlatGroup) {
        FlatRepeatingGroupReader<Order> group{dec, kDefaultMaxGroupCount,
                                              header.version};
        CHECK(group.Begin() == CodecStatus::kOk);
        CHECK(group.NumInGroup() == expected.flat_items.size());
        for (std::size_t i = 0; i < expected.flat_items.size(); ++i) {
            FixedBlockReader<Order> item;
            CHECK(group.Next(&item) == CodecStatus::kOk);
            std::uint32_t price = 0;
            std::uint16_t qty = 0;
            std::uint16_t flags = 0;
            CHECK(item.template ReadScalar<std::uint32_t>(0, &price) ==
                  CodecStatus::kOk);
            CHECK(item.template ReadScalar<std::uint16_t>(4, &qty) ==
                  CodecStatus::kOk);
            CHECK(item.template ReadScalar<std::uint16_t>(6, &flags) ==
                  CodecStatus::kOk);
            CHECK(price == expected.flat_items[i].price);
            CHECK(qty == expected.flat_items[i].qty);
            CHECK(flags == expected.flat_items[i].flags);
        }
        CHECK(group.Finish() == CodecStatus::kOk);
    } else if (header.schema_id == kSchemaOrderBook &&
               header.template_id == kTemplateNestedGroup) {
        RepeatingGroupReader<Order> parent{dec, 0, kDefaultMaxGroupDepth,
                                           kDefaultMaxGroupCount, header.version};
        CHECK(parent.Begin() == CodecStatus::kOk);
        CHECK(parent.NumInGroup() == expected.parents.size());
        for (const ParentItem& parent_item : expected.parents) {
            FixedBlockReader<Order> parent_block;
            CHECK(parent.Next(&parent_block) == CodecStatus::kOk);
            std::uint32_t parent_id = 0;
            CHECK(parent_block.template ReadScalar<std::uint32_t>(0, &parent_id) ==
                  CodecStatus::kOk);
            CHECK(parent_id == parent_item.parent_id);

            RepeatingGroupReader<Order> child;
            CHECK(parent.EnterNestedGroup(&child) == CodecStatus::kOk);
            CHECK(child.NumInGroup() == parent_item.children.size());
            for (const ChildItem& child_item : parent_item.children) {
                FixedBlockReader<Order> child_block;
                CHECK(child.Next(&child_block) == CodecStatus::kOk);
                std::uint16_t a = 0;
                std::uint16_t b = 0;
                CHECK(child_block.template ReadScalar<std::uint16_t>(0, &a) ==
                      CodecStatus::kOk);
                CHECK(child_block.template ReadScalar<std::uint16_t>(2, &b) ==
                      CodecStatus::kOk);
                CHECK(a == child_item.a);
                CHECK(b == child_item.b);
            }
            CHECK(child.Finish() == CodecStatus::kOk);
        }
        CHECK(parent.Finish() == CodecStatus::kOk);
    }

    std::span<const std::byte> var_data{};
    CHECK(VarDataReader32<Order>::Read(dec, &var_data) == CodecStatus::kOk);
    CHECK(var_data.size() == expected.var_data.size());
    for (std::size_t i = 0;
         i < var_data.size() && i < expected.var_data.size(); ++i) {
        CHECK(var_data[i] == expected.var_data[i]);
    }
    CHECK(dec.Remaining() == 0);
}

ExpectedMessage MakeMessage(int index) {
    ExpectedMessage message{};
    const int kind = index % 4;
    message.id = static_cast<std::uint32_t>(index + 1000);
    message.tag = static_cast<std::uint32_t>(index * 7 + 3);

    const std::size_t var_len =
        (index % 5 == 0) ? 0U : static_cast<std::size_t>((index * 13) % 29 + 1);
    message.var_data.resize(var_len);
    for (std::size_t i = 0; i < var_len; ++i) {
        message.var_data[i] = static_cast<std::byte>(
            (index * 31 + static_cast<int>(i) * 17 + 5) & 0xFF);
    }

    switch (kind) {
        case 0:
            message.header =
                MessageHeader{kBlockLength, kTemplateHeartbeat, kSchemaExecution, 1};
            break;
        case 1:
            message.header =
                MessageHeader{kBlockLength, kTemplateTrade, kSchemaExecution, 2};
            break;
        case 2: {
            message.header =
                MessageHeader{kBlockLength, kTemplateFlatGroup, kSchemaOrderBook, 1};
            const std::size_t count = static_cast<std::size_t>((index / 4) % 6);
            message.flat_items.reserve(count);
            for (std::size_t i = 0; i < count; ++i) {
                message.flat_items.push_back(FlatItem{
                    static_cast<std::uint32_t>(index * 100 + static_cast<int>(i)),
                    static_cast<std::uint16_t>(i + 1),
                    static_cast<std::uint16_t>(i * 3)});
            }
            break;
        }
        case 3: {
            message.header = MessageHeader{kBlockLength, kTemplateNestedGroup,
                                           kSchemaOrderBook, 3};
            const std::size_t parent_count =
                static_cast<std::size_t>((index / 4) % 4);
            message.parents.reserve(parent_count);
            for (std::size_t p = 0; p < parent_count; ++p) {
                ParentItem item{};
                item.parent_id =
                    static_cast<std::uint32_t>(index * 10 + static_cast<int>(p));
                const std::size_t child_count = static_cast<std::size_t>(
                    (index / 4 + static_cast<int>(p)) % 4);
                item.children.reserve(child_count);
                for (std::size_t c = 0; c < child_count; ++c) {
                    item.children.push_back(ChildItem{
                        static_cast<std::uint16_t>(
                            index + static_cast<int>(p) + static_cast<int>(c)),
                        static_cast<std::uint16_t>(p * 10 + c)});
                }
                message.parents.push_back(std::move(item));
            }
            break;
        }
        default:
            break;
    }
    return message;
}

void TestCompileTimeContract() {
    static_assert(kBatchFrameEntryLengthPrefixBytes == 4);
    static_assert(kDefaultMaxBatchEntryBytes == 16U * 1024U * 1024U);
    static_assert(BatchFrameWriter<>::kEntryLengthPrefixBytes == 4);
    static_assert(BatchFrameWriter<>::kDefaultMaxEntryBytes == 16U * 1024U * 1024U);
    static_assert(BatchFrameReader<>::kEntryLengthPrefixBytes == 4);
    static_assert(BatchFrameReader<>::kDefaultMaxEntryBytes == 16U * 1024U * 1024U);
    static_assert(BatchFrameCodec<>::kEntryLengthPrefixBytes == 4);
    static_assert(BatchFrameCodec<>::kDefaultMaxEntryBytes == 16U * 1024U * 1024U);
    static_assert(std::is_same_v<BatchFrameCodec<>::Writer, BatchFrameWriter<>>);
    static_assert(std::is_same_v<BatchFrameCodec<>::Reader, BatchFrameReader<>>);
    static_assert(std::is_same_v<BatchFrameCodec<Endianness::kBig>::Writer,
                                 BatchFrameWriter<Endianness::kBig>>);
    static_assert(std::is_same_v<BatchFrameCodec<Endianness::kBig>::Reader,
                                 BatchFrameReader<Endianness::kBig>>);
    static_assert(noexcept(std::declval<BatchFrameWriter<>&>().Append(
        std::span<const std::byte>{})));
    static_assert(noexcept(std::declval<BatchFrameWriter<>&>().AppendEncoded(
        [](std::span<std::byte>, std::size_t*) noexcept {
            return CodecStatus::kOk;
        })));
    static_assert(noexcept(std::declval<BatchFrameWriter<>&>().WrittenBytes()));
    static_assert(noexcept(std::declval<BatchFrameWriter<>&>().Remaining()));
    static_assert(noexcept(std::declval<BatchFrameWriter<>&>().Count()));
    static_assert(noexcept(std::declval<BatchFrameWriter<>&>().Data()));
    static_assert(noexcept(std::declval<BatchFrameWriter<>&>().Reset()));
    static_assert(noexcept(std::declval<BatchFrameReader<>&>().HasNext()));
    static_assert(noexcept(std::declval<BatchFrameReader<>&>().Next(nullptr)));
    static_assert(noexcept(std::declval<BatchFrameReader<>&>().Offset()));
    static_assert(noexcept(std::declval<BatchFrameReader<>&>().Remaining()));
    static_assert(noexcept(std::declval<BatchFrameReader<>&>().Reset()));
    CHECK(true);
}

template <Endianness Order>
void TestWireLayout() {
    std::array<std::byte, 16> buffer{};
    buffer.fill(kSentinel);
    BatchFrameWriter<Order> writer{std::span<std::byte>{buffer}};
    const std::array<std::byte, 3> payload{std::byte{0x11}, std::byte{0x22},
                                           std::byte{0x33}};
    CHECK(writer.Append(std::span<const std::byte>{payload}) == CodecStatus::kOk);
    CHECK(writer.WrittenBytes() == 7);
    CHECK(writer.Remaining() == 9);
    CHECK(writer.Count() == 1);
    CHECK(writer.Data().size() == 7);
    CHECK(writer.Data().data() == buffer.data());

    if constexpr (Order == Endianness::kLittle) {
        CHECK(ByteValue(buffer[0]) == 0x03U);
        CHECK(ByteValue(buffer[1]) == 0x00U);
        CHECK(ByteValue(buffer[2]) == 0x00U);
        CHECK(ByteValue(buffer[3]) == 0x00U);
    } else {
        CHECK(ByteValue(buffer[0]) == 0x00U);
        CHECK(ByteValue(buffer[1]) == 0x00U);
        CHECK(ByteValue(buffer[2]) == 0x00U);
        CHECK(ByteValue(buffer[3]) == 0x03U);
    }
    for (std::size_t i = 0; i < payload.size(); ++i) {
        CHECK(buffer[4 + i] == payload[i]);
    }
    for (std::size_t i = 7; i < buffer.size(); ++i) {
        CHECK(buffer[i] == kSentinel);
    }

    // Multi-byte length prefix byte order check (0x0102 == 258).
    {
        std::array<std::byte, 4 + 258> wide{};
        wide.fill(kSentinel);
        BatchFrameWriter<Order> wide_writer{std::span<std::byte>{wide}};
        const std::array<std::byte, 258> wide_payload{};
        CHECK(wide_writer.Append(std::span<const std::byte>{wide_payload}) ==
              CodecStatus::kOk);
        if constexpr (Order == Endianness::kLittle) {
            CHECK(ByteValue(wide[0]) == 0x02U);
            CHECK(ByteValue(wide[1]) == 0x01U);
            CHECK(ByteValue(wide[2]) == 0x00U);
            CHECK(ByteValue(wide[3]) == 0x00U);
        } else {
            CHECK(ByteValue(wide[0]) == 0x00U);
            CHECK(ByteValue(wide[1]) == 0x00U);
            CHECK(ByteValue(wide[2]) == 0x01U);
            CHECK(ByteValue(wide[3]) == 0x02U);
        }
    }

    BatchFrameReader<Order> reader{writer.Data()};
    CHECK(reader.HasNext());
    CHECK(reader.Offset() == 0);
    CHECK(reader.Remaining() == 7);
    std::span<const std::byte> message{};
    CHECK(reader.Next(&message) == CodecStatus::kOk);
    CHECK(message.size() == payload.size());
    CHECK(message.data() == buffer.data() + 4);
    for (std::size_t i = 0; i < payload.size(); ++i) {
        CHECK(message[i] == payload[i]);
    }
    CHECK(reader.Offset() == 7);
    CHECK(reader.Remaining() == 0);
    CHECK(!reader.HasNext());

    reader.Reset();
    CHECK(reader.Offset() == 0);
    CHECK(reader.Remaining() == 7);
    CHECK(reader.HasNext());

    writer.Reset();
    CHECK(writer.WrittenBytes() == 0);
    CHECK(writer.Count() == 0);
    CHECK(writer.Remaining() == buffer.size());
    CHECK(writer.Data().empty());
}

template <Endianness Order>
void TestAcceptance() {
    constexpr std::size_t kMessageCount = 128;
    std::array<ExpectedMessage, kMessageCount> expected{};
    for (std::size_t i = 0; i < kMessageCount; ++i) {
        expected[i] = MakeMessage(static_cast<int>(i));
    }

    std::array<std::byte, 32 * 1024> buffer{};
    buffer.fill(kSentinel);

    BatchFrameWriter<Order> writer{std::span<std::byte>{buffer}};
    for (std::size_t i = 0; i < kMessageCount; ++i) {
        const ExpectedMessage& message = expected[i];
        const CodecStatus status = writer.AppendEncoded(
            [&message](std::span<std::byte> slot, std::size_t* out_written) noexcept {
                EncoderCursor<Order> enc{slot};
                const CodecStatus encode_status = EncodeMessage<Order>(enc, message);
                *out_written = enc.Written();
                return encode_status;
            });
        CHECK(status == CodecStatus::kOk);
    }
    CHECK(writer.Count() == kMessageCount);

    const std::span<const std::byte> packed = writer.Data();
    CHECK(packed.size() == writer.WrittenBytes());
    CHECK(packed.size() > 0);
    CHECK(writer.WrittenBytes() <= buffer.size());
    for (std::size_t i = packed.size(); i < buffer.size(); ++i) {
        CHECK(buffer[i] == kSentinel);
    }

    const std::vector<std::byte> snapshot(packed.begin(), packed.end());
    BatchFrameReader<Order> reader{packed};
    CHECK(reader.HasNext());
    CHECK(reader.Offset() == 0);
    CHECK(reader.Remaining() == packed.size());

    // Single read-only pass over all 128 heterogeneous entries.
    std::size_t decoded_count = 0;
    while (reader.HasNext()) {
        std::span<const std::byte> message{};
        const CodecStatus status = reader.Next(&message);
        CHECK(status == CodecStatus::kOk);
        if (status != CodecStatus::kOk) {
            break;
        }
        CHECK(decoded_count < kMessageCount);
        if (decoded_count < kMessageCount) {
            VerifyMessage<Order>(message, expected[decoded_count]);
        }
        // Zero-copy: decoded bytes must alias the single pre-allocated buffer.
        CHECK(message.data() >= buffer.data());
        CHECK(message.data() + message.size() <= buffer.data() + packed.size());
        ++decoded_count;
    }
    CHECK(decoded_count == kMessageCount);
    CHECK(reader.Offset() == packed.size());
    CHECK(reader.Remaining() == 0);
    CHECK(!reader.HasNext());

    // Input immutability: decoding must not modify the packed buffer.
    for (std::size_t i = 0; i < packed.size(); ++i) {
        CHECK(buffer[i] == snapshot[i]);
    }

    reader.Reset();
    CHECK(reader.Offset() == 0);
    CHECK(reader.Remaining() == packed.size());
    CHECK(reader.HasNext());
    std::size_t second_pass_count = 0;
    while (reader.HasNext()) {
        std::span<const std::byte> message{};
        CHECK(reader.Next(&message) == CodecStatus::kOk);
        ++second_pass_count;
    }
    CHECK(second_pass_count == kMessageCount);
}

void TestAppendOverflow() {
    std::array<std::byte, 20> buffer{};
    buffer.fill(kSentinel);
    BatchFrameWriter<> writer{std::span<std::byte>{buffer}};

    std::array<std::byte, 10> first{};
    for (std::size_t i = 0; i < first.size(); ++i) {
        first[i] = static_cast<std::byte>(i + 1);
    }
    CHECK(writer.Append(std::span<const std::byte>{first}) == CodecStatus::kOk);
    CHECK(writer.WrittenBytes() == 14);
    CHECK(writer.Count() == 1);
    CHECK(writer.Remaining() == 6);

    // Needs 4 + 3 = 7 bytes but only 6 remain: no partial prefix may be written.
    const std::array<std::byte, 3> second{std::byte{0xAA}, std::byte{0xBB},
                                          std::byte{0xCC}};
    CHECK(writer.Append(std::span<const std::byte>{second}) ==
          CodecStatus::kOverflow);
    CHECK(writer.WrittenBytes() == 14);
    CHECK(writer.Count() == 1);
    for (std::size_t i = 14; i < buffer.size(); ++i) {
        CHECK(buffer[i] == kSentinel);
    }

    // Exactly fits: 6 remaining -> 4 + 2.
    const std::array<std::byte, 2> fits{std::byte{0xDE}, std::byte{0xAD}};
    CHECK(writer.Append(std::span<const std::byte>{fits}) == CodecStatus::kOk);
    CHECK(writer.WrittenBytes() == 20);
    CHECK(writer.Count() == 2);
    CHECK(writer.Remaining() == 0);
    CHECK(writer.Append(std::span<const std::byte>{}) == CodecStatus::kOverflow);
    CHECK(writer.WrittenBytes() == 20);
    CHECK(writer.Count() == 2);

    // Remaining space smaller than the 4-byte prefix (1..3 bytes).
    std::array<std::byte, 20> tight{};
    tight.fill(kSentinel);
    BatchFrameWriter<> tight_writer{std::span<std::byte>{tight}};
    std::array<std::byte, 13> thirteen{};
    CHECK(tight_writer.Append(std::span<const std::byte>{thirteen}) ==
          CodecStatus::kOk);
    CHECK(tight_writer.WrittenBytes() == 17);
    CHECK(tight_writer.Count() == 1);
    CHECK(tight_writer.Remaining() == 3);
    CHECK(tight_writer.Append(std::span<const std::byte>{}) ==
          CodecStatus::kOverflow);
    CHECK(tight_writer.Append(std::span<const std::byte>{second}) ==
          CodecStatus::kOverflow);
    CHECK(tight_writer.WrittenBytes() == 17);
    CHECK(tight_writer.Count() == 1);
    for (std::size_t i = 17; i < tight.size(); ++i) {
        CHECK(tight[i] == kSentinel);
    }

    // max_entry_bytes rejection writes nothing.
    std::array<std::byte, 64> max_buffer{};
    max_buffer.fill(kSentinel);
    BatchFrameWriter<> max_writer{std::span<std::byte>{max_buffer}};
    CHECK(max_writer.Append(std::span<const std::byte>{first}, 9) ==
          CodecStatus::kInvalidLength);
    CHECK(max_writer.WrittenBytes() == 0);
    CHECK(max_writer.Count() == 0);
    for (std::size_t i = 0; i < max_buffer.size(); ++i) {
        CHECK(max_buffer[i] == kSentinel);
    }
    CHECK(max_writer.Append(std::span<const std::byte>{first}, 10) ==
          CodecStatus::kOk);
    CHECK(max_writer.WrittenBytes() == 14);
    CHECK(max_writer.Count() == 1);

    // Non-empty span with null data is rejected as kInvalidLength.
    CHECK(max_writer.Append(std::span<const std::byte>{
              static_cast<const std::byte*>(nullptr), 4}) ==
          CodecStatus::kInvalidLength);
    CHECK(max_writer.WrittenBytes() == 14);
    CHECK(max_writer.Count() == 1);
}

void TestAppendEncoded() {
    std::array<std::byte, 128> buffer{};
    buffer.fill(kSentinel);
    BatchFrameWriter<> writer{std::span<std::byte>{buffer}};
    ExpectedMessage expected{};
    expected.header =
        MessageHeader{kBlockLength, kTemplateHeartbeat, kSchemaExecution, 1};
    expected.id = 42;
    expected.tag = 7;

    bool invoked = false;
    const CodecStatus ok_status = writer.AppendEncoded(
        [&](std::span<std::byte> slot, std::size_t* out_written) noexcept {
            invoked = true;
            EncoderCursor<> enc{slot};
            const CodecStatus encode_status = EncodeMessage<>(enc, expected);
            *out_written = enc.Written();
            return encode_status;
        });
    CHECK(invoked);
    CHECK(ok_status == CodecStatus::kOk);
    CHECK(writer.WrittenBytes() == 4 + 20);
    CHECK(writer.Count() == 1);
    const std::uint32_t prefix =
        LoadUnaligned<std::uint32_t, Endianness::kLittle>(buffer.data());
    CHECK(prefix == 20);
    for (std::size_t i = writer.WrittenBytes(); i < buffer.size(); ++i) {
        CHECK(buffer[i] == kSentinel);
    }
    {
        BatchFrameReader<> reader{writer.Data()};
        std::span<const std::byte> message{};
        CHECK(reader.Next(&message) == CodecStatus::kOk);
        VerifyMessage<Endianness::kLittle>(message, expected);
        CHECK(!reader.HasNext());
    }

    // Zero-byte encoded entry is committed as an empty entry.
    const CodecStatus zero_status = writer.AppendEncoded(
        [](std::span<std::byte>, std::size_t* out_written) noexcept {
            *out_written = 0;
            return CodecStatus::kOk;
        });
    CHECK(zero_status == CodecStatus::kOk);
    CHECK(writer.WrittenBytes() == 4 + 20 + 4);
    CHECK(writer.Count() == 2);
    {
        BatchFrameReader<> reader{writer.Data()};
        std::span<const std::byte> message{};
        CHECK(reader.Next(&message) == CodecStatus::kOk);
        CHECK(message.size() == 20);
        CHECK(reader.Next(&message) == CodecStatus::kOk);
        CHECK(message.empty());
        CHECK(!reader.HasNext());
    }

    // Callback returns non-ok: propagate status, no commit, no prefix write.
    {
        std::array<std::byte, 64> fail_buffer{};
        fail_buffer.fill(kSentinel);
        BatchFrameWriter<> fail_writer{std::span<std::byte>{fail_buffer}};
        const CodecStatus status = fail_writer.AppendEncoded(
            [](std::span<std::byte> slot, std::size_t* out_written) noexcept {
                if (!slot.empty()) {
                    slot[0] = std::byte{0xEE};
                }
                *out_written = 1;
                return CodecStatus::kTruncated;
            });
        CHECK(status == CodecStatus::kTruncated);
        CHECK(fail_writer.WrittenBytes() == 0);
        CHECK(fail_writer.Count() == 0);
        for (std::size_t i = 0; i < 4; ++i) {
            CHECK(fail_buffer[i] == kSentinel);
        }
    }

    // Callback reports more bytes than the slot can hold.
    {
        std::array<std::byte, 10> tiny{};
        tiny.fill(kSentinel);
        BatchFrameWriter<> tiny_writer{std::span<std::byte>{tiny}};
        const CodecStatus status = tiny_writer.AppendEncoded(
            [](std::span<std::byte> slot, std::size_t* out_written) noexcept {
                *out_written = slot.size() + 1;
                return CodecStatus::kOk;
            });
        CHECK(status == CodecStatus::kOverflow);
        CHECK(tiny_writer.WrittenBytes() == 0);
        CHECK(tiny_writer.Count() == 0);
        for (std::size_t i = 0; i < 4; ++i) {
            CHECK(tiny[i] == kSentinel);
        }
    }

    // Callback reports more bytes than max_entry_bytes.
    {
        std::array<std::byte, 64> max_buffer{};
        max_buffer.fill(kSentinel);
        BatchFrameWriter<> max_writer{std::span<std::byte>{max_buffer}};
        const CodecStatus status = max_writer.AppendEncoded(
            [](std::span<std::byte>, std::size_t* out_written) noexcept {
                *out_written = 9;
                return CodecStatus::kOk;
            },
            8);
        CHECK(status == CodecStatus::kInvalidLength);
        CHECK(max_writer.WrittenBytes() == 0);
        CHECK(max_writer.Count() == 0);
        for (std::size_t i = 0; i < 4; ++i) {
            CHECK(max_buffer[i] == kSentinel);
        }

        const CodecStatus boundary_status = max_writer.AppendEncoded(
            [](std::span<std::byte>, std::size_t* out_written) noexcept {
                *out_written = 8;
                return CodecStatus::kOk;
            },
            8);
        CHECK(boundary_status == CodecStatus::kOk);
        CHECK(max_writer.WrittenBytes() == 4 + 8);
        CHECK(max_writer.Count() == 1);
    }

    // written_bytes exceeds both slot.size() and max_entry_bytes: the length
    // cap is checked first, so kInvalidLength wins over kOverflow.
    {
        std::array<std::byte, 10> tiny_max{};
        tiny_max.fill(kSentinel);
        BatchFrameWriter<> tiny_max_writer{std::span<std::byte>{tiny_max}};
        const CodecStatus status = tiny_max_writer.AppendEncoded(
            [](std::span<std::byte> slot, std::size_t* out_written) noexcept {
                *out_written = slot.size() + 2U;
                return CodecStatus::kOk;
            },
            4);
        CHECK(status == CodecStatus::kInvalidLength);
        CHECK(tiny_max_writer.WrittenBytes() == 0);
        CHECK(tiny_max_writer.Count() == 0);
        for (std::size_t i = 0; i < 4; ++i) {
            CHECK(tiny_max[i] == kSentinel);
        }
    }

    // No room for the 4-byte prefix: callback is never invoked.
    {
        std::array<std::byte, 3> full{};
        full.fill(kSentinel);
        BatchFrameWriter<> full_writer{std::span<std::byte>{full}};
        bool called = false;
        const CodecStatus status = full_writer.AppendEncoded(
            [&](std::span<std::byte>, std::size_t* out_written) noexcept {
                called = true;
                *out_written = 0;
                return CodecStatus::kOk;
            });
        CHECK(status == CodecStatus::kOverflow);
        CHECK(!called);
        CHECK(full_writer.WrittenBytes() == 0);
        CHECK(full_writer.Count() == 0);
        for (std::size_t i = 0; i < full.size(); ++i) {
            CHECK(full[i] == kSentinel);
        }
    }
}

void TestEmptyBatchAndEmptyEntries() {
    // Empty buffer decodes cleanly as 0 entries.
    std::array<std::byte, 8> storage{};
    std::array<std::byte, 1> sentinel_value{std::byte{0xAA}};
    std::span<std::byte> empty_buffer{storage.data(), 0};
    BatchFrameWriter<> writer{empty_buffer};
    CHECK(writer.Count() == 0);
    CHECK(writer.WrittenBytes() == 0);
    CHECK(writer.Remaining() == 0);
    CHECK(writer.Data().empty());
    CHECK(writer.Append(std::span<const std::byte>{}) == CodecStatus::kOverflow);

    BatchFrameReader<> reader{writer.Data()};
    CHECK(!reader.HasNext());
    CHECK(reader.Offset() == 0);
    CHECK(reader.Remaining() == 0);
    std::span<const std::byte> message{sentinel_value};
    CHECK(reader.Next(&message) == CodecStatus::kTruncated);
    CHECK(reader.Offset() == 0);
    CHECK(message.size() == 1);
    CHECK(reader.Next(nullptr) == CodecStatus::kInvalidLength);
    CHECK(reader.Offset() == 0);

    // Default-constructed empty spans also decode as 0 entries.
    BatchFrameWriter<> default_writer{std::span<std::byte>{}};
    CHECK(default_writer.Count() == 0);
    CHECK(default_writer.WrittenBytes() == 0);
    CHECK(default_writer.Data().empty());
    BatchFrameReader<> default_reader{std::span<const std::byte>{}};
    CHECK(!default_reader.HasNext());
    CHECK(default_reader.Next(&message) == CodecStatus::kTruncated);
    CHECK(default_reader.Offset() == 0);

    // Empty message entries (length == 0) round-trip cleanly.
    std::array<std::byte, 16> buffer{};
    buffer.fill(kSentinel);
    BatchFrameWriter<> entry_writer{std::span<std::byte>{buffer}};
    CHECK(entry_writer.Append(std::span<const std::byte>{}) == CodecStatus::kOk);
    CHECK(entry_writer.WrittenBytes() == 4);
    CHECK(entry_writer.Count() == 1);
    for (std::size_t i = 0; i < 4; ++i) {
        CHECK(ByteValue(buffer[i]) == 0U);
    }
    CHECK(buffer[4] == kSentinel);
    CHECK(entry_writer.Append(std::span<const std::byte>{}) == CodecStatus::kOk);
    CHECK(entry_writer.WrittenBytes() == 8);
    CHECK(entry_writer.Count() == 2);

    BatchFrameReader<> entry_reader{entry_writer.Data()};
    CHECK(entry_reader.HasNext());
    CHECK(entry_reader.Offset() == 0);
    CHECK(entry_reader.Remaining() == 8);
    CHECK(entry_reader.Next(nullptr) == CodecStatus::kInvalidLength);
    CHECK(entry_reader.Offset() == 0);
    std::span<const std::byte> empty_message{sentinel_value};
    CHECK(entry_reader.Next(&empty_message) == CodecStatus::kOk);
    CHECK(empty_message.empty());
    CHECK(entry_reader.Offset() == 4);
    CHECK(entry_reader.Remaining() == 4);
    CHECK(entry_reader.HasNext());
    CHECK(entry_reader.Next(&empty_message) == CodecStatus::kOk);
    CHECK(empty_message.empty());
    CHECK(entry_reader.Offset() == 8);
    CHECK(entry_reader.Remaining() == 0);
    CHECK(!entry_reader.HasNext());

    entry_reader.Reset();
    CHECK(entry_reader.Offset() == 0);
    CHECK(entry_reader.Remaining() == 8);
    CHECK(entry_reader.HasNext());
}

template <Endianness Order>
void TestTruncatedAndMalicious() {
    // Trailing partial 4-byte prefix (1..3 bytes) after a complete entry.
    std::array<std::byte, 16> storage{};
    storage.fill(kSentinel);
    BatchFrameWriter<Order> writer{std::span<std::byte>{storage}};
    const std::array<std::byte, 5> payload{std::byte{1}, std::byte{2},
                                           std::byte{3}, std::byte{4},
                                           std::byte{5}};
    CHECK(writer.Append(std::span<const std::byte>{payload}) == CodecStatus::kOk);
    const std::size_t full = writer.WrittenBytes();
    CHECK(full == 9);

    for (std::size_t extra = 1; extra <= 3; ++extra) {
        std::array<std::byte, 16> padded{};
        padded.fill(kSentinel);
        std::memcpy(padded.data(), storage.data(), full);
        BatchFrameReader<Order> reader{
            std::span<const std::byte>{padded.data(), full + extra}};
        CHECK(reader.HasNext());
        std::span<const std::byte> message{};
        CHECK(reader.Next(&message) == CodecStatus::kOk);
        CHECK(message.size() == payload.size());
        CHECK(reader.Offset() == full);
        CHECK(reader.HasNext());
        CHECK(reader.Remaining() == extra);
        CHECK(reader.Next(&message) == CodecStatus::kTruncated);
        CHECK(reader.Offset() == full);
        CHECK(reader.Remaining() == extra);
    }

    // Buffer consisting only of 1..3 prefix bytes.
    for (std::size_t len = 1; len <= 3; ++len) {
        std::array<std::byte, 3> tiny{};
        tiny.fill(kSentinel);
        BatchFrameReader<Order> reader{
            std::span<const std::byte>{tiny.data(), len}};
        CHECK(reader.HasNext());
        std::span<const std::byte> message{};
        CHECK(reader.Next(&message) == CodecStatus::kTruncated);
        CHECK(reader.Offset() == 0);
        CHECK(reader.Remaining() == len);
    }

    // Truncated entry body: prefix says 10 bytes, only 7 available.
    {
        std::array<std::byte, 11> buffer{};
        buffer.fill(kSentinel);
        StoreUnaligned<std::uint32_t, Order>(buffer.data(), 10U);
        BatchFrameReader<Order> reader{std::span<const std::byte>{buffer}};
        CHECK(reader.HasNext());
        std::span<const std::byte> message{};
        CHECK(reader.Next(&message) == CodecStatus::kTruncated);
        CHECK(reader.Offset() == 0);
        CHECK(reader.Remaining() == buffer.size());
    }

    // Valid entry followed by an entry with a truncated body.
    {
        std::array<std::byte, 12> buffer{};
        buffer.fill(kSentinel);
        StoreUnaligned<std::uint32_t, Order>(buffer.data(), 2U);
        buffer[4] = std::byte{0x11};
        buffer[5] = std::byte{0x22};
        StoreUnaligned<std::uint32_t, Order>(buffer.data() + 6, 5U);
        BatchFrameReader<Order> reader{std::span<const std::byte>{buffer}};
        std::span<const std::byte> message{};
        CHECK(reader.Next(&message) == CodecStatus::kOk);
        CHECK(message.size() == 2);
        CHECK(reader.Offset() == 6);
        CHECK(reader.Remaining() == 6);
        CHECK(reader.Next(&message) == CodecStatus::kTruncated);
        CHECK(reader.Offset() == 6);
    }

    // Malicious entry_length = UINT32_MAX rejected by default cap.
    {
        std::array<std::byte, 4> buffer{};
        StoreUnaligned<std::uint32_t, Order>(
            buffer.data(), std::numeric_limits<std::uint32_t>::max());
        BatchFrameReader<Order> reader{std::span<const std::byte>{buffer}};
        CHECK(reader.HasNext());
        std::span<const std::byte> message{};
        CHECK(reader.Next(&message) == CodecStatus::kInvalidLength);
        CHECK(reader.Offset() == 0);
        CHECK(reader.Remaining() == 4);

        // When max_entry_bytes permits UINT32_MAX, report truncation instead.
        BatchFrameReader<Order> permissive_reader{
            std::span<const std::byte>{buffer},
            std::numeric_limits<std::uint32_t>::max()};
        CHECK(permissive_reader.Next(&message) == CodecStatus::kTruncated);
        CHECK(permissive_reader.Offset() == 0);
    }

    // Malicious entry_length just above the default cap.
    {
        std::array<std::byte, 4> buffer{};
        StoreUnaligned<std::uint32_t, Order>(
            buffer.data(),
            static_cast<std::uint32_t>(kDefaultMaxBatchEntryBytes + 1U));
        BatchFrameReader<Order> reader{std::span<const std::byte>{buffer}};
        std::span<const std::byte> message{};
        CHECK(reader.Next(&message) == CodecStatus::kInvalidLength);
        CHECK(reader.Offset() == 0);
    }

    // Malicious length after a valid entry leaves offset on the bad entry.
    {
        std::array<std::byte, 10> buffer{};
        buffer.fill(kSentinel);
        StoreUnaligned<std::uint32_t, Order>(buffer.data(), 0U);
        StoreUnaligned<std::uint32_t, Order>(
            buffer.data() + 4, std::numeric_limits<std::uint32_t>::max());
        BatchFrameReader<Order> reader{std::span<const std::byte>{buffer}};
        std::span<const std::byte> message{};
        CHECK(reader.Next(&message) == CodecStatus::kOk);
        CHECK(message.empty());
        CHECK(reader.Offset() == 4);
        CHECK(reader.Next(&message) == CodecStatus::kInvalidLength);
        CHECK(reader.Offset() == 4);
    }

    // Null out_message guard.
    {
        std::array<std::byte, 4> buffer{};
        StoreUnaligned<std::uint32_t, Order>(buffer.data(), 0U);
        BatchFrameReader<Order> reader{
            std::span<const std::byte>{buffer.data(), 4}};
        CHECK(reader.HasNext());
        CHECK(reader.Next(nullptr) == CodecStatus::kInvalidLength);
        CHECK(reader.Offset() == 0);
        std::span<const std::byte> message{};
        CHECK(reader.Next(&message) == CodecStatus::kOk);
        CHECK(message.empty());
    }
}

}  // namespace

int main() {
    TestCompileTimeContract();
    TestWireLayout<Endianness::kLittle>();
    TestWireLayout<Endianness::kBig>();
    TestAcceptance<Endianness::kLittle>();
    TestAcceptance<Endianness::kBig>();
    TestAppendOverflow();
    TestAppendEncoded();
    TestEmptyBatchAndEmptyEntries();
    TestTruncatedAndMalicious<Endianness::kLittle>();
    TestTruncatedAndMalicious<Endianness::kBig>();
    if (g_failures != 0) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("te_sbe_batch_frame_test: all checks passed\n");
    return 0;
}
