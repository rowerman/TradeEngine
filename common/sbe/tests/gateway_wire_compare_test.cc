#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <te/sbe/crc32c.h>
#include <te/sbe/endian.h>
#include <te/sbe/envelope.h>
#include <te/sbe/fields.h>
#include <te/sbe/fixed_block.h>
#include <te/sbe/message_header.h>
#include <te/sbe/repeating_group.h>
#include <te/sbe/schema_dsl.h>
#include <te/sbe/status.h>

#include "gateway/protocol/md_wire.h"
#include "gateway/protocol/order_wire.h"
#include "gateway/protocol/wire_frame.h"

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

inline constexpr te::sbe::Endianness Little = te::sbe::Endianness::kLittle;
using te::sbe::CodecStatus;

// ---------------------------------------------------------------------------
// Protocol boundary: gateway::wire uses big-endian 24B frames + IEEE CRC32
// (reflected polynomial 0xEDB88320). te::sbe uses little-endian SBE messages
// + EnvelopeCodec with Castagnoli CRC32C (reflected polynomial 0x82F63B78).
// The two checksums are NOT interchangeable; only field-level semantics are
// compared between the two codecs.
// ---------------------------------------------------------------------------

namespace test_schema {

using te::sbe::FieldDesc;
using te::sbe::FieldRange;
using te::sbe::MessageSchema;
using te::sbe::SchemaBounds;

inline constexpr std::uint16_t kSchemaId = 0x5445U;
inline constexpr std::uint16_t kSchemaVersion = 1U;

inline constexpr std::uint16_t kNewOrderTemplateId = 1U;
inline constexpr std::uint16_t kCancelOrderTemplateId = 2U;
inline constexpr std::uint16_t kExecReportTemplateId = 3U;
inline constexpr std::uint16_t kSnapshotTemplateId = 10U;

// ---- NewOrderMessage (gateway::wire NewOrderWire has 64 payload bytes) ----
using NewOrderRequestId = FieldDesc<0, std::uint64_t>;
using NewOrderAccountId = FieldDesc<8, std::uint64_t>;
using NewOrderTimestampNs = FieldDesc<16, std::uint64_t>;
using NewOrderPrice = FieldDesc<24, std::int64_t>;
using NewOrderQty = FieldDesc<32, std::int64_t>;
using NewOrderClientOrderId = FieldRange<40, 16>;
using NewOrderSymbolId = FieldDesc<56, std::uint32_t>;
using NewOrderSide = FieldDesc<60, std::uint8_t>;
using NewOrderOrderType = FieldDesc<61, std::uint8_t>;

using NewOrderSchema = MessageSchema<
    kSchemaId, kNewOrderTemplateId, kSchemaVersion, 64,
    NewOrderRequestId, NewOrderAccountId, NewOrderTimestampNs, NewOrderPrice,
    NewOrderQty, NewOrderClientOrderId, NewOrderSymbolId, NewOrderSide,
    NewOrderOrderType>;

// ---- CancelOrderMessage (gateway::wire CancelOrderWire has 32 payload bytes) ----
using CancelOrderRequestId = FieldDesc<0, std::uint64_t>;
using CancelOrderOrderId = FieldDesc<8, std::uint64_t>;
using CancelOrderTimestampNs = FieldDesc<16, std::uint64_t>;
using CancelOrderSymbolId = FieldDesc<24, std::uint32_t>;

using CancelOrderSchema = MessageSchema<
    kSchemaId, kCancelOrderTemplateId, kSchemaVersion, 32,
    CancelOrderRequestId, CancelOrderOrderId, CancelOrderTimestampNs,
    CancelOrderSymbolId>;

// ---- ExecReportMessage (gateway::wire ExecReportWire has 88 payload bytes) ----
using ExecReportOrderId = FieldDesc<0, std::uint64_t>;
using ExecReportRequestId = FieldDesc<8, std::uint64_t>;
using ExecReportTradeId = FieldDesc<16, std::uint64_t>;
using ExecReportTimestampNs = FieldDesc<24, std::uint64_t>;
using ExecReportAccountId = FieldDesc<32, std::uint64_t>;
using ExecReportPrice = FieldDesc<40, std::int64_t>;
using ExecReportQty = FieldDesc<48, std::int64_t>;
using ExecReportExecPrice = FieldDesc<56, std::int64_t>;
using ExecReportExecQty = FieldDesc<64, std::int64_t>;
using ExecReportLeavesQty = FieldDesc<72, std::int64_t>;
using ExecReportSymbolId = FieldDesc<80, std::uint32_t>;
using ExecReportSide = FieldDesc<84, std::uint8_t>;
using ExecReportOrderType = FieldDesc<85, std::uint8_t>;
using ExecReportExecType = FieldDesc<86, std::uint8_t>;

using ExecReportSchema = MessageSchema<
    kSchemaId, kExecReportTemplateId, kSchemaVersion, 88,
    ExecReportOrderId, ExecReportRequestId, ExecReportTradeId,
    ExecReportTimestampNs, ExecReportAccountId, ExecReportPrice, ExecReportQty,
    ExecReportExecPrice, ExecReportExecQty, ExecReportLeavesQty,
    ExecReportSymbolId, ExecReportSide, ExecReportOrderType,
    ExecReportExecType>;

// ---- L2 snapshot header block (aggregates SnapshotBegin + SnapshotEnd) ----
using SnapshotTimestampNs = FieldDesc<0, std::uint64_t>;
using SnapshotId = FieldDesc<8, std::uint64_t>;
using SnapshotLastIncrementalSequence = FieldDesc<16, std::uint64_t>;
using SnapshotSymbolId = FieldDesc<24, std::uint32_t>;
using SnapshotTotalLevels = FieldDesc<28, std::uint32_t>;
using SnapshotEndTimestampNs = FieldDesc<32, std::uint64_t>;
using SnapshotEndSnapshotId = FieldDesc<40, std::uint64_t>;
using SnapshotEndSymbolId = FieldDesc<48, std::uint32_t>;
using SnapshotLevelCount = FieldDesc<52, std::uint32_t>;
using SnapshotLevelsCrc32 = FieldDesc<56, std::uint32_t>;

// End block: offsets 52..60 hold level_count + levels_crc32, 60..64 is padding.
// SchemaBounds validates every field fits and does not overlap.

// ---- L2 snapshot level group entry (48 bytes, flat fixed-size) ----
using LevelTimestampNs = FieldDesc<0, std::uint64_t>;
using LevelSnapshotId = FieldDesc<8, std::uint64_t>;
using LevelPrice = FieldDesc<16, std::int64_t>;
using LevelQty = FieldDesc<24, std::int64_t>;
using LevelSymbolId = FieldDesc<32, std::uint32_t>;
using LevelOrderCount = FieldDesc<36, std::uint32_t>;
using LevelSide = FieldDesc<40, std::uint8_t>;
using LevelFlags = FieldDesc<41, std::uint8_t>;

using LevelBounds = SchemaBounds<
    48, LevelTimestampNs, LevelSnapshotId, LevelPrice, LevelQty,
    LevelSymbolId, LevelOrderCount, LevelSide, LevelFlags>;

using SnapshotSchema = MessageSchema<
    kSchemaId, kSnapshotTemplateId, kSchemaVersion, 64, SnapshotTimestampNs,
    SnapshotId, SnapshotLastIncrementalSequence, SnapshotSymbolId,
    SnapshotTotalLevels, SnapshotEndTimestampNs, SnapshotEndSnapshotId,
    SnapshotEndSymbolId, SnapshotLevelCount, SnapshotLevelsCrc32>;

inline constexpr std::size_t kNewOrderBlockLength = NewOrderSchema::kBlockLength;
inline constexpr std::size_t kCancelOrderBlockLength = CancelOrderSchema::kBlockLength;
inline constexpr std::size_t kExecReportBlockLength = ExecReportSchema::kBlockLength;
inline constexpr std::size_t kSnapshotBlockLength = SnapshotSchema::kBlockLength;
inline constexpr std::size_t kLevelBlockLength = LevelBounds::kBlockLength;

static_assert(NewOrderSchema::kValid, "NewOrderSchema bounds must be valid");
static_assert(CancelOrderSchema::kValid, "CancelOrderSchema bounds must be valid");
static_assert(ExecReportSchema::kValid, "ExecReportSchema bounds must be valid");
static_assert(SnapshotSchema::kValid, "SnapshotSchema bounds must be valid");
static_assert(LevelBounds::kValid, "LevelBounds must be valid");
static_assert(kNewOrderBlockLength == 64);
static_assert(kCancelOrderBlockLength == 32);
static_assert(kExecReportBlockLength == 88);
static_assert(kSnapshotBlockLength == 64);
static_assert(kLevelBlockLength == 48);

}  // namespace test_schema

