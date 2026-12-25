#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <new>
#include <span>
#include <string_view>
#include <type_traits>
#include <variant>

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

// ---------------------------------------------------------------------------
// Heap allocation audit
//
// The global operator new / delete replacements below count allocations while
// g_track_allocations is enabled. Tracking is switched on only around the hot
// encode/decode loops so startup and formatting allocations are ignored.
// ---------------------------------------------------------------------------

namespace {

std::atomic<bool> g_track_allocations{false};
std::atomic<std::uint64_t> g_allocation_count{0};

inline void RecordAllocation() noexcept {
    if (g_track_allocations.load(std::memory_order_acquire)) {
        g_allocation_count.fetch_add(1, std::memory_order_relaxed);
    }
}

inline void CallNewHandlerOrThrow() {
    const std::new_handler handler = std::get_new_handler();
    if (handler == nullptr) {
        throw std::bad_alloc{};
    }
    handler();
}

// Keep std::free out of inlined replacement deletes so GCC's
// -Wmismatched-new-delete does not flag the operator new/delete pairing.
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
inline void FreeRaw(void* ptr) noexcept {
    std::free(ptr);
}

}  // namespace

void* operator new(std::size_t size) {
    RecordAllocation();
    const std::size_t bytes = size == 0 ? 1 : size;
    void* ptr = std::malloc(bytes);
    while (ptr == nullptr) {
        CallNewHandlerOrThrow();
        ptr = std::malloc(bytes);
    }
    return ptr;
}

void* operator new[](std::size_t size) { return ::operator new(size); }