// Deterministic PRNG (splitmix64) with a fixed seed; no <random>.
class SplitMix64 {
public:
    explicit constexpr SplitMix64(std::uint64_t seed) noexcept : state_(seed) {}

    [[nodiscard]] std::uint64_t Next() noexcept {
        state_ += 0x9E3779B97F4A7C15ULL;
        std::uint64_t z = state_;
        z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31U);
    }

    [[nodiscard]] std::uint64_t Range(std::uint64_t bound) noexcept {
        return Next() % bound;
    }

private:
    std::uint64_t state_;
};

std::int64_t MakeRandomI64(SplitMix64& rng) noexcept {
    switch (rng.Range(10U)) {
        case 0U:
            return 0;
        case 1U:
            return 1;
        case 2U:
            return -1;
        case 3U:
            return std::numeric_limits<std::int64_t>::max();
        case 4U:
            return std::numeric_limits<std::int64_t>::min();
        case 5U:
            return 100;
        case 6U:
            return -100;
        case 7U:
            return 1'000'000'000LL;
        default:
            return std::bit_cast<std::int64_t>(rng.Next());
    }
}

std::uint64_t MakeRandomU64(SplitMix64& rng) noexcept {
    switch (rng.Range(8U)) {
        case 0U:
            return 0;
        case 1U:
            return 1;
        case 2U:
            return std::numeric_limits<std::uint64_t>::max();
        default:
            return rng.Next();
    }
}

std::uint32_t MakeRandomU32(SplitMix64& rng) noexcept {
    switch (rng.Range(6U)) {
        case 0U:
            return 0;
        case 1U:
            return 1;
        case 2U:
            return std::numeric_limits<std::uint32_t>::max();
        default:
            return static_cast<std::uint32_t>(rng.Next());
    }
}

trading::Side MakeRandomSide(SplitMix64& rng) noexcept {
    return rng.Range(2U) == 0U ? trading::Side::kBuy : trading::Side::kSell;
}

trading::OrderType MakeRandomOrderType(SplitMix64& rng) noexcept {
    return static_cast<trading::OrderType>(
        static_cast<std::uint8_t>(rng.Range(4U)));
}

gateway::wire::ExecType MakeRandomExecType(SplitMix64& rng) noexcept {
    return static_cast<gateway::wire::ExecType>(
        static_cast<std::uint8_t>(1U + rng.Range(3U)));
}

// 16-byte ASCII client_order_id with a printable prefix (may contain embedded
// spaces) and a trailing mix of NUL/space padding.
std::array<char, gateway::wire::kClientOrderIdBytes> MakeClientOrderId(
    SplitMix64& rng) {
    constexpr char kAlphabet[] =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_ .";
    constexpr std::size_t kAlphabetSize = sizeof(kAlphabet) - 1U;

    std::array<char, gateway::wire::kClientOrderIdBytes> out{};
    const std::size_t prefix_len = static_cast<std::size_t>(
        rng.Range(gateway::wire::kClientOrderIdBytes + 1U));
    for (std::size_t i = 0; i < prefix_len; ++i) {
        out[i] = kAlphabet[static_cast<std::size_t>(rng.Range(kAlphabetSize))];
    }
    for (std::size_t i = prefix_len; i < out.size(); ++i) {
        out[i] = rng.Range(2U) == 0U ? '\0' : ' ';
    }
    return out;
}

std::string_view TrimmedClientOrderId(
    const std::array<char, gateway::wire::kClientOrderIdBytes>& raw) noexcept {
    std::size_t size = raw.size();
    while (size > 0U && (raw[size - 1U] == '\0' || raw[size - 1U] == ' ')) {
        --size;
    }
    return std::string_view{raw.data(), size};
}

// ---------------------------------------------------------------------------
// SBE helpers
// ---------------------------------------------------------------------------

template <typename Schema>
bool BeginSbeMessage(te::sbe::EncoderCursor<Little>& cursor) {
    const te::sbe::MessageHeader header{
        .block_length = static_cast<std::uint16_t>(Schema::kBlockLength),
        .template_id = Schema::kTemplateId,
        .schema_id = Schema::kSchemaId,
        .version = Schema::kVersion,
    };
    return cursor.WriteHeader(header) == CodecStatus::kOk &&
           cursor.EnterBlock(Schema::kBlockLength, true) == CodecStatus::kOk;
}

template <typename Field, typename Target>
bool WriteFieldChecked(Target& target, typename Field::ValueType value) noexcept {
    return te::sbe::WriteField<Field>(target, value) == CodecStatus::kOk;
}

template <typename Field, typename Source>
bool ReadFieldChecked(const Source& source,
                      typename Field::ValueType* out) noexcept {
    return te::sbe::ReadField<Field>(source, out) == CodecStatus::kOk;
}

bool WrapSbeEnvelope(std::span<const std::byte> payload, std::uint64_t sequence,
                     std::vector<std::byte>* out) {
    out->assign(te::sbe::EnvelopeCodec::kEncodedBytes + payload.size(), std::byte{0});
    std::size_t written = 0;
    const CodecStatus status = te::sbe::EnvelopeCodec::Encode(
        std::span<std::byte>{out->data(), out->size()}, payload, sequence,
        te::sbe::kEnvelopeFlagHasCrc32c,
        te::sbe::kDefaultMaxEnvelopePayloadBytes, &written);
    return status == CodecStatus::kOk && written == out->size();
}

// ---------------------------------------------------------------------------
// Order semantic models / encode / decode
// ---------------------------------------------------------------------------

struct SbeNewOrder {
    std::uint64_t request_id{0};
    std::uint64_t account_id{0};
    std::uint64_t timestamp_ns{0};
    std::int64_t price{0};
    std::int64_t qty{0};
    std::string client_order_id{};
    std::uint32_t symbol_id{0};
    std::uint8_t side{0};
    std::uint8_t order_type{0};
};

struct SbeCancelOrder {
    std::uint64_t request_id{0};
    std::uint64_t order_id{0};
    std::uint64_t timestamp_ns{0};
    std::uint32_t symbol_id{0};
};

struct SbeExecReport {
    std::uint64_t order_id{0};
    std::uint64_t request_id{0};
    std::uint64_t trade_id{0};
    std::uint64_t timestamp_ns{0};
    std::uint64_t account_id{0};
    std::int64_t price{0};
    std::int64_t qty{0};
    std::int64_t exec_price{0};
    std::int64_t exec_qty{0};
    std::int64_t leaves_qty{0};
    std::uint32_t symbol_id{0};
    std::uint8_t side{0};
    std::uint8_t order_type{0};
    std::uint8_t exec_type{0};
};

struct SbeDecodedOrder {
    bool ok{false};
    std::uint16_t template_id{0};
    std::uint64_t sequence{0};
    std::variant<SbeNewOrder, SbeCancelOrder, SbeExecReport> message{};
};

bool EncodeSbeNewOrder(const gateway::wire::NewOrderMessage& msg,
                       te::sbe::EncoderCursor<Little>& cursor) {
    using namespace test_schema;
    if (!BeginSbeMessage<NewOrderSchema>(cursor)) {
        return false;
    }
    bool ok = true;
    ok = ok && WriteFieldChecked<NewOrderRequestId>(cursor, msg.request_id);
    ok = ok && WriteFieldChecked<NewOrderAccountId>(cursor, msg.account_id);
    ok = ok && WriteFieldChecked<NewOrderTimestampNs>(cursor, msg.timestamp_ns);
    ok = ok && WriteFieldChecked<NewOrderPrice>(cursor, msg.price);
    ok = ok && WriteFieldChecked<NewOrderQty>(cursor, msg.qty);
    ok = ok &&
         te::sbe::WriteFixedAscii(
             cursor, NewOrderClientOrderId::kOffset,
             NewOrderClientOrderId::kSize,
             std::string_view{msg.client_order_id.data(),
                              msg.client_order_id.size()},
             '\0') == CodecStatus::kOk;
    ok = ok && WriteFieldChecked<NewOrderSymbolId>(cursor, msg.symbol_id);
    ok = ok && WriteFieldChecked<NewOrderSide>(
                   cursor, static_cast<std::uint8_t>(msg.side));
    ok = ok && WriteFieldChecked<NewOrderOrderType>(
                   cursor, static_cast<std::uint8_t>(msg.order_type));
    ok = ok && cursor.FinishBlock() == CodecStatus::kOk;
    return ok;
}

bool EncodeSbeCancelOrder(const gateway::wire::CancelOrderMessage& msg,
                          te::sbe::EncoderCursor<Little>& cursor) {
    using namespace test_schema;
    if (!BeginSbeMessage<CancelOrderSchema>(cursor)) {
        return false;
    }
    bool ok = true;
    ok = ok && WriteFieldChecked<CancelOrderRequestId>(cursor, msg.request_id);
    ok = ok && WriteFieldChecked<CancelOrderOrderId>(cursor, msg.order_id);
    ok = ok && WriteFieldChecked<CancelOrderTimestampNs>(cursor, msg.timestamp_ns);
    ok = ok && WriteFieldChecked<CancelOrderSymbolId>(cursor, msg.symbol_id);
    ok = ok && cursor.FinishBlock() == CodecStatus::kOk;
    return ok;
}

bool EncodeSbeExecReport(const gateway::wire::ExecReportMessage& msg,
                         te::sbe::EncoderCursor<Little>& cursor) {
    using namespace test_schema;
    if (!BeginSbeMessage<ExecReportSchema>(cursor)) {
        return false;
    }
    bool ok = true;
    ok = ok && WriteFieldChecked<ExecReportOrderId>(cursor, msg.order_id);
    ok = ok && WriteFieldChecked<ExecReportRequestId>(cursor, msg.request_id);
    ok = ok && WriteFieldChecked<ExecReportTradeId>(cursor, msg.trade_id);
    ok = ok && WriteFieldChecked<ExecReportTimestampNs>(cursor, msg.timestamp_ns);
    ok = ok && WriteFieldChecked<ExecReportAccountId>(cursor, msg.account_id);
    ok = ok && WriteFieldChecked<ExecReportPrice>(cursor, msg.price);
    ok = ok && WriteFieldChecked<ExecReportQty>(cursor, msg.qty);
    ok = ok && WriteFieldChecked<ExecReportExecPrice>(cursor, msg.exec_price);
    ok = ok && WriteFieldChecked<ExecReportExecQty>(cursor, msg.exec_qty);
    ok = ok && WriteFieldChecked<ExecReportLeavesQty>(cursor, msg.leaves_qty);
    ok = ok && WriteFieldChecked<ExecReportSymbolId>(cursor, msg.symbol_id);
    ok = ok && WriteFieldChecked<ExecReportSide>(
                   cursor, static_cast<std::uint8_t>(msg.side));
    ok = ok && WriteFieldChecked<ExecReportOrderType>(
                   cursor, static_cast<std::uint8_t>(msg.order_type));
    ok = ok && WriteFieldChecked<ExecReportExecType>(
                   cursor, static_cast<std::uint8_t>(msg.exec_type));
    ok = ok && cursor.FinishBlock() == CodecStatus::kOk;
    return ok;
}

bool EncodeSbeOrder(const gateway::wire::OrderMessage& message,
                    std::uint64_t sequence, std::vector<std::byte>* out) {
    std::array<std::byte, 256> payload{};
    te::sbe::EncoderCursor<Little> cursor{payload};
    const bool encoded = std::visit(
        [&cursor](const auto& msg) -> bool {
            using Message = std::decay_t<decltype(msg)>;
            if constexpr (std::is_same_v<Message, gateway::wire::NewOrderMessage>) {
                return EncodeSbeNewOrder(msg, cursor);
            } else if constexpr (std::is_same_v<Message,
                                                gateway::wire::CancelOrderMessage>) {
                return EncodeSbeCancelOrder(msg, cursor);
            } else if constexpr (std::is_same_v<Message,
                                                gateway::wire::ExecReportMessage>) {
                return EncodeSbeExecReport(msg, cursor);
            } else {
                return false;
            }
        },
        message);
    if (!encoded) {
        return false;
    }
    return WrapSbeEnvelope(cursor.WrittenSpan(), sequence, out);
}