void operator delete(void* ptr) noexcept { FreeRaw(ptr); }
void operator delete[](void* ptr) noexcept { FreeRaw(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { FreeRaw(ptr); }
void operator delete[](void* ptr, std::size_t) noexcept { FreeRaw(ptr); }

void* operator new(std::size_t size, std::align_val_t alignment) {
    RecordAllocation();
    const std::size_t align = static_cast<std::size_t>(alignment);
    if (!std::has_single_bit(align)) {
        throw std::bad_alloc{};
    }
    const std::size_t bytes = size == 0 ? 1 : size;
    if (align <= alignof(std::max_align_t)) {
        void* ptr = std::malloc(bytes);
        while (ptr == nullptr) {
            CallNewHandlerOrThrow();
            ptr = std::malloc(bytes);
        }
        return ptr;
    }
    if (bytes > std::numeric_limits<std::size_t>::max() - (align - 1)) {
        throw std::bad_alloc{};
    }
    const std::size_t rounded = ((bytes + align - 1) / align) * align;
    void* ptr = std::aligned_alloc(align, rounded);
    while (ptr == nullptr) {
        CallNewHandlerOrThrow();
        ptr = std::aligned_alloc(align, rounded);
    }
    return ptr;
}

void* operator new[](std::size_t size, std::align_val_t alignment) {
    return ::operator new(size, alignment);
}

void operator delete(void* ptr, std::align_val_t) noexcept { FreeRaw(ptr); }
void operator delete[](void* ptr, std::align_val_t) noexcept { FreeRaw(ptr); }
void operator delete(void* ptr, std::size_t, std::align_val_t) noexcept {
    FreeRaw(ptr);
}
void operator delete[](void* ptr, std::size_t, std::align_val_t) noexcept {
    FreeRaw(ptr);
}

namespace {

using te::sbe::CodecStatus;
inline constexpr te::sbe::Endianness Little = te::sbe::Endianness::kLittle;

using gateway::wire::detail::ReadWire;
using gateway::wire::detail::WriteWire;

// ---------------------------------------------------------------------------
// DCE prevention
// ---------------------------------------------------------------------------

inline void DoNotOptimize(std::uint64_t value) noexcept {
#if defined(__GNUC__) || defined(__clang__)
    __asm__ volatile("" : : "g"(value) : "memory");
#else
    volatile std::uint64_t sink = value;
    (void)sink;
#endif
}

inline void EscapeMemory(const void* ptr) noexcept {
#if defined(__GNUC__) || defined(__clang__)
    __asm__ volatile("" : : "r"(ptr) : "memory");
#else
    (void)ptr;
#endif
}

bool SelfTestAllocationCounter() {
    g_allocation_count.store(0, std::memory_order_relaxed);
    g_track_allocations.store(true, std::memory_order_release);

    void* ptr = ::operator new(64);
    EscapeMemory(ptr);
    const std::uint64_t standard_count =
        g_allocation_count.load(std::memory_order_acquire);
    ::operator delete(ptr);
    if (standard_count < 1U) {
        g_track_allocations.store(false, std::memory_order_release);
        return false;
    }

    g_allocation_count.store(0, std::memory_order_relaxed);
    void* aligned_ptr = ::operator new(128, std::align_val_t{64});
    EscapeMemory(aligned_ptr);
    const std::uint64_t aligned_count =
        g_allocation_count.load(std::memory_order_acquire);
    ::operator delete(aligned_ptr, std::align_val_t{64});

    g_allocation_count.store(0, std::memory_order_relaxed);
    g_track_allocations.store(false, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_acq_rel);
    return aligned_count >= 1U;
}

// ---------------------------------------------------------------------------
// Schema shared with the F4.1 semantic equivalence test
// ---------------------------------------------------------------------------

namespace bench_schema {

using te::sbe::FieldDesc;
using te::sbe::FieldRange;
using te::sbe::MessageSchema;
using te::sbe::SchemaBounds;

inline constexpr std::uint16_t kSchemaId = 0x5445U;
inline constexpr std::uint16_t kSchemaVersion = 1U;
inline constexpr std::uint16_t kNewOrderTemplateId = 1U;
inline constexpr std::uint16_t kSnapshotTemplateId = 10U;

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
    kSchemaId, kNewOrderTemplateId, kSchemaVersion, 64, NewOrderRequestId,
    NewOrderAccountId, NewOrderTimestampNs, NewOrderPrice, NewOrderQty,
    NewOrderClientOrderId, NewOrderSymbolId, NewOrderSide, NewOrderOrderType>;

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

using SnapshotSchema = MessageSchema<
    kSchemaId, kSnapshotTemplateId, kSchemaVersion, 64, SnapshotTimestampNs,
    SnapshotId, SnapshotLastIncrementalSequence, SnapshotSymbolId,
    SnapshotTotalLevels, SnapshotEndTimestampNs, SnapshotEndSnapshotId,
    SnapshotEndSymbolId, SnapshotLevelCount, SnapshotLevelsCrc32>;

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

static_assert(NewOrderSchema::kValid, "NewOrderSchema bounds must be valid");
static_assert(SnapshotSchema::kValid, "SnapshotSchema bounds must be valid");
static_assert(LevelBounds::kValid, "LevelBounds must be valid");
static_assert(NewOrderSchema::kBlockLength == 64);
static_assert(SnapshotSchema::kBlockLength == 64);
static_assert(LevelBounds::kBlockLength == 48);

}  // namespace bench_schema

inline constexpr std::size_t kSnapshotLevels = 10;
inline constexpr std::uint64_t kGatewaySequence = 1000;

struct SnapshotBenchInput {
    gateway::wire::SnapshotBeginMessage begin{};
    std::array<gateway::wire::SnapshotLevelMessage, kSnapshotLevels> levels{};
    gateway::wire::SnapshotEndMessage end{};
    std::uint64_t begin_sequence{0};
};

struct SnapshotDecoded {
    gateway::wire::SnapshotBeginMessage begin{};
    std::array<gateway::wire::SnapshotLevelMessage, kSnapshotLevels> levels{};
    gateway::wire::SnapshotEndMessage end{};
};

struct GatewaySnapshotVariants {
    gateway::wire::MarketDataMessage begin;
    std::array<gateway::wire::MarketDataMessage, kSnapshotLevels> levels;
    gateway::wire::MarketDataMessage end;
};

// ---------------------------------------------------------------------------
// Test inputs
// ---------------------------------------------------------------------------

gateway::wire::NewOrderMessage MakeNewOrder() {
    gateway::wire::NewOrderMessage msg{};
    msg.request_id = 0x1122334455667788ULL;
    msg.account_id = 0x8877665544332211ULL;
    msg.timestamp_ns = 1'700'000'000'123'456'789ULL;
    msg.price = 123'456'789;
    msg.qty = 100;
    for (std::size_t i = 0; i < msg.client_order_id.size(); ++i) {
        msg.client_order_id[i] = static_cast<char>('A' + (i % 26U));
    }
    msg.symbol_id = 42;
    msg.side = trading::Side::kBuy;
    msg.order_type = trading::OrderType::kLimit;
    return msg;
}

SnapshotBenchInput MakeSnapshotInput() {
    SnapshotBenchInput input{};
    input.begin.timestamp_ns = 1'700'000'000'000'000'001ULL;
    input.begin.snapshot_id = 0x0123456789ABCDEFULL;
    input.begin.last_incremental_sequence = 42;
    input.begin.symbol_id = 1001;
    input.begin.total_levels = static_cast<std::uint32_t>(kSnapshotLevels);
    input.begin_sequence = kGatewaySequence;

    for (std::size_t i = 0; i < kSnapshotLevels; ++i) {
        gateway::wire::SnapshotLevelMessage& level = input.levels[i];
        level.timestamp_ns = input.begin.timestamp_ns + i;
        level.snapshot_id = input.begin.snapshot_id;
        level.price = static_cast<std::int64_t>(100'000 + i * 10U);
        level.qty = static_cast<std::int64_t>(100 + i);
        level.symbol_id = input.begin.symbol_id;
        level.order_count = static_cast<std::uint32_t>(i + 1U);
        level.side = (i % 2U == 0U) ? trading::Side::kBuy
                                    : trading::Side::kSell;
        level.flags = (i % 2U == 0U)
                          ? gateway::wire::kMarketSnapshotFlag
                          : static_cast<std::uint8_t>(0);
    }

    input.end.timestamp_ns = input.begin.timestamp_ns + 100;
    input.end.snapshot_id = input.begin.snapshot_id;
    input.end.symbol_id = input.begin.symbol_id;
    input.end.level_count = static_cast<std::uint32_t>(kSnapshotLevels);
    input.end.levels_crc32 = 0xDEADBEEFU;
    return input;
}

GatewaySnapshotVariants MakeGatewaySnapshotVariants(
    const SnapshotBenchInput& input) {
    GatewaySnapshotVariants variants{};
    variants.begin = input.begin;
    for (std::size_t i = 0; i < kSnapshotLevels; ++i) {
        variants.levels[i] = input.levels[i];
    }
    variants.end = input.end;
    return variants;
}

bool SnapshotMatches(const SnapshotDecoded& decoded,
                     const SnapshotBenchInput& input) {
    if (!(decoded.begin == input.begin) || !(decoded.end == input.end)) {
        return false;
    }
    for (std::size_t i = 0; i < kSnapshotLevels; ++i) {
        if (!(decoded.levels[i] == input.levels[i])) {
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// SBE helpers
// ---------------------------------------------------------------------------

template <typename Schema>
bool BeginSbeMessage(te::sbe::EncoderCursor<Little>& cursor) noexcept {
    const te::sbe::MessageHeader header{
        .block_length = static_cast<std::uint16_t>(Schema::kBlockLength),
        .template_id = Schema::kTemplateId,
        .schema_id = Schema::kSchemaId,
        .version = Schema::kVersion,
    };
    return cursor.WriteHeader(header) == CodecStatus::kOk &&
           cursor.EnterBlock(Schema::kBlockLength, true) == CodecStatus::kOk;
}

bool EncodeSbeNewOrderPayload(const gateway::wire::NewOrderMessage& msg,
                              std::span<std::byte> payload_out,
                              std::size_t* out_written) noexcept {
    using namespace bench_schema;
    te::sbe::EncoderCursor<Little> cursor{payload_out};
    if (!BeginSbeMessage<NewOrderSchema>(cursor)) {
        return false;
    }
    bool ok = true;
    ok = ok &&
         te::sbe::WriteField<NewOrderRequestId>(cursor, msg.request_id) ==
             CodecStatus::kOk;
    ok = ok &&
         te::sbe::WriteField<NewOrderAccountId>(cursor, msg.account_id) ==
             CodecStatus::kOk;
    ok = ok &&
         te::sbe::WriteField<NewOrderTimestampNs>(cursor, msg.timestamp_ns) ==
             CodecStatus::kOk;
    ok = ok && te::sbe::WriteField<NewOrderPrice>(cursor, msg.price) ==
                   CodecStatus::kOk;
    ok = ok &&
         te::sbe::WriteField<NewOrderQty>(cursor, msg.qty) == CodecStatus::kOk;
    ok = ok &&
         te::sbe::WriteFixedAscii(
             cursor, NewOrderClientOrderId::kOffset,
             NewOrderClientOrderId::kSize,
             std::string_view{msg.client_order_id.data(),
                              msg.client_order_id.size()},
             '\0') == CodecStatus::kOk;
    ok = ok &&
         te::sbe::WriteField<NewOrderSymbolId>(cursor, msg.symbol_id) ==
             CodecStatus::kOk;
    ok = ok &&
         te::sbe::WriteField<NewOrderSide>(
             cursor, static_cast<std::uint8_t>(msg.side)) == CodecStatus::kOk;
    ok = ok &&
         te::sbe::WriteField<NewOrderOrderType>(
             cursor, static_cast<std::uint8_t>(msg.order_type)) ==
             CodecStatus::kOk;
    ok = ok && cursor.FinishBlock() == CodecStatus::kOk;
    if (!ok) {
        return false;
    }
    *out_written = cursor.Written();
    return true;
}

bool EncodeSbeNewOrderFramed(const gateway::wire::NewOrderMessage& msg,
                             std::uint64_t sequence,
                             std::span<std::byte> frame_out,
                             std::size_t* out_written) noexcept {
    std::array<std::byte, 128> payload{};
    std::size_t payload_size = 0;
    if (!EncodeSbeNewOrderPayload(msg, payload, &payload_size)) {
        return false;
    }
    std::size_t written = 0;
    const CodecStatus status = te::sbe::EnvelopeCodec::Encode(
        frame_out, std::span<const std::byte>{payload.data(), payload_size},
        sequence, te::sbe::kEnvelopeFlagHasCrc32c,
        te::sbe::kDefaultMaxEnvelopePayloadBytes, &written);
    if (status != CodecStatus::kOk) {
        return false;
    }
    *out_written = written;
    return true;
}

bool DecodeSbeNewOrderPayload(std::span<const std::byte> payload,
                              gateway::wire::NewOrderMessage* out) noexcept {
    using namespace bench_schema;
    te::sbe::DecoderCursor<Little> cursor{payload};
    te::sbe::MessageHeader header{};
    if (cursor.ReadHeader(&header) != CodecStatus::kOk ||
        header.schema_id != kSchemaId || header.version != kSchemaVersion ||
        header.template_id != kNewOrderTemplateId ||
        header.block_length != NewOrderSchema::kBlockLength) {
        return false;
    }
    if (cursor.EnterBlock(header.block_length, header.version) !=
        CodecStatus::kOk) {
        return false;
    }

    bool ok = true;
    ok = ok &&
         te::sbe::ReadField<NewOrderRequestId>(cursor, &out->request_id) ==
             CodecStatus::kOk;
    ok = ok &&
         te::sbe::ReadField<NewOrderAccountId>(cursor, &out->account_id) ==
             CodecStatus::kOk;
    ok = ok &&
         te::sbe::ReadField<NewOrderTimestampNs>(cursor, &out->timestamp_ns) ==
             CodecStatus::kOk;
    ok = ok && te::sbe::ReadField<NewOrderPrice>(cursor, &out->price) ==
                   CodecStatus::kOk;
    ok = ok &&
         te::sbe::ReadField<NewOrderQty>(cursor, &out->qty) == CodecStatus::kOk;

    std::string_view client_order_id{};
    ok = ok &&
         te::sbe::ReadFixedAscii(
             cursor, NewOrderClientOrderId::kOffset,
             NewOrderClientOrderId::kSize, &client_order_id) ==
             CodecStatus::kOk;
    if (ok) {
        out->client_order_id.fill('\0');
        const std::size_t copy_len =
            client_order_id.size() < out->client_order_id.size()
                ? client_order_id.size()
                : out->client_order_id.size();
        for (std::size_t i = 0; i < copy_len; ++i) {
            out->client_order_id[i] = client_order_id[i];
        }
    }

    std::uint32_t symbol_id = 0;
    std::uint8_t side = 0;
    std::uint8_t order_type = 0;
    ok = ok &&
         te::sbe::ReadField<NewOrderSymbolId>(cursor, &symbol_id) ==
             CodecStatus::kOk;
    ok = ok && te::sbe::ReadField<NewOrderSide>(cursor, &side) ==
                   CodecStatus::kOk;
    ok = ok && te::sbe::ReadField<NewOrderOrderType>(cursor, &order_type) ==
                   CodecStatus::kOk;
    ok = ok && cursor.FinishBlock() == CodecStatus::kOk &&
         cursor.Remaining() == 0U;
    if (!ok) {
        return false;
    }
    out->symbol_id = symbol_id;
    out->side = static_cast<trading::Side>(side);
    out->order_type = static_cast<trading::OrderType>(order_type);
    return true;
}

bool DecodeSbeNewOrderFramed(std::span<const std::byte> frame,
                             gateway::wire::NewOrderMessage* out) noexcept {
    te::sbe::EnvelopeFrame env{};
    if (te::sbe::EnvelopeCodec::DecodeFrame(frame, &env) != CodecStatus::kOk) {
        return false;
    }
    if ((env.header.flags & te::sbe::kEnvelopeFlagHasCrc32c) == 0U ||
        env.consumed_bytes != frame.size()) {
        return false;
    }
    return DecodeSbeNewOrderPayload(env.payload, out);
}

bool EncodeSbeSnapshotPayload(const SnapshotBenchInput& input,
                              std::span<std::byte> payload_out,
                              std::size_t* out_written) noexcept {
    using namespace bench_schema;
    te::sbe::EncoderCursor<Little> cursor{payload_out};
    if (!BeginSbeMessage<SnapshotSchema>(cursor)) {
        return false;
    }
    bool ok = true;
    ok = ok &&
         te::sbe::WriteField<SnapshotTimestampNs>(
             cursor, input.begin.timestamp_ns) == CodecStatus::kOk;
    ok = ok &&
         te::sbe::WriteField<SnapshotId>(cursor, input.begin.snapshot_id) ==
             CodecStatus::kOk;
    ok = ok &&
         te::sbe::WriteField<SnapshotLastIncrementalSequence>(
             cursor, input.begin.last_incremental_sequence) ==
             CodecStatus::kOk;
    ok = ok &&
         te::sbe::WriteField<SnapshotSymbolId>(
             cursor, input.begin.symbol_id) == CodecStatus::kOk;
    ok = ok &&
         te::sbe::WriteField<SnapshotTotalLevels>(
             cursor, input.begin.total_levels) == CodecStatus::kOk;
    ok = ok &&
         te::sbe::WriteField<SnapshotEndTimestampNs>(
             cursor, input.end.timestamp_ns) == CodecStatus::kOk;
    ok = ok &&
         te::sbe::WriteField<SnapshotEndSnapshotId>(
             cursor, input.end.snapshot_id) == CodecStatus::kOk;
    ok = ok &&
         te::sbe::WriteField<SnapshotEndSymbolId>(
             cursor, input.end.symbol_id) == CodecStatus::kOk;
    ok = ok &&
         te::sbe::WriteField<SnapshotLevelCount>(
             cursor, static_cast<std::uint32_t>(kSnapshotLevels)) ==
             CodecStatus::kOk;
    ok = ok &&
         te::sbe::WriteField<SnapshotLevelsCrc32>(
             cursor, input.end.levels_crc32) == CodecStatus::kOk;
    ok = ok && cursor.FinishBlock() == CodecStatus::kOk;
    if (!ok) {
        return false;
    }

    te::sbe::RepeatingGroupWriter<Little> group{cursor};
    if (group.BeginGroup(
            static_cast<std::uint16_t>(LevelBounds::kBlockLength)) !=
        CodecStatus::kOk) {
        return false;
    }
    for (std::size_t i = 0; i < kSnapshotLevels; ++i) {
        te::sbe::FixedBlockWriter<Little> item;
        if (group.Next(&item) != CodecStatus::kOk) {
            return false;
        }
        item.ZeroFill();
        const gateway::wire::SnapshotLevelMessage& level = input.levels[i];
        bool item_ok = true;
        item_ok = item_ok &&
                  te::sbe::WriteField<LevelTimestampNs>(
                      item, level.timestamp_ns) == CodecStatus::kOk;
        item_ok = item_ok &&
                  te::sbe::WriteField<LevelSnapshotId>(
                      item, level.snapshot_id) == CodecStatus::kOk;
        item_ok = item_ok &&
                  te::sbe::WriteField<LevelPrice>(item, level.price) ==
                      CodecStatus::kOk;
        item_ok = item_ok &&
                  te::sbe::WriteField<LevelQty>(item, level.qty) ==
                      CodecStatus::kOk;
        item_ok = item_ok &&
                  te::sbe::WriteField<LevelSymbolId>(
                      item, level.symbol_id) == CodecStatus::kOk;
        item_ok = item_ok &&
                  te::sbe::WriteField<LevelOrderCount>(
                      item, level.order_count) == CodecStatus::kOk;
        item_ok = item_ok &&
                  te::sbe::WriteField<LevelSide>(
                      item, static_cast<std::uint8_t>(level.side)) ==
                      CodecStatus::kOk;
        item_ok = item_ok && te::sbe::WriteField<LevelFlags>(
                                 item, level.flags) == CodecStatus::kOk;
        if (!item_ok) {
            return false;
        }
    }
    if (group.Finish() != CodecStatus::kOk) {
        return false;
    }
    *out_written = cursor.Written();
    return true;
}

bool EncodeSbeSnapshotFramed(const SnapshotBenchInput& input,
                             std::span<std::byte> frame_out,
                             std::size_t* out_written) noexcept {
    std::array<std::byte, 1024> payload{};
    std::size_t payload_size = 0;
    if (!EncodeSbeSnapshotPayload(input, payload, &payload_size)) {
        return false;
    }
    std::size_t written = 0;
    const CodecStatus status = te::sbe::EnvelopeCodec::Encode(
        frame_out, std::span<const std::byte>{payload.data(), payload_size},
        input.begin_sequence, te::sbe::kEnvelopeFlagHasCrc32c,
        te::sbe::kDefaultMaxEnvelopePayloadBytes, &written);
    if (status != CodecStatus::kOk) {
        return false;
    }
    *out_written = written;
    return true;
}

bool DecodeSbeSnapshotPayload(std::span<const std::byte> payload,
                              SnapshotDecoded* out) noexcept {
    using namespace bench_schema;
    te::sbe::DecoderCursor<Little> cursor{payload};
    te::sbe::MessageHeader header{};
    if (cursor.ReadHeader(&header) != CodecStatus::kOk ||
        header.schema_id != kSchemaId || header.version != kSchemaVersion ||
        header.template_id != kSnapshotTemplateId ||
        header.block_length != SnapshotSchema::kBlockLength) {
        return false;
    }
    if (cursor.EnterBlock(header.block_length, header.version) !=
        CodecStatus::kOk) {
        return false;
    }

    bool ok = true;
    ok = ok &&
         te::sbe::ReadField<SnapshotTimestampNs>(
             cursor, &out->begin.timestamp_ns) == CodecStatus::kOk;
    ok = ok &&
         te::sbe::ReadField<SnapshotId>(cursor, &out->begin.snapshot_id) ==
             CodecStatus::kOk;
    ok = ok &&
         te::sbe::ReadField<SnapshotLastIncrementalSequence>(
             cursor, &out->begin.last_incremental_sequence) ==
             CodecStatus::kOk;
    ok = ok &&
         te::sbe::ReadField<SnapshotSymbolId>(
             cursor, &out->begin.symbol_id) == CodecStatus::kOk;
    ok = ok &&
         te::sbe::ReadField<SnapshotTotalLevels>(
             cursor, &out->begin.total_levels) == CodecStatus::kOk;
    ok = ok &&
         te::sbe::ReadField<SnapshotEndTimestampNs>(
             cursor, &out->end.timestamp_ns) == CodecStatus::kOk;
    ok = ok &&
         te::sbe::ReadField<SnapshotEndSnapshotId>(
             cursor, &out->end.snapshot_id) == CodecStatus::kOk;
    ok = ok &&
         te::sbe::ReadField<SnapshotEndSymbolId>(
             cursor, &out->end.symbol_id) == CodecStatus::kOk;
    ok = ok &&
         te::sbe::ReadField<SnapshotLevelCount>(
             cursor, &out->end.level_count) == CodecStatus::kOk;
    ok = ok &&
         te::sbe::ReadField<SnapshotLevelsCrc32>(
             cursor, &out->end.levels_crc32) == CodecStatus::kOk;
    ok = ok && cursor.FinishBlock() == CodecStatus::kOk;
    if (!ok) {
        return false;
    }

    te::sbe::FlatRepeatingGroupReader<Little> reader{
        cursor, te::sbe::kDefaultMaxGroupCount, header.version};
    if (reader.Begin() != CodecStatus::kOk ||
        reader.BlockLength() != LevelBounds::kBlockLength ||
        reader.NumInGroup() != kSnapshotLevels) {
        return false;
    }
    for (std::size_t i = 0; i < kSnapshotLevels; ++i) {
        te::sbe::FixedBlockReader<Little> item;
        if (reader.Next(&item) != CodecStatus::kOk) {
            return false;
        }
        gateway::wire::SnapshotLevelMessage& level = out->levels[i];
        std::uint8_t side = 0;
        bool item_ok = true;
        item_ok = item_ok &&
                  te::sbe::ReadField<LevelTimestampNs>(
                      item, &level.timestamp_ns) == CodecStatus::kOk;
        item_ok = item_ok &&
                  te::sbe::ReadField<LevelSnapshotId>(
                      item, &level.snapshot_id) == CodecStatus::kOk;
        item_ok = item_ok &&
                  te::sbe::ReadField<LevelPrice>(item, &level.price) ==
                      CodecStatus::kOk;
        item_ok = item_ok &&
                  te::sbe::ReadField<LevelQty>(item, &level.qty) ==
                      CodecStatus::kOk;
        item_ok = item_ok &&
                  te::sbe::ReadField<LevelSymbolId>(
                      item, &level.symbol_id) == CodecStatus::kOk;
        item_ok = item_ok &&
                  te::sbe::ReadField<LevelOrderCount>(
                      item, &level.order_count) == CodecStatus::kOk;
        item_ok = item_ok &&
                  te::sbe::ReadField<LevelSide>(item, &side) ==
                      CodecStatus::kOk;
        item_ok = item_ok && te::sbe::ReadField<LevelFlags>(
                                 item, &level.flags) == CodecStatus::kOk;
        if (!item_ok) {
            return false;
        }
        level.side = static_cast<trading::Side>(side);
    }
    return reader.Finish() == CodecStatus::kOk && cursor.Remaining() == 0U;
}

bool DecodeSbeSnapshotFramed(std::span<const std::byte> frame,
                             SnapshotDecoded* out) noexcept {
    te::sbe::EnvelopeFrame env{};
    if (te::sbe::EnvelopeCodec::DecodeFrame(frame, &env) != CodecStatus::kOk) {
        return false;
    }
    if ((env.header.flags & te::sbe::kEnvelopeFlagHasCrc32c) == 0U ||
        env.consumed_bytes != frame.size()) {
        return false;
    }
    return DecodeSbeSnapshotPayload(env.payload, out);
}

// ---------------------------------------------------------------------------
// gateway::wire native paths (24B big-endian frame + IEEE CRC32)
// ---------------------------------------------------------------------------

std::size_t EncodeGatewayNewOrderNative(const gateway::wire::OrderMessage& msg,
                                        std::uint64_t sequence,
                                        std::span<std::byte> out) noexcept {
    const gateway::wire::EncodeResult result =
        gateway::wire::EncodeOrderMessage(msg, sequence, 0U);
    if (!result.ok() || result.frame.size > out.size()) {
        return 0;
    }
    std::memcpy(out.data(), result.frame.bytes.data(), result.frame.size);
    return result.frame.size;
}

bool DecodeGatewayNewOrderNative(
    std::span<const std::byte> frame,
    gateway::wire::NewOrderMessage* out) noexcept {
    const gateway::wire::OrderFrameDecodeResult result =
        gateway::wire::DecodeNextOrderFrame(frame);
    if (!result.ok() || result.consumed != frame.size()) {
        return false;
    }
    const auto* msg = std::get_if<gateway::wire::NewOrderMessage>(
        &result.frame.message);
    if (msg == nullptr) {
        return false;
    }
    *out = *msg;
    return true;
}

std::size_t EncodeGatewaySnapshotNative(
    const GatewaySnapshotVariants& variants, std::uint64_t base_sequence,
    std::span<std::byte> out) noexcept {
    std::size_t offset = 0;
    auto append = [&](const gateway::wire::MarketDataMessage& msg,
                      std::uint64_t sequence) noexcept -> bool {
        const gateway::wire::EncodeResult result =
            gateway::wire::EncodeMarketDataMessage(msg, sequence, 0U);
        if (!result.ok()) {
            return false;
        }
        const std::span<const std::byte> view = result.frame.view();
        if (view.size() > out.size() - offset) {
            return false;
        }
        std::memcpy(out.data() + offset, view.data(), view.size());
        offset += view.size();
        return true;
    };

    if (!append(variants.begin, base_sequence)) {
        return 0;
    }
    for (std::size_t i = 0; i < kSnapshotLevels; ++i) {
        if (!append(variants.levels[i],
                    base_sequence + 1U + static_cast<std::uint64_t>(i))) {
            return 0;
        }
    }
    if (!append(variants.end,
                base_sequence + 1U + static_cast<std::uint64_t>(kSnapshotLevels))) {
        return 0;
    }
    return offset;
}

bool DecodeGatewaySnapshotNative(std::span<const std::byte> bytes,
                                 SnapshotDecoded* out) noexcept {
    std::size_t offset = 0;
    std::size_t index = 0;
    while (offset < bytes.size()) {
        const gateway::wire::MarketDataFrameDecodeResult result =
            gateway::wire::DecodeNextMarketDataFrame(bytes.subspan(offset));
        if (!result.ok() || result.consumed == 0U) {
            return false;
        }
        if (index == 0U) {
            const auto* begin =
                std::get_if<gateway::wire::SnapshotBeginMessage>(
                    &result.frame.message);
            if (begin == nullptr) {
                return false;
            }
            out->begin = *begin;
        } else if (index <= kSnapshotLevels) {
            const auto* level =
                std::get_if<gateway::wire::SnapshotLevelMessage>(
                    &result.frame.message);
            if (level == nullptr) {
                return false;
            }
            out->levels[index - 1U] = *level;
        } else if (index == kSnapshotLevels + 1U) {
            const auto* end =
                std::get_if<gateway::wire::SnapshotEndMessage>(
                    &result.frame.message);
            if (end == nullptr) {
                return false;
            }
            out->end = *end;
        } else {
            return false;
        }
        offset += result.consumed;
        ++index;
    }
    return index == kSnapshotLevels + 2U;
}

// ---------------------------------------------------------------------------
// gateway::wire raw wire structs (big-endian, NO CRC32 / NO 24B frame header)
// ---------------------------------------------------------------------------

inline constexpr std::size_t kGatewayRawNewOrderBytes =
    sizeof(gateway::wire::detail::NewOrderWire);
inline constexpr std::size_t kGatewayRawSnapshotBytes =
    sizeof(gateway::wire::detail::SnapshotBeginWire) +
    kSnapshotLevels * sizeof(gateway::wire::detail::SnapshotLevelWire) +
    sizeof(gateway::wire::detail::SnapshotEndWire);

std::size_t EncodeGatewayNewOrderRaw(
    const gateway::wire::NewOrderMessage& msg,
    std::span<std::byte> out) noexcept {
    const gateway::wire::detail::NewOrderWire wire{
        .request_id = gateway::wire::ToBigEndian(msg.request_id),
        .account_id = gateway::wire::ToBigEndian(msg.account_id),
        .timestamp_ns = gateway::wire::ToBigEndian(msg.timestamp_ns),
        .price = gateway::wire::ToBigEndian(msg.price),
        .qty = gateway::wire::ToBigEndian(msg.qty),
        .client_order_id = msg.client_order_id,
        .symbol_id = gateway::wire::ToBigEndian(msg.symbol_id),
        .side = static_cast<std::uint8_t>(msg.side),
        .order_type = static_cast<std::uint8_t>(msg.order_type),
        .reserved = {},
    };
    const std::array<std::byte, sizeof(wire)> bytes = WriteWire(wire);
    if (out.size() < bytes.size()) {
        return 0;
    }
    std::memcpy(out.data(), bytes.data(), bytes.size());
    return bytes.size();
}

bool DecodeGatewayNewOrderRaw(std::span<const std::byte> bytes,
                              gateway::wire::NewOrderMessage* out) noexcept {
    if (bytes.size() < kGatewayRawNewOrderBytes) {
        return false;
    }
    const gateway::wire::detail::NewOrderWire wire =
        ReadWire<gateway::wire::detail::NewOrderWire>(
            bytes.first(kGatewayRawNewOrderBytes));
    out->request_id = gateway::wire::FromBigEndian(wire.request_id);
    out->account_id = gateway::wire::FromBigEndian(wire.account_id);
    out->timestamp_ns = gateway::wire::FromBigEndian(wire.timestamp_ns);
    out->price = gateway::wire::FromBigEndian(wire.price);
    out->qty = gateway::wire::FromBigEndian(wire.qty);
    out->client_order_id = wire.client_order_id;
    out->symbol_id = gateway::wire::FromBigEndian(wire.symbol_id);
    out->side = static_cast<trading::Side>(wire.side);
    out->order_type = static_cast<trading::OrderType>(wire.order_type);
    return true;
}

std::size_t EncodeGatewaySnapshotRaw(const SnapshotBenchInput& input,
                                     std::span<std::byte> out) noexcept {
    if (out.size() < kGatewayRawSnapshotBytes) {
        return 0;
    }
    std::size_t offset = 0;

    const gateway::wire::detail::SnapshotBeginWire begin_wire{
        .timestamp_ns = gateway::wire::ToBigEndian(input.begin.timestamp_ns),
        .snapshot_id = gateway::wire::ToBigEndian(input.begin.snapshot_id),
        .last_incremental_sequence =
            gateway::wire::ToBigEndian(input.begin.last_incremental_sequence),
        .symbol_id = gateway::wire::ToBigEndian(input.begin.symbol_id),
        .total_levels = gateway::wire::ToBigEndian(input.begin.total_levels),
    };
    const std::array<std::byte, sizeof(begin_wire)> begin_bytes =
        WriteWire(begin_wire);
    std::memcpy(out.data() + offset, begin_bytes.data(), begin_bytes.size());
    offset += begin_bytes.size();

    for (std::size_t i = 0; i < kSnapshotLevels; ++i) {
        const gateway::wire::SnapshotLevelMessage& level = input.levels[i];
        const gateway::wire::detail::SnapshotLevelWire level_wire{
            .timestamp_ns = gateway::wire::ToBigEndian(level.timestamp_ns),
            .snapshot_id = gateway::wire::ToBigEndian(level.snapshot_id),
            .price = gateway::wire::ToBigEndian(level.price),
            .qty = gateway::wire::ToBigEndian(level.qty),
            .symbol_id = gateway::wire::ToBigEndian(level.symbol_id),
            .order_count = gateway::wire::ToBigEndian(level.order_count),
            .reserved = 0,
            .side = static_cast<std::uint8_t>(level.side),
            .flags = level.flags,
            .reserved_tail = {},
        };
        const std::array<std::byte, sizeof(level_wire)> level_bytes =
            WriteWire(level_wire);
        std::memcpy(out.data() + offset, level_bytes.data(),
                    level_bytes.size());
        offset += level_bytes.size();
    }

    const gateway::wire::detail::SnapshotEndWire end_wire{
        .timestamp_ns = gateway::wire::ToBigEndian(input.end.timestamp_ns),
        .snapshot_id = gateway::wire::ToBigEndian(input.end.snapshot_id),
        .symbol_id = gateway::wire::ToBigEndian(input.end.symbol_id),
        .level_count = gateway::wire::ToBigEndian(input.end.level_count),
        .levels_crc32 = gateway::wire::ToBigEndian(input.end.levels_crc32),
        .reserved = 0,
    };
    const std::array<std::byte, sizeof(end_wire)> end_bytes = WriteWire(end_wire);
    std::memcpy(out.data() + offset, end_bytes.data(), end_bytes.size());
    offset += end_bytes.size();

    return offset;
}

bool DecodeGatewaySnapshotRaw(std::span<const std::byte> bytes,
                              SnapshotDecoded* out) noexcept {
    if (bytes.size() < kGatewayRawSnapshotBytes) {
        return false;
    }
    std::size_t offset = 0;

    const gateway::wire::detail::SnapshotBeginWire begin_wire =
        ReadWire<gateway::wire::detail::SnapshotBeginWire>(
            bytes.first(sizeof(gateway::wire::detail::SnapshotBeginWire)));
    offset += sizeof(gateway::wire::detail::SnapshotBeginWire);
    out->begin.timestamp_ns =
        gateway::wire::FromBigEndian(begin_wire.timestamp_ns);
    out->begin.snapshot_id =
        gateway::wire::FromBigEndian(begin_wire.snapshot_id);
    out->begin.last_incremental_sequence =
        gateway::wire::FromBigEndian(begin_wire.last_incremental_sequence);
    out->begin.symbol_id = gateway::wire::FromBigEndian(begin_wire.symbol_id);
    out->begin.total_levels =
        gateway::wire::FromBigEndian(begin_wire.total_levels);

    for (std::size_t i = 0; i < kSnapshotLevels; ++i) {
        const gateway::wire::detail::SnapshotLevelWire level_wire =
            ReadWire<gateway::wire::detail::SnapshotLevelWire>(
                bytes.subspan(
                    offset,
                    sizeof(gateway::wire::detail::SnapshotLevelWire)));
        offset += sizeof(gateway::wire::detail::SnapshotLevelWire);
        gateway::wire::SnapshotLevelMessage& level = out->levels[i];
        level.timestamp_ns =
            gateway::wire::FromBigEndian(level_wire.timestamp_ns);
        level.snapshot_id =
            gateway::wire::FromBigEndian(level_wire.snapshot_id);
        level.price = gateway::wire::FromBigEndian(level_wire.price);
        level.qty = gateway::wire::FromBigEndian(level_wire.qty);
        level.symbol_id = gateway::wire::FromBigEndian(level_wire.symbol_id);
        level.order_count =
            gateway::wire::FromBigEndian(level_wire.order_count);
        level.side = static_cast<trading::Side>(level_wire.side);
        level.flags = level_wire.flags;
    }

    const gateway::wire::detail::SnapshotEndWire end_wire =
        ReadWire<gateway::wire::detail::SnapshotEndWire>(
            bytes.subspan(
                offset, sizeof(gateway::wire::detail::SnapshotEndWire)));
    out->end.timestamp_ns = gateway::wire::FromBigEndian(end_wire.timestamp_ns);
    out->end.snapshot_id = gateway::wire::FromBigEndian(end_wire.snapshot_id);
    out->end.symbol_id = gateway::wire::FromBigEndian(end_wire.symbol_id);
    out->end.level_count = gateway::wire::FromBigEndian(end_wire.level_count);
    out->end.levels_crc32 =
        gateway::wire::FromBigEndian(end_wire.levels_crc32);
    return true;
}

// ---------------------------------------------------------------------------
// Timing harness
// ---------------------------------------------------------------------------

using Clock = std::chrono::steady_clock;

struct Measurement {
    double ns_per_msg{0.0};
    double millions_per_sec{0.0};
    std::uint64_t allocs{0};
};

volatile std::uint64_t g_sink = 0;

template <typename Fn>
Measurement MeasureLoop(std::uint64_t warmup, std::uint64_t iterations,
                        Fn&& fn) {
    std::uint64_t accumulator = 0;
    for (std::uint64_t i = 0; i < warmup; ++i) {
        accumulator += fn(i);
    }

    g_allocation_count.store(0, std::memory_order_relaxed);
    g_track_allocations.store(true, std::memory_order_release);

    const auto start = Clock::now();
    for (std::uint64_t i = 0; i < iterations; ++i) {
        accumulator += fn(i);
    }
    const auto end = Clock::now();

    g_track_allocations.store(false, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_acq_rel);
    const std::uint64_t allocs =
        g_allocation_count.load(std::memory_order_acquire);

    g_sink = accumulator;
    DoNotOptimize(accumulator);

    const double seconds =
        std::chrono::duration<double>(end - start).count();
    Measurement result;
    result.ns_per_msg =
        seconds * 1e9 / static_cast<double>(iterations);
    result.millions_per_sec =
        static_cast<double>(iterations) / seconds / 1e6;
    result.allocs = allocs;
    return result;
}

struct BenchRow {
    const char* scenario{nullptr};
    const char* codec{nullptr};
    const char* checksum{nullptr};
    std::size_t frame_bytes{0};
    Measurement encode{};
    Measurement decode{};
    bool is_sbe{false};
};

void PrintTableHeader(std::uint64_t new_order_iters,
                      std::uint64_t new_order_warmup,
                      std::uint64_t snapshot_iters,
                      std::uint64_t snapshot_warmup) {
#if defined(__OPTIMIZE__)
    constexpr const char* kBuildLabel = "optimized build";
#else
    constexpr const char* kBuildLabel = "unoptimized build";
#endif
    std::printf(
        "=== te::sbe vs gateway::wire benchmark (%s, single-frame) ===\n",
        kBuildLabel);
    std::printf(
        "Note: gateway::wire encodes big-endian via WriteWire (std::bit_cast on packed structs); te::sbe encodes little-endian directly via unaligned stores.\n");
    std::printf(
        "Checksum note: gateway::wire uses IEEE CRC32 (reflected poly 0xEDB88320, check 0xCBF43926)\n");
    std::printf(
        "               te::sbe uses Castagnoli CRC32C (reflected poly 0x82F63B78, check 0xE3069283)\n");
    std::printf(
        "               The two checksums are NOT interchangeable; each codec runs its own native\n");
    std::printf(
        "               checksum in the \"With checksum\" group. The \"Without checksum\" group\n");
    std::printf(
        "               compares pure codec paths (gateway raw wire structs vs raw SBE, no CRC).\n");
    std::printf(
        "Iterations: NewOrder=%llu (warmup %llu), L2 Snapshot=%llu (warmup %llu)\n",
        static_cast<unsigned long long>(new_order_iters),
        static_cast<unsigned long long>(new_order_warmup),
        static_cast<unsigned long long>(snapshot_iters),
        static_cast<unsigned long long>(snapshot_warmup));
    std::printf(
        "Heap Allocs column = total encode/decode allocations across measured iterations.\n\n");
    std::printf(
        "| Scenario | Codec | Checksum | Frame Bytes | Encode ns/msg | Encode M/s | Decode ns/msg | Decode M/s | Heap Allocs |\n");
    std::printf(
        "|---|---|---|---:|---:|---:|---:|---:|---:|\n");
}

void PrintRow(const BenchRow& row) {
    std::printf(
        "| %s | %s | %s | %zu | %.2f | %.2f | %.2f | %.2f | %llu/%llu |\n",
        row.scenario, row.codec, row.checksum, row.frame_bytes,
        row.encode.ns_per_msg, row.encode.millions_per_sec,
        row.decode.ns_per_msg, row.decode.millions_per_sec,
        static_cast<unsigned long long>(row.encode.allocs),
        static_cast<unsigned long long>(row.decode.allocs));
}

// ---------------------------------------------------------------------------
// Benchmark driver
// ---------------------------------------------------------------------------

int RunBenchmarks() {
    constexpr std::uint64_t kNewOrderWarmup = 20'000;
    constexpr std::uint64_t kNewOrderIterations = 500'000;
    constexpr std::uint64_t kSnapshotWarmup = 5'000;
    constexpr std::uint64_t kSnapshotIterations = 60'000;

    const gateway::wire::NewOrderMessage new_order = MakeNewOrder();
    const gateway::wire::OrderMessage new_order_variant = new_order;
    const SnapshotBenchInput snapshot = MakeSnapshotInput();
    const GatewaySnapshotVariants snapshot_variants =
        MakeGatewaySnapshotVariants(snapshot);

    constexpr std::size_t kMaxNewOrderFrameBytes = 256;
    constexpr std::size_t kMaxSnapshotFrameBytes = 1024;

    std::array<std::byte, kMaxNewOrderFrameBytes> nw_gw_native_buf{};
    std::array<std::byte, kMaxNewOrderFrameBytes> nw_gw_raw_buf{};
    std::array<std::byte, kMaxNewOrderFrameBytes> nw_sbe_framed_buf{};
    std::array<std::byte, kMaxNewOrderFrameBytes> nw_sbe_raw_buf{};

    std::array<std::byte, kMaxSnapshotFrameBytes> snap_gw_native_buf{};
    std::array<std::byte, kMaxSnapshotFrameBytes> snap_gw_raw_buf{};
    std::array<std::byte, kMaxSnapshotFrameBytes> snap_sbe_framed_buf{};
    std::array<std::byte, kMaxSnapshotFrameBytes> snap_sbe_raw_buf{};

    // Pre-encode one frame per codec for decode measurements and validation.
    const std::size_t nw_gw_native_bytes = EncodeGatewayNewOrderNative(
        new_order_variant, kGatewaySequence, nw_gw_native_buf);
    const std::size_t nw_gw_raw_bytes =
        EncodeGatewayNewOrderRaw(new_order, nw_gw_raw_buf);
    std::size_t nw_sbe_framed_bytes = 0;
    std::size_t nw_sbe_raw_bytes = 0;
    const bool nw_sbe_framed_ok = EncodeSbeNewOrderFramed(
        new_order, kGatewaySequence, nw_sbe_framed_buf, &nw_sbe_framed_bytes);
    const bool nw_sbe_raw_ok = EncodeSbeNewOrderPayload(
        new_order, nw_sbe_raw_buf, &nw_sbe_raw_bytes);

    const std::size_t snap_gw_native_bytes = EncodeGatewaySnapshotNative(
        snapshot_variants, snapshot.begin_sequence, snap_gw_native_buf);
    const std::size_t snap_gw_raw_bytes =
        EncodeGatewaySnapshotRaw(snapshot, snap_gw_raw_buf);
    std::size_t snap_sbe_framed_bytes = 0;
    std::size_t snap_sbe_raw_bytes = 0;
    const bool snap_sbe_framed_ok = EncodeSbeSnapshotFramed(
        snapshot, snap_sbe_framed_buf, &snap_sbe_framed_bytes);
    const bool snap_sbe_raw_ok = EncodeSbeSnapshotPayload(
        snapshot, snap_sbe_raw_buf, &snap_sbe_raw_bytes);

    constexpr std::size_t kExpectedNewOrderGwNative = 24 + 64;
    constexpr std::size_t kExpectedNewOrderGwRaw = 64;
    constexpr std::size_t kExpectedNewOrderSbeFramed = 24 + 8 + 64;
    constexpr std::size_t kExpectedNewOrderSbeRaw = 8 + 64;
    constexpr std::size_t kExpectedSnapshotGwNative =
        (24 + 32) + kSnapshotLevels * (24 + 48) + (24 + 32);
    constexpr std::size_t kExpectedSnapshotGwRaw =
        32 + kSnapshotLevels * 48 + 32;
    constexpr std::size_t kExpectedSnapshotSbeRaw =
        8 + 64 + 4 + kSnapshotLevels * 48;
    constexpr std::size_t kExpectedSnapshotSbeFramed =
        24 + kExpectedSnapshotSbeRaw;

    if (!nw_sbe_framed_ok || !nw_sbe_raw_ok || !snap_sbe_framed_ok ||
        !snap_sbe_raw_ok || nw_gw_native_bytes != kExpectedNewOrderGwNative ||
        nw_gw_raw_bytes != kExpectedNewOrderGwRaw ||
        nw_sbe_framed_bytes != kExpectedNewOrderSbeFramed ||
        nw_sbe_raw_bytes != kExpectedNewOrderSbeRaw ||
        snap_gw_native_bytes != kExpectedSnapshotGwNative ||
        snap_gw_raw_bytes != kExpectedSnapshotGwRaw ||
        snap_sbe_raw_bytes != kExpectedSnapshotSbeRaw ||
        snap_sbe_framed_bytes != kExpectedSnapshotSbeFramed) {
        std::fprintf(stderr, "sbe_bench: frame encoding/size check failed\n");
        return 1;
    }

    // Validate one decode per codec before timing.
    gateway::wire::NewOrderMessage nw_gw_native_decoded{};
    gateway::wire::NewOrderMessage nw_gw_raw_decoded{};
    gateway::wire::NewOrderMessage nw_sbe_framed_decoded{};
    gateway::wire::NewOrderMessage nw_sbe_raw_decoded{};

    SnapshotDecoded snap_gw_native_decoded{};
    SnapshotDecoded snap_gw_raw_decoded{};
    SnapshotDecoded snap_sbe_framed_decoded{};
    SnapshotDecoded snap_sbe_raw_decoded{};

    const bool valid =
        DecodeGatewayNewOrderNative(
            std::span<const std::byte>{nw_gw_native_buf.data(),
                                       nw_gw_native_bytes},
            &nw_gw_native_decoded) &&
        DecodeGatewayNewOrderRaw(
            std::span<const std::byte>{nw_gw_raw_buf.data(),
                                       nw_gw_raw_bytes},
            &nw_gw_raw_decoded) &&
        DecodeSbeNewOrderFramed(
            std::span<const std::byte>{nw_sbe_framed_buf.data(),
                                       nw_sbe_framed_bytes},
            &nw_sbe_framed_decoded) &&
        DecodeSbeNewOrderPayload(
            std::span<const std::byte>{nw_sbe_raw_buf.data(),
                                       nw_sbe_raw_bytes},
            &nw_sbe_raw_decoded) &&
        DecodeGatewaySnapshotNative(
            std::span<const std::byte>{snap_gw_native_buf.data(),
                                       snap_gw_native_bytes},
            &snap_gw_native_decoded) &&
        DecodeGatewaySnapshotRaw(
            std::span<const std::byte>{snap_gw_raw_buf.data(),
                                       snap_gw_raw_bytes},
            &snap_gw_raw_decoded) &&
        DecodeSbeSnapshotFramed(
            std::span<const std::byte>{snap_sbe_framed_buf.data(),
                                       snap_sbe_framed_bytes},
            &snap_sbe_framed_decoded) &&
        DecodeSbeSnapshotPayload(
            std::span<const std::byte>{snap_sbe_raw_buf.data(),
                                       snap_sbe_raw_bytes},
            &snap_sbe_raw_decoded);
    if (!valid || !(nw_gw_native_decoded == new_order) ||
        !(nw_gw_raw_decoded == new_order) ||
        !(nw_sbe_framed_decoded == new_order) ||
        !(nw_sbe_raw_decoded == new_order) ||
        !SnapshotMatches(snap_gw_native_decoded, snapshot) ||
        !SnapshotMatches(snap_gw_raw_decoded, snapshot) ||
        !SnapshotMatches(snap_sbe_framed_decoded, snapshot) ||
        !SnapshotMatches(snap_sbe_raw_decoded, snapshot)) {
        std::fprintf(stderr, "sbe_bench: round-trip validation failed\n");
        return 1;
    }

    // Encode-time scratch buffers (reused across iterations, zero alloc).
    std::array<std::byte, kMaxNewOrderFrameBytes> nw_gw_raw_encode_buf{};
    std::array<std::byte, kMaxNewOrderFrameBytes> nw_sbe_framed_encode_buf{};
    std::array<std::byte, kMaxNewOrderFrameBytes> nw_sbe_raw_encode_buf{};
    std::array<std::byte, kMaxSnapshotFrameBytes> snap_gw_native_encode_buf{};
    std::array<std::byte, kMaxSnapshotFrameBytes> snap_gw_raw_encode_buf{};
    std::array<std::byte, kMaxSnapshotFrameBytes> snap_sbe_framed_encode_buf{};
    std::array<std::byte, kMaxSnapshotFrameBytes> snap_sbe_raw_encode_buf{};

    // ---- NewOrder encode/decode lambdas -------------------------------
    auto gw_nw_encode = [&](std::uint64_t) noexcept -> std::uint64_t {
        const gateway::wire::EncodeResult result =
            gateway::wire::EncodeOrderMessage(new_order_variant,
                                              kGatewaySequence, 0U);
        EscapeMemory(&result);
        return result.ok() ? result.frame.size : 0U;
    };
    auto gw_nw_decode = [&](std::uint64_t) noexcept -> std::uint64_t {
        const bool ok = DecodeGatewayNewOrderNative(
            std::span<const std::byte>{nw_gw_native_buf.data(),
                                       nw_gw_native_bytes},
            &nw_gw_native_decoded);
        EscapeMemory(&nw_gw_native_decoded);
        return ok ? (nw_gw_native_decoded.request_id ^
                     static_cast<std::uint64_t>(nw_gw_native_decoded.qty) ^
                     nw_gw_native_decoded.symbol_id)
                  : 0U;
    };
    auto gw_nw_raw_encode = [&](std::uint64_t) noexcept -> std::uint64_t {
        const std::size_t n = EncodeGatewayNewOrderRaw(
            new_order, nw_gw_raw_encode_buf);
        EscapeMemory(nw_gw_raw_encode_buf.data());
        return n;
    };
    auto gw_nw_raw_decode = [&](std::uint64_t) noexcept -> std::uint64_t {
        const bool ok = DecodeGatewayNewOrderRaw(
            std::span<const std::byte>{nw_gw_raw_buf.data(), nw_gw_raw_bytes},
            &nw_gw_raw_decoded);
        EscapeMemory(&nw_gw_raw_decoded);
        return ok ? (nw_gw_raw_decoded.request_id ^
                     static_cast<std::uint64_t>(nw_gw_raw_decoded.qty) ^
                     nw_gw_raw_decoded.symbol_id)
                  : 0U;
    };
    auto sbe_nw_encode = [&](std::uint64_t) noexcept -> std::uint64_t {
        std::size_t written = 0;
        const bool ok = EncodeSbeNewOrderFramed(
            new_order, kGatewaySequence, nw_sbe_framed_encode_buf, &written);
        EscapeMemory(nw_sbe_framed_encode_buf.data());
        return ok ? written : 0U;
    };
    auto sbe_nw_decode = [&](std::uint64_t) noexcept -> std::uint64_t {
        const bool ok = DecodeSbeNewOrderFramed(
            std::span<const std::byte>{nw_sbe_framed_buf.data(),
                                       nw_sbe_framed_bytes},
            &nw_sbe_framed_decoded);
        EscapeMemory(&nw_sbe_framed_decoded);
        return ok ? (nw_sbe_framed_decoded.request_id ^
                     static_cast<std::uint64_t>(nw_sbe_framed_decoded.qty) ^
                     nw_sbe_framed_decoded.symbol_id)
                  : 0U;
    };
    auto sbe_nw_raw_encode = [&](std::uint64_t) noexcept -> std::uint64_t {
        std::size_t written = 0;
        const bool ok = EncodeSbeNewOrderPayload(
            new_order, nw_sbe_raw_encode_buf, &written);
        EscapeMemory(nw_sbe_raw_encode_buf.data());
        return ok ? written : 0U;
    };
    auto sbe_nw_raw_decode = [&](std::uint64_t) noexcept -> std::uint64_t {
        const bool ok = DecodeSbeNewOrderPayload(
            std::span<const std::byte>{nw_sbe_raw_buf.data(),
                                       nw_sbe_raw_bytes},
            &nw_sbe_raw_decoded);
        EscapeMemory(&nw_sbe_raw_decoded);
        return ok ? (nw_sbe_raw_decoded.request_id ^
                     static_cast<std::uint64_t>(nw_sbe_raw_decoded.qty) ^
                     nw_sbe_raw_decoded.symbol_id)
                  : 0U;
    };

    // ---- L2 snapshot encode/decode lambdas ----------------------------
    auto gw_snap_encode = [&](std::uint64_t) noexcept -> std::uint64_t {
        const std::size_t n = EncodeGatewaySnapshotNative(
            snapshot_variants, snapshot.begin_sequence,
            snap_gw_native_encode_buf);
        EscapeMemory(snap_gw_native_encode_buf.data());
        return n;
    };
    auto gw_snap_decode = [&](std::uint64_t) noexcept -> std::uint64_t {
        const bool ok = DecodeGatewaySnapshotNative(
            std::span<const std::byte>{snap_gw_native_buf.data(),
                                       snap_gw_native_bytes},
            &snap_gw_native_decoded);
        EscapeMemory(&snap_gw_native_decoded);
        return ok ? (snap_gw_native_decoded.begin.snapshot_id ^
                     static_cast<std::uint64_t>(
                         snap_gw_native_decoded.levels[0].price) ^
                     static_cast<std::uint64_t>(
                         snap_gw_native_decoded.levels[kSnapshotLevels - 1U].qty))
                  : 0U;
    };
    auto gw_snap_raw_encode = [&](std::uint64_t) noexcept -> std::uint64_t {
        const std::size_t n =
            EncodeGatewaySnapshotRaw(snapshot, snap_gw_raw_encode_buf);
        EscapeMemory(snap_gw_raw_encode_buf.data());
        return n;
    };
    auto gw_snap_raw_decode = [&](std::uint64_t) noexcept -> std::uint64_t {
        const bool ok = DecodeGatewaySnapshotRaw(
            std::span<const std::byte>{snap_gw_raw_buf.data(),
                                       snap_gw_raw_bytes},
            &snap_gw_raw_decoded);
        EscapeMemory(&snap_gw_raw_decoded);
        return ok ? (snap_gw_raw_decoded.begin.snapshot_id ^
                     static_cast<std::uint64_t>(
                         snap_gw_raw_decoded.levels[0].price) ^
                     static_cast<std::uint64_t>(
                         snap_gw_raw_decoded.levels[kSnapshotLevels - 1U].qty))
                  : 0U;
    };
    auto sbe_snap_encode = [&](std::uint64_t) noexcept -> std::uint64_t {
        std::size_t written = 0;
        const bool ok = EncodeSbeSnapshotFramed(
            snapshot, snap_sbe_framed_encode_buf, &written);
        EscapeMemory(snap_sbe_framed_encode_buf.data());
        return ok ? written : 0U;
    };
    auto sbe_snap_decode = [&](std::uint64_t) noexcept -> std::uint64_t {
        const bool ok = DecodeSbeSnapshotFramed(
            std::span<const std::byte>{snap_sbe_framed_buf.data(),
                                       snap_sbe_framed_bytes},
            &snap_sbe_framed_decoded);
        EscapeMemory(&snap_sbe_framed_decoded);
        return ok ? (snap_sbe_framed_decoded.begin.snapshot_id ^
                     static_cast<std::uint64_t>(
                         snap_sbe_framed_decoded.levels[0].price) ^
                     static_cast<std::uint64_t>(
                         snap_sbe_framed_decoded.levels[kSnapshotLevels - 1U].qty))
                  : 0U;
    };
    auto sbe_snap_raw_encode = [&](std::uint64_t) noexcept -> std::uint64_t {
        std::size_t written = 0;
        const bool ok = EncodeSbeSnapshotPayload(
            snapshot, snap_sbe_raw_encode_buf, &written);
        EscapeMemory(snap_sbe_raw_encode_buf.data());
        return ok ? written : 0U;
    };
    auto sbe_snap_raw_decode = [&](std::uint64_t) noexcept -> std::uint64_t {
        const bool ok = DecodeSbeSnapshotPayload(
            std::span<const std::byte>{snap_sbe_raw_buf.data(),
                                       snap_sbe_raw_bytes},
            &snap_sbe_raw_decoded);
        EscapeMemory(&snap_sbe_raw_decoded);
        return ok ? (snap_sbe_raw_decoded.begin.snapshot_id ^
                     static_cast<std::uint64_t>(
                         snap_sbe_raw_decoded.levels[0].price) ^
                     static_cast<std::uint64_t>(
                         snap_sbe_raw_decoded.levels[kSnapshotLevels - 1U].qty))
                  : 0U;
    };

    std::array<BenchRow, 8> rows{};
    std::size_t row_count = 0;

    auto add_row = [&](const char* scenario, const char* codec,
                       const char* checksum, std::size_t frame_bytes,
                       auto&& encode_fn, auto&& decode_fn,
                       std::uint64_t warmup, std::uint64_t iterations,
                       bool is_sbe) {
        BenchRow& row = rows[row_count++];
        row.scenario = scenario;
        row.codec = codec;
        row.checksum = checksum;
        row.frame_bytes = frame_bytes;
        row.encode = MeasureLoop(warmup, iterations, encode_fn);
        row.decode = MeasureLoop(warmup, iterations, decode_fn);
        row.is_sbe = is_sbe;
    };

    constexpr const char* kGatewayCrc = "IEEE CRC32 (0xEDB88320)";
    constexpr const char* kSbeCrc = "CRC32C (0x82F63B78)";
    constexpr const char* kNoChecksum = "none";

    add_row("NewOrderMessage", "gateway::wire", kGatewayCrc,
            nw_gw_native_bytes, gw_nw_encode, gw_nw_decode,
            kNewOrderWarmup, kNewOrderIterations, false);
    add_row("NewOrderMessage", "te::sbe", kSbeCrc, nw_sbe_framed_bytes,
            sbe_nw_encode, sbe_nw_decode, kNewOrderWarmup,
            kNewOrderIterations, true);
    add_row("NewOrderMessage", "gateway::wire (raw)", kNoChecksum,
            nw_gw_raw_bytes, gw_nw_raw_encode, gw_nw_raw_decode,
            kNewOrderWarmup, kNewOrderIterations, false);
    add_row("NewOrderMessage", "te::sbe (raw)", kNoChecksum,
            nw_sbe_raw_bytes, sbe_nw_raw_encode, sbe_nw_raw_decode,
            kNewOrderWarmup, kNewOrderIterations, true);

    add_row("L2 Snapshot (10 levels)", "gateway::wire", kGatewayCrc,
            snap_gw_native_bytes, gw_snap_encode, gw_snap_decode,
            kSnapshotWarmup, kSnapshotIterations, false);
    add_row("L2 Snapshot (10 levels)", "te::sbe", kSbeCrc,
            snap_sbe_framed_bytes, sbe_snap_encode, sbe_snap_decode,
            kSnapshotWarmup, kSnapshotIterations, true);
    add_row("L2 Snapshot (10 levels)", "gateway::wire (raw)", kNoChecksum,
            snap_gw_raw_bytes, gw_snap_raw_encode, gw_snap_raw_decode,
            kSnapshotWarmup, kSnapshotIterations, false);
    add_row("L2 Snapshot (10 levels)", "te::sbe (raw)", kNoChecksum,
            snap_sbe_raw_bytes, sbe_snap_raw_encode, sbe_snap_raw_decode,
            kSnapshotWarmup, kSnapshotIterations, true);

    PrintTableHeader(kNewOrderIterations, kNewOrderWarmup,
                     kSnapshotIterations, kSnapshotWarmup);
    bool sbe_alloc_failure = false;
    for (std::size_t i = 0; i < row_count; ++i) {
        PrintRow(rows[i]);
        if (rows[i].is_sbe &&
            (rows[i].encode.allocs != 0U || rows[i].decode.allocs != 0U)) {
            sbe_alloc_failure = true;
        }
    }

    std::printf("\n");
    if (sbe_alloc_failure) {
        std::fprintf(stderr,
                     "sbe_bench: FAILED: te::sbe hot path performed heap allocations\n");
        return 1;
    }
    std::printf(
        "PASS: te::sbe hot path performed 0 heap allocations (all scenarios, with and without CRC32C).\n");
    return 0;
}

}  // namespace

int main() {
    if (!SelfTestAllocationCounter()) {
        std::fprintf(stderr,
                     "sbe_bench: allocation counter self-test failed\n");
        return 1;
    }
    return RunBenchmarks();
}