SbeDecodedOrder DecodeSbeOrder(std::span<const std::byte> frame) {
    using namespace test_schema;
    SbeDecodedOrder result;

    te::sbe::EnvelopeFrame env{};
    if (te::sbe::EnvelopeCodec::DecodeFrame(frame, &env) != CodecStatus::kOk) {
        return result;
    }
    if ((env.header.flags & te::sbe::kEnvelopeFlagHasCrc32c) == 0U ||
        env.consumed_bytes != frame.size()) {
        return result;
    }
    result.sequence = env.header.sequence;

    te::sbe::DecoderCursor<Little> cursor{env.payload};
    te::sbe::MessageHeader header{};
    if (cursor.ReadHeader(&header) != CodecStatus::kOk ||
        header.schema_id != kSchemaId || header.version != kSchemaVersion) {
        return result;
    }
    result.template_id = header.template_id;

    switch (header.template_id) {
        case kNewOrderTemplateId: {
            if (header.block_length != kNewOrderBlockLength ||
                cursor.EnterBlock(header.block_length, header.version) !=
                    CodecStatus::kOk) {
                return result;
            }
            SbeNewOrder out{};
            bool ok = true;
            ok = ok && ReadFieldChecked<NewOrderRequestId>(cursor, &out.request_id);
            ok = ok && ReadFieldChecked<NewOrderAccountId>(cursor, &out.account_id);
            ok = ok && ReadFieldChecked<NewOrderTimestampNs>(cursor, &out.timestamp_ns);
            ok = ok && ReadFieldChecked<NewOrderPrice>(cursor, &out.price);
            ok = ok && ReadFieldChecked<NewOrderQty>(cursor, &out.qty);
            std::string_view client_order_id{};
            ok = ok &&
                 te::sbe::ReadFixedAscii(cursor, NewOrderClientOrderId::kOffset,
                                         NewOrderClientOrderId::kSize,
                                         &client_order_id) == CodecStatus::kOk;
            if (ok && !client_order_id.empty()) {
                out.client_order_id.assign(client_order_id.data(),
                                           client_order_id.size());
            }
            ok = ok && ReadFieldChecked<NewOrderSymbolId>(cursor, &out.symbol_id);
            ok = ok && ReadFieldChecked<NewOrderSide>(cursor, &out.side);
            ok = ok && ReadFieldChecked<NewOrderOrderType>(cursor, &out.order_type);
            ok = ok && cursor.FinishBlock() == CodecStatus::kOk &&
                 cursor.Remaining() == 0U;
            if (!ok) {
                return result;
            }
            result.message = std::move(out);
            result.ok = true;
            return result;
        }
        case kCancelOrderTemplateId: {
            if (header.block_length != kCancelOrderBlockLength ||
                cursor.EnterBlock(header.block_length, header.version) !=
                    CodecStatus::kOk) {
                return result;
            }
            SbeCancelOrder out{};
            bool ok = true;
            ok = ok && ReadFieldChecked<CancelOrderRequestId>(cursor, &out.request_id);
            ok = ok && ReadFieldChecked<CancelOrderOrderId>(cursor, &out.order_id);
            ok = ok && ReadFieldChecked<CancelOrderTimestampNs>(cursor, &out.timestamp_ns);
            ok = ok && ReadFieldChecked<CancelOrderSymbolId>(cursor, &out.symbol_id);
            ok = ok && cursor.FinishBlock() == CodecStatus::kOk &&
                 cursor.Remaining() == 0U;
            if (!ok) {
                return result;
            }
            result.message = std::move(out);
            result.ok = true;
            return result;
        }
        case kExecReportTemplateId: {
            if (header.block_length != kExecReportBlockLength ||
                cursor.EnterBlock(header.block_length, header.version) !=
                    CodecStatus::kOk) {
                return result;
            }
            SbeExecReport out{};
            bool ok = true;
            ok = ok && ReadFieldChecked<ExecReportOrderId>(cursor, &out.order_id);
            ok = ok && ReadFieldChecked<ExecReportRequestId>(cursor, &out.request_id);
            ok = ok && ReadFieldChecked<ExecReportTradeId>(cursor, &out.trade_id);
            ok = ok && ReadFieldChecked<ExecReportTimestampNs>(cursor, &out.timestamp_ns);
            ok = ok && ReadFieldChecked<ExecReportAccountId>(cursor, &out.account_id);
            ok = ok && ReadFieldChecked<ExecReportPrice>(cursor, &out.price);
            ok = ok && ReadFieldChecked<ExecReportQty>(cursor, &out.qty);
            ok = ok && ReadFieldChecked<ExecReportExecPrice>(cursor, &out.exec_price);
            ok = ok && ReadFieldChecked<ExecReportExecQty>(cursor, &out.exec_qty);
            ok = ok && ReadFieldChecked<ExecReportLeavesQty>(cursor, &out.leaves_qty);
            ok = ok && ReadFieldChecked<ExecReportSymbolId>(cursor, &out.symbol_id);
            ok = ok && ReadFieldChecked<ExecReportSide>(cursor, &out.side);
            ok = ok && ReadFieldChecked<ExecReportOrderType>(cursor, &out.order_type);
            ok = ok && ReadFieldChecked<ExecReportExecType>(cursor, &out.exec_type);
            ok = ok && cursor.FinishBlock() == CodecStatus::kOk &&
                 cursor.Remaining() == 0U;
            if (!ok) {
                return result;
            }
            result.message = std::move(out);
            result.ok = true;
            return result;
        }
        default:
            return result;
    }
}

void CompareNewOrder(const gateway::wire::NewOrderMessage& gw,
                     const SbeNewOrder& sbe) {
    CHECK(gw.request_id == sbe.request_id);
    CHECK(gw.account_id == sbe.account_id);
    CHECK(gw.timestamp_ns == sbe.timestamp_ns);
    CHECK(gw.price == sbe.price);
    CHECK(gw.qty == sbe.qty);
    CHECK(TrimmedClientOrderId(gw.client_order_id) ==
          std::string_view{sbe.client_order_id});
    CHECK(gw.symbol_id == sbe.symbol_id);
    CHECK(static_cast<std::uint8_t>(gw.side) == sbe.side);
    CHECK(static_cast<std::uint8_t>(gw.order_type) == sbe.order_type);
}

void CompareCancelOrder(const gateway::wire::CancelOrderMessage& gw,
                        const SbeCancelOrder& sbe) {
    CHECK(gw.request_id == sbe.request_id);
    CHECK(gw.order_id == sbe.order_id);
    CHECK(gw.timestamp_ns == sbe.timestamp_ns);
    CHECK(gw.symbol_id == sbe.symbol_id);
}

void CompareExecReport(const gateway::wire::ExecReportMessage& gw,
                       const SbeExecReport& sbe) {
    CHECK(gw.order_id == sbe.order_id);
    CHECK(gw.request_id == sbe.request_id);
    CHECK(gw.trade_id == sbe.trade_id);
    CHECK(gw.timestamp_ns == sbe.timestamp_ns);
    CHECK(gw.account_id == sbe.account_id);
    CHECK(gw.price == sbe.price);
    CHECK(gw.qty == sbe.qty);
    CHECK(gw.exec_price == sbe.exec_price);
    CHECK(gw.exec_qty == sbe.exec_qty);
    CHECK(gw.leaves_qty == sbe.leaves_qty);
    CHECK(gw.symbol_id == sbe.symbol_id);
    CHECK(static_cast<std::uint8_t>(gw.side) == sbe.side);
    CHECK(static_cast<std::uint8_t>(gw.order_type) == sbe.order_type);
    CHECK(static_cast<std::uint8_t>(gw.exec_type) == sbe.exec_type);
}

void TestOrderEquivalence() {
    constexpr std::size_t kIterations = 10000;
    SplitMix64 rng{0xF4A1C0DE12345678ULL};

    std::size_t new_count = 0;
    std::size_t cancel_count = 0;
    std::size_t exec_count = 0;

    std::vector<std::byte> sbe_frame;
    for (std::size_t i = 0; i < kIterations; ++i) {
        const std::uint32_t kind = static_cast<std::uint32_t>(i % 3U);
        gateway::wire::OrderMessage message;
        std::uint16_t expected_template_id = 0;

        if (kind == 0U) {
            gateway::wire::NewOrderMessage msg{};
            msg.request_id = MakeRandomU64(rng);
            msg.account_id = MakeRandomU64(rng);
            msg.timestamp_ns = MakeRandomU64(rng);
            msg.price = MakeRandomI64(rng);
            msg.qty = MakeRandomI64(rng);
            msg.client_order_id = MakeClientOrderId(rng);
            msg.symbol_id = MakeRandomU32(rng);
            msg.side = MakeRandomSide(rng);
            msg.order_type = MakeRandomOrderType(rng);
            message = msg;
            expected_template_id = test_schema::kNewOrderTemplateId;
            ++new_count;
        } else if (kind == 1U) {
            gateway::wire::CancelOrderMessage msg{};
            msg.request_id = MakeRandomU64(rng);
            msg.order_id = MakeRandomU64(rng);
            msg.timestamp_ns = MakeRandomU64(rng);
            msg.symbol_id = MakeRandomU32(rng);
            message = msg;
            expected_template_id = test_schema::kCancelOrderTemplateId;
            ++cancel_count;
        } else {
            gateway::wire::ExecReportMessage msg{};
            msg.order_id = MakeRandomU64(rng);
            msg.request_id = MakeRandomU64(rng);
            msg.trade_id = MakeRandomU64(rng);
            msg.timestamp_ns = MakeRandomU64(rng);
            msg.account_id = MakeRandomU64(rng);
            msg.price = MakeRandomI64(rng);
            msg.qty = MakeRandomI64(rng);
            msg.exec_price = MakeRandomI64(rng);
            msg.exec_qty = MakeRandomI64(rng);
            msg.leaves_qty = MakeRandomI64(rng);
            msg.symbol_id = MakeRandomU32(rng);
            msg.side = MakeRandomSide(rng);
            msg.order_type = MakeRandomOrderType(rng);
            msg.exec_type = MakeRandomExecType(rng);
            message = msg;
            expected_template_id = test_schema::kExecReportTemplateId;
            ++exec_count;
        }

        const std::uint64_t sequence =
            (i == 0U) ? 0U : MakeRandomU64(rng);
        const std::uint16_t gateway_flags =
            static_cast<std::uint16_t>(rng.Next() & 0xFFFFU);

        // Gateway wire: big-endian 24B frame + IEEE CRC32.
        const gateway::wire::EncodeResult gw_encoded =
            gateway::wire::EncodeOrderMessage(message, sequence, gateway_flags);
        CHECK(gw_encoded.ok());
        const gateway::wire::OrderFrameDecodeResult gw_decoded =
            gateway::wire::DecodeNextOrderFrame(gw_encoded.frame.view());
        CHECK(gw_decoded.ok());
        CHECK(gw_decoded.consumed == gw_encoded.frame.size);
        CHECK(gw_decoded.frame.header.sequence == sequence);
        CHECK(gw_decoded.frame.header.flags == gateway_flags);
        CHECK(gw_decoded.frame.message == message);

        // SBE: little-endian + EnvelopeCodec CRC32C.
        CHECK(EncodeSbeOrder(message, sequence, &sbe_frame));
        const SbeDecodedOrder sbe_decoded = DecodeSbeOrder(sbe_frame);
        CHECK(sbe_decoded.ok);
        CHECK(sbe_decoded.sequence == sequence);
        CHECK(sbe_decoded.template_id == expected_template_id);

        // Field-level semantic equivalence between decoded gateway and SBE.
        std::visit(
            [&sbe_decoded](const auto& gw_msg) {
                using Message = std::decay_t<decltype(gw_msg)>;
                if constexpr (std::is_same_v<Message,
                                             gateway::wire::NewOrderMessage>) {
                    const auto* sbe_msg = std::get_if<SbeNewOrder>(
                        &sbe_decoded.message);
                    CHECK(sbe_msg != nullptr);
                    if (sbe_msg != nullptr) {
                        CompareNewOrder(gw_msg, *sbe_msg);
                    }
                } else if constexpr (std::is_same_v<
                                         Message,
                                         gateway::wire::CancelOrderMessage>) {
                    const auto* sbe_msg = std::get_if<SbeCancelOrder>(
                        &sbe_decoded.message);
                    CHECK(sbe_msg != nullptr);
                    if (sbe_msg != nullptr) {
                        CompareCancelOrder(gw_msg, *sbe_msg);
                    }
                } else if constexpr (std::is_same_v<
                                         Message,
                                         gateway::wire::ExecReportMessage>) {
                    const auto* sbe_msg = std::get_if<SbeExecReport>(
                        &sbe_decoded.message);
                    CHECK(sbe_msg != nullptr);
                    if (sbe_msg != nullptr) {
                        CompareExecReport(gw_msg, *sbe_msg);
                    }
                } else {
                    CHECK(false);
                }
            },
            gw_decoded.frame.message);
    }

    CHECK(new_count == 3334U);
    CHECK(cancel_count == 3333U);
    CHECK(exec_count == 3333U);
}

// ---------------------------------------------------------------------------
// L2 snapshot semantic models (gateway 3-frame sequence vs single SBE frame)
// ---------------------------------------------------------------------------

struct SnapshotCase {
    gateway::wire::SnapshotBeginMessage begin{};
    std::vector<gateway::wire::SnapshotLevelMessage> levels;
    gateway::wire::SnapshotEndMessage end{};
    std::uint64_t begin_sequence{0};
};

SnapshotCase MakeSnapshotCase(SplitMix64& rng, std::size_t iteration) {
    SnapshotCase c;
    const std::uint32_t level_count =
        iteration == 0U
            ? 0U
            : (iteration == 1U
                   ? 16U
                   : static_cast<std::uint32_t>(rng.Range(17U)));

    c.begin.timestamp_ns = MakeRandomU64(rng);
    c.begin.snapshot_id = MakeRandomU64(rng);
    c.begin.last_incremental_sequence = MakeRandomU64(rng);
    c.begin.symbol_id = MakeRandomU32(rng);
    c.begin.total_levels = level_count;

    c.levels.reserve(level_count);
    for (std::uint32_t i = 0; i < level_count; ++i) {
        gateway::wire::SnapshotLevelMessage level{};
        level.timestamp_ns = MakeRandomU64(rng);
        level.snapshot_id = c.begin.snapshot_id;
        level.price = MakeRandomI64(rng);
        level.qty = MakeRandomI64(rng);
        level.symbol_id = c.begin.symbol_id;
        level.order_count = MakeRandomU32(rng);
        level.side = MakeRandomSide(rng);
        level.flags = static_cast<std::uint8_t>(
            rng.Range(static_cast<std::uint64_t>(
                          gateway::wire::kKnownMarketFlags) +
                      1U));
        c.levels.push_back(level);
    }

    c.end.timestamp_ns = MakeRandomU64(rng);
    c.end.snapshot_id = c.begin.snapshot_id;
    c.end.symbol_id = c.begin.symbol_id;
    c.end.level_count = level_count;
    c.end.levels_crc32 = 0U;
    c.begin_sequence = MakeRandomU64(rng);
    return c;
}

// Mirrors gateway's SnapshotEnd levels_crc32 scheme: IEEE CRC32 over the
// concatenated SnapshotLevel payload bytes (24B frame header excluded, encode
// with sequence=0, flags=0). Empty snapshot hashes to 0.
std::uint32_t ComputeLevelsCrc32(
    const std::vector<gateway::wire::SnapshotLevelMessage>& levels) {
    std::vector<std::byte> payloads;
    payloads.reserve(levels.size() * 48U);
    for (const gateway::wire::SnapshotLevelMessage& level : levels) {
        const gateway::wire::EncodeResult encoded =
            gateway::wire::EncodeMarketDataMessage(level, 0U, 0U);
        if (!encoded.ok()) {
            return 0U;
        }
        const std::span<const std::byte> view = encoded.frame.view();
        const std::span<const std::byte> payload =
            view.subspan(gateway::wire::kWireHeaderBytes);
        payloads.insert(payloads.end(), payload.begin(), payload.end());
    }
    return gateway::wire::ComputeCrc32(std::span<const std::byte>{payloads});
}

struct GatewaySnapshotFrames {
    bool ok{false};
    std::vector<std::byte> bytes;
    std::uint64_t begin_sequence{0};
};

GatewaySnapshotFrames EncodeGatewaySnapshot(const SnapshotCase& c,
                                            std::uint32_t levels_crc32) {
    GatewaySnapshotFrames result;
    result.begin_sequence = c.begin_sequence;

    std::vector<std::byte> level_bytes;
    for (std::size_t i = 0; i < c.levels.size(); ++i) {
        const std::uint64_t seq =
            c.begin_sequence + 1U + static_cast<std::uint64_t>(i);
        const gateway::wire::EncodeResult encoded =
            gateway::wire::EncodeMarketDataMessage(c.levels[i], seq, 0U);
        if (!encoded.ok()) {
            return result;
        }
        const std::span<const std::byte> view = encoded.frame.view();
        level_bytes.insert(level_bytes.end(), view.begin(), view.end());
    }

    gateway::wire::SnapshotEndMessage end = c.end;
    end.level_count = static_cast<std::uint32_t>(c.levels.size());
    end.levels_crc32 = levels_crc32;

    const gateway::wire::EncodeResult begin_encoded =
        gateway::wire::EncodeMarketDataMessage(c.begin, c.begin_sequence, 0U);
    const gateway::wire::EncodeResult end_encoded =
        gateway::wire::EncodeMarketDataMessage(
            end,
            c.begin_sequence + 1U +
                static_cast<std::uint64_t>(c.levels.size()),
            0U);
    if (!begin_encoded.ok() || !end_encoded.ok()) {
        return result;
    }

    result.bytes.reserve(begin_encoded.frame.size + level_bytes.size() +
                         end_encoded.frame.size);
    const std::span<const std::byte> begin_view = begin_encoded.frame.view();
    result.bytes.insert(result.bytes.end(), begin_view.begin(), begin_view.end());
    result.bytes.insert(result.bytes.end(), level_bytes.begin(),
                        level_bytes.end());
    const std::span<const std::byte> end_view = end_encoded.frame.view();
    result.bytes.insert(result.bytes.end(), end_view.begin(), end_view.end());
    result.ok = true;
    return result;
}

struct DecodedGatewaySnapshot {
    bool ok{false};
    std::uint64_t begin_sequence{0};
    gateway::wire::SnapshotBeginMessage begin{};
    gateway::wire::SnapshotEndMessage end{};
    std::vector<gateway::wire::SnapshotLevelMessage> levels;
};

DecodedGatewaySnapshot DecodeGatewaySnapshot(std::span<const std::byte> bytes,
                                             std::size_t expected_levels) {
    DecodedGatewaySnapshot result;
    std::size_t offset = 0;
    std::size_t index = 0;
    while (offset < bytes.size()) {
        const gateway::wire::MarketDataFrameDecodeResult decoded =
            gateway::wire::DecodeNextMarketDataFrame(bytes.subspan(offset));
        if (!decoded.ok() || decoded.consumed == 0U) {
            return result;
        }
        if (index == 0U) {
            const auto* begin =
                std::get_if<gateway::wire::SnapshotBeginMessage>(
                    &decoded.frame.message);
            if (begin == nullptr) {
                return result;
            }
            result.begin = *begin;
            result.begin_sequence = decoded.frame.header.sequence;
        } else if (index <= expected_levels) {
            const auto* level =
                std::get_if<gateway::wire::SnapshotLevelMessage>(
                    &decoded.frame.message);
            if (level == nullptr) {
                return result;
            }
            result.levels.push_back(*level);
        } else if (index == expected_levels + 1U) {
            const auto* end = std::get_if<gateway::wire::SnapshotEndMessage>(
                &decoded.frame.message);
            if (end == nullptr) {
                return result;
            }
            result.end = *end;
        } else {
            return result;
        }
        offset += decoded.consumed;
        ++index;
    }
    if (index != expected_levels + 2U) {
        return result;
    }
    result.ok = true;
    return result;
}

struct SbeSnapshotHeader {
    std::uint64_t timestamp_ns{0};
    std::uint64_t snapshot_id{0};
    std::uint64_t last_incremental_sequence{0};
    std::uint32_t symbol_id{0};
    std::uint32_t total_levels{0};
    std::uint64_t end_timestamp_ns{0};
    std::uint64_t end_snapshot_id{0};
    std::uint32_t end_symbol_id{0};
    std::uint32_t level_count{0};
    std::uint32_t levels_crc32{0};
};

struct SbeSnapshotLevel {
    std::uint64_t timestamp_ns{0};
    std::uint64_t snapshot_id{0};
    std::int64_t price{0};
    std::int64_t qty{0};
    std::uint32_t symbol_id{0};
    std::uint32_t order_count{0};
    std::uint8_t side{0};
    std::uint8_t flags{0};
};

struct SbeDecodedSnapshot {
    bool ok{false};
    std::uint64_t sequence{0};
    std::uint16_t template_id{0};
    SbeSnapshotHeader header{};
    std::vector<SbeSnapshotLevel> levels;
};

bool EncodeSbeSnapshot(const SnapshotCase& c, std::uint32_t levels_crc32,
                       std::uint64_t sequence, std::vector<std::byte>* out) {
    using namespace test_schema;
    // Max size: 8B header + 64B block + 4B group header + 16 * 48B = 844B.
    std::array<std::byte, 2048> payload{};
    te::sbe::EncoderCursor<Little> cursor{payload};
    if (!BeginSbeMessage<SnapshotSchema>(cursor)) {
        return false;
    }
    bool ok = true;
    ok = ok && WriteFieldChecked<SnapshotTimestampNs>(cursor, c.begin.timestamp_ns);
    ok = ok && WriteFieldChecked<SnapshotId>(cursor, c.begin.snapshot_id);
    ok = ok && WriteFieldChecked<SnapshotLastIncrementalSequence>(
                   cursor, c.begin.last_incremental_sequence);
    ok = ok && WriteFieldChecked<SnapshotSymbolId>(cursor, c.begin.symbol_id);
    ok = ok && WriteFieldChecked<SnapshotTotalLevels>(cursor, c.begin.total_levels);
    ok = ok && WriteFieldChecked<SnapshotEndTimestampNs>(
                   cursor, c.end.timestamp_ns);
    ok = ok && WriteFieldChecked<SnapshotEndSnapshotId>(
                   cursor, c.end.snapshot_id);
    ok = ok && WriteFieldChecked<SnapshotEndSymbolId>(cursor, c.end.symbol_id);
    ok = ok && WriteFieldChecked<SnapshotLevelCount>(
                   cursor, static_cast<std::uint32_t>(c.levels.size()));
    ok = ok && WriteFieldChecked<SnapshotLevelsCrc32>(cursor, levels_crc32);
    ok = ok && cursor.FinishBlock() == CodecStatus::kOk;
    if (!ok) {
        return false;
    }

    te::sbe::RepeatingGroupWriter<Little> writer{cursor};
    if (writer.BeginGroup(
            static_cast<std::uint16_t>(kLevelBlockLength)) != CodecStatus::kOk) {
        return false;
    }
    for (const gateway::wire::SnapshotLevelMessage& level : c.levels) {
        te::sbe::FixedBlockWriter<Little> item;
        if (writer.Next(&item) != CodecStatus::kOk) {
            return false;
        }
        bool item_ok = true;
        item_ok = item_ok &&
                  WriteFieldChecked<LevelTimestampNs>(item, level.timestamp_ns);
        item_ok = item_ok &&
                  WriteFieldChecked<LevelSnapshotId>(item, level.snapshot_id);
        item_ok = item_ok && WriteFieldChecked<LevelPrice>(item, level.price);
        item_ok = item_ok && WriteFieldChecked<LevelQty>(item, level.qty);
        item_ok = item_ok &&
                  WriteFieldChecked<LevelSymbolId>(item, level.symbol_id);
        item_ok = item_ok &&
                  WriteFieldChecked<LevelOrderCount>(item, level.order_count);
        item_ok = item_ok && WriteFieldChecked<LevelSide>(
                                 item, static_cast<std::uint8_t>(level.side));
        item_ok = item_ok && WriteFieldChecked<LevelFlags>(item, level.flags);
        if (!item_ok) {
            return false;
        }
    }
    if (writer.Finish() != CodecStatus::kOk) {
        return false;
    }
    return WrapSbeEnvelope(cursor.WrittenSpan(), sequence, out);
}

SbeDecodedSnapshot DecodeSbeSnapshot(std::span<const std::byte> frame) {
    using namespace test_schema;
    SbeDecodedSnapshot result;

    te::sbe::EnvelopeFrame env{};
    if (te::sbe::EnvelopeCodec::DecodeFrame(frame, &env) != CodecStatus::kOk) {
        return result;
    }
    if ((env.header.flags & te::sbe::kEnvelopeFlagHasCrc32c) == 0U ||
        env.consumed_bytes != frame.size()) {
        return result;
    }
    result.sequence = env.header.sequence;

    te::sbe::DecoderCursor<Little> cursor{env.payload};
    te::sbe::MessageHeader header{};
    if (cursor.ReadHeader(&header) != CodecStatus::kOk ||
        header.schema_id != kSchemaId || header.version != kSchemaVersion ||
        header.template_id != kSnapshotTemplateId ||
        header.block_length != kSnapshotBlockLength) {
        return result;
    }
    result.template_id = header.template_id;
    if (cursor.EnterBlock(header.block_length, header.version) !=
        CodecStatus::kOk) {
        return result;
    }

    SbeSnapshotHeader out_header{};
    bool ok = true;
    ok = ok && ReadFieldChecked<SnapshotTimestampNs>(cursor,
                                                     &out_header.timestamp_ns);
    ok = ok && ReadFieldChecked<SnapshotId>(cursor, &out_header.snapshot_id);
    ok = ok && ReadFieldChecked<SnapshotLastIncrementalSequence>(
                   cursor, &out_header.last_incremental_sequence);
    ok = ok && ReadFieldChecked<SnapshotSymbolId>(cursor, &out_header.symbol_id);
    ok = ok && ReadFieldChecked<SnapshotTotalLevels>(cursor,
                                                     &out_header.total_levels);
    ok = ok && ReadFieldChecked<SnapshotEndTimestampNs>(
                   cursor, &out_header.end_timestamp_ns);
    ok = ok && ReadFieldChecked<SnapshotEndSnapshotId>(
                   cursor, &out_header.end_snapshot_id);
    ok = ok && ReadFieldChecked<SnapshotEndSymbolId>(cursor,
                                                     &out_header.end_symbol_id);
    ok = ok && ReadFieldChecked<SnapshotLevelCount>(cursor,
                                                    &out_header.level_count);
    ok = ok && ReadFieldChecked<SnapshotLevelsCrc32>(cursor,
                                                     &out_header.levels_crc32);
    ok = ok && cursor.FinishBlock() == CodecStatus::kOk;
    if (!ok) {
        return result;
    }

    te::sbe::FlatRepeatingGroupReader<Little> reader{
        cursor, te::sbe::kDefaultMaxGroupCount, header.version};
    if (reader.Begin() != CodecStatus::kOk ||
        reader.BlockLength() != kLevelBlockLength) {
        return result;
    }
    const std::uint16_t num_in_group = reader.NumInGroup();
    result.levels.reserve(num_in_group);
    for (std::uint16_t i = 0; i < num_in_group; ++i) {
        te::sbe::FixedBlockReader<Little> item;
        if (reader.Next(&item) != CodecStatus::kOk) {
            return result;
        }
        SbeSnapshotLevel level{};
        bool item_ok = true;
        item_ok = item_ok &&
                  ReadFieldChecked<LevelTimestampNs>(item, &level.timestamp_ns);
        item_ok = item_ok &&
                  ReadFieldChecked<LevelSnapshotId>(item, &level.snapshot_id);
        item_ok = item_ok && ReadFieldChecked<LevelPrice>(item, &level.price);
        item_ok = item_ok && ReadFieldChecked<LevelQty>(item, &level.qty);
        item_ok = item_ok && ReadFieldChecked<LevelSymbolId>(item, &level.symbol_id);
        item_ok = item_ok &&
                  ReadFieldChecked<LevelOrderCount>(item, &level.order_count);
        item_ok = item_ok && ReadFieldChecked<LevelSide>(item, &level.side);
        item_ok = item_ok && ReadFieldChecked<LevelFlags>(item, &level.flags);
        if (!item_ok) {
            return result;
        }
        result.levels.push_back(level);
    }
    if (reader.Finish() != CodecStatus::kOk || cursor.Remaining() != 0U) {
        return result;
    }

    result.header = out_header;
    result.ok = true;
    return result;
}

void CompareSnapshot(const DecodedGatewaySnapshot& gw,
                     const SbeDecodedSnapshot& sbe) {
    CHECK(gw.ok);
    CHECK(sbe.ok);
    CHECK(sbe.template_id == test_schema::kSnapshotTemplateId);
    CHECK(sbe.sequence == gw.begin_sequence);

    // SnapshotBegin fields.
    CHECK(sbe.header.timestamp_ns == gw.begin.timestamp_ns);
    CHECK(sbe.header.snapshot_id == gw.begin.snapshot_id);
    CHECK(sbe.header.last_incremental_sequence ==
          gw.begin.last_incremental_sequence);
    CHECK(sbe.header.symbol_id == gw.begin.symbol_id);
    CHECK(sbe.header.total_levels == gw.begin.total_levels);

    // SnapshotEnd fields.
    CHECK(sbe.header.end_timestamp_ns == gw.end.timestamp_ns);
    CHECK(sbe.header.end_snapshot_id == gw.end.snapshot_id);
    CHECK(sbe.header.end_symbol_id == gw.end.symbol_id);
    CHECK(sbe.header.level_count == gw.end.level_count);
    CHECK(sbe.header.levels_crc32 == gw.end.levels_crc32);

    // Every SnapshotLevel entry.
    CHECK(sbe.levels.size() == gw.levels.size());
    CHECK(sbe.levels.size() == gw.end.level_count);
    if (sbe.levels.size() == gw.levels.size()) {
        for (std::size_t i = 0; i < gw.levels.size(); ++i) {
            const gateway::wire::SnapshotLevelMessage& g = gw.levels[i];
            const SbeSnapshotLevel& s = sbe.levels[i];
            CHECK(s.timestamp_ns == g.timestamp_ns);
            CHECK(s.snapshot_id == g.snapshot_id);
            CHECK(s.price == g.price);
            CHECK(s.qty == g.qty);
            CHECK(s.symbol_id == g.symbol_id);
            CHECK(s.order_count == g.order_count);
            CHECK(s.side == static_cast<std::uint8_t>(g.side));
            CHECK(s.flags == g.flags);
        }
    }
}

void TestSnapshotEquivalence() {
    constexpr std::size_t kIterations = 10000;
    SplitMix64 rng{0x5A17BEEF0BADF00DULL};

    std::size_t zero_level_snapshots = 0;
    std::size_t max_level_snapshots = 0;
    std::vector<std::byte> sbe_frame;

    for (std::size_t i = 0; i < kIterations; ++i) {
        const SnapshotCase snapshot = MakeSnapshotCase(rng, i);
        const std::uint32_t levels_crc32 =
            ComputeLevelsCrc32(snapshot.levels);

        if (snapshot.levels.empty()) {
            ++zero_level_snapshots;
        }
        if (snapshot.levels.size() == 16U) {
            ++max_level_snapshots;
        }

        // Gateway wire: 3-frame sequence, big-endian + IEEE CRC32.
        const GatewaySnapshotFrames gw_frames =
            EncodeGatewaySnapshot(snapshot, levels_crc32);
        CHECK(gw_frames.ok);
        const DecodedGatewaySnapshot gw_decoded = DecodeGatewaySnapshot(
            std::span<const std::byte>{gw_frames.bytes},
            snapshot.levels.size());
        CHECK(gw_decoded.ok);
        CHECK(gw_decoded.begin == snapshot.begin);
        CHECK(gw_decoded.begin.total_levels == snapshot.levels.size());
        CHECK(gw_decoded.end.level_count == snapshot.levels.size());
        CHECK(gw_decoded.end.levels_crc32 == levels_crc32);
        CHECK(gw_decoded.levels == snapshot.levels);
        CHECK(gw_decoded.begin_sequence == snapshot.begin_sequence);

        // SBE: a single frame with a flat RepeatingGroup of levels.
        CHECK(EncodeSbeSnapshot(snapshot, levels_crc32,
                                snapshot.begin_sequence, &sbe_frame));
        const SbeDecodedSnapshot sbe_decoded = DecodeSbeSnapshot(sbe_frame);
        CompareSnapshot(gw_decoded, sbe_decoded);
    }

    CHECK(zero_level_snapshots > 0U);
    CHECK(max_level_snapshots > 0U);
}

// Explicitly assert the protocol checksum boundary: gateway::wire uses IEEE
// CRC32 (0xEDB88320, check value 0xCBF43926) while te::sbe uses Castagnoli
// CRC32C (0x82F63B78, check value 0xE3069283). They must never be conflated.
void TestCrc32BoundarySeparation() {
    static_assert(te::sbe::detail::kCrc32cPoly == 0x82F63B78U,
                  "te::sbe CRC32C must use Castagnoli polynomial");

    constexpr char kCheckString[] = "123456789";
    std::array<std::byte, 9> check_bytes{};
    for (std::size_t i = 0; i < check_bytes.size(); ++i) {
        check_bytes[i] = static_cast<std::byte>(
            static_cast<unsigned char>(kCheckString[i]));
    }
    const std::span<const std::byte> input{check_bytes};

    // Gateway IEEE CRC32 (reflected polynomial 0xEDB88320).
    const std::uint32_t gateway_crc32 = gateway::wire::ComputeCrc32(input);
    // te::sbe Castagnoli CRC32C (reflected polynomial 0x82F63B78).
    const std::uint32_t sbe_crc32c = te::sbe::ComputeCrc32c(input);

    CHECK(gateway_crc32 == 0xCBF43926U);
    CHECK(sbe_crc32c == 0xE3069283U);
    CHECK(gateway_crc32 != sbe_crc32c);
}

}  // namespace

int main() {
    TestCrc32BoundarySeparation();
    TestOrderEquivalence();
    TestSnapshotEquivalence();

    if (g_failures != 0) {
        std::fprintf(stderr,
                     "te_sbe_gateway_wire_compare_test: %d check(s) failed\n",
                     g_failures);
        return 1;
    }
    std::printf(
        "te_sbe_gateway_wire_compare_test: all checks passed "
        "(10000 orders + 10000 snapshots)\n");
    return 0;
}
