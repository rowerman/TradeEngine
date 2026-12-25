#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <span>
#include <type_traits>

#include <te/sbe/dispatcher.h>
#include <te/sbe/fields.h>
#include <te/sbe/message_header.h>
#include <te/sbe/schema_dsl.h>
#include <te/sbe/status.h>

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
using te::sbe::EncodeMessageHeader;
using te::sbe::Endianness;
using te::sbe::FieldDesc;
using te::sbe::FieldRange;
using te::sbe::HandlerRoute;
using te::sbe::MakeDispatcher;
using te::sbe::MakeRoute;
using te::sbe::MessageHeader;
using te::sbe::MessageSchema;
using te::sbe::RoutesUnique;
using te::sbe::SchemaBounds;
using te::sbe::TemplateDispatcher;

constexpr std::size_t kSizeMax = std::numeric_limits<std::size_t>::max();

// ---------------------------------------------------------------------------
// SchemaBounds compile-time checks
// ---------------------------------------------------------------------------

using ContiguousFields =
    SchemaBounds<8, FieldDesc<0, std::uint32_t>, FieldDesc<4, std::uint16_t>,
                 FieldDesc<6, std::uint16_t>>;

using GappedFields =
    SchemaBounds<12, FieldDesc<0, std::uint8_t>, FieldDesc<4, std::uint32_t>>;

using RangeFields = SchemaBounds<16, FieldRange<0, 8>, FieldRange<8, 8>>;

using EmptyFields = SchemaBounds<8>;

using ExactFitFields = SchemaBounds<8, FieldRange<0, 8>>;

static_assert(ContiguousFields::kBlockLength == 8);
static_assert(ContiguousFields::kFieldCount == 3);
static_assert(ContiguousFields::kWithinBlock);
static_assert(ContiguousFields::kNoOverlap);
static_assert(ContiguousFields::kValid);

static_assert(GappedFields::kBlockLength == 12);
static_assert(GappedFields::kFieldCount == 2);
static_assert(GappedFields::kValid);

static_assert(RangeFields::kFieldCount == 2);
static_assert(RangeFields::kValid);

static_assert(EmptyFields::kFieldCount == 0);
static_assert(EmptyFields::kValid);

static_assert(ExactFitFields::kValid);

// Within-block positive cases.
static_assert(te::sbe::CheckWithinBlock<8, FieldDesc<0, std::uint64_t>>());
static_assert(te::sbe::CheckWithinBlock<8, FieldDesc<1, std::uint32_t>,
                                        FieldDesc<5, std::uint16_t>>());
static_assert(te::sbe::CheckWithinBlock<0>());
static_assert(te::sbe::CheckWithinBlock<kSizeMax, FieldRange<kSizeMax - 2, 2>>());

// Within-block negative cases (exact edge, one-past-end, overflow).
static_assert(!te::sbe::CheckWithinBlock<8, FieldDesc<8, std::uint16_t>>());
static_assert(!te::sbe::CheckWithinBlock<8, FieldDesc<7, std::uint16_t>>());
static_assert(!te::sbe::CheckWithinBlock<8, FieldDesc<9, std::uint8_t>>());
static_assert(!te::sbe::CheckWithinBlock<8, FieldDesc<kSizeMax, std::uint8_t>>());
static_assert(!te::sbe::CheckWithinBlock<8, FieldRange<kSizeMax - 3, 16>>());
static_assert(!te::sbe::CheckWithinBlock<kSizeMax, FieldRange<kSizeMax - 2, 8>>());
static_assert(!te::sbe::CheckWithinBlock<8, FieldDesc<0, std::uint32_t>,
                                         FieldDesc<6, std::uint32_t>>());

// Non-overlap positive cases: adjacent intervals and gaps, in either order.
static_assert(te::sbe::CheckNoOverlap<FieldDesc<0, std::uint32_t>,
                                      FieldDesc<4, std::uint32_t>>());
static_assert(te::sbe::CheckNoOverlap<FieldDesc<4, std::uint32_t>,
                                      FieldDesc<0, std::uint32_t>>());
static_assert(te::sbe::CheckNoOverlap<FieldDesc<0, std::uint8_t>,
                                      FieldDesc<2, std::uint8_t>,
                                      FieldDesc<4, std::uint8_t>>());
static_assert(te::sbe::CheckNoOverlap<FieldRange<0, 8>, FieldRange<8, 4>,
                                      FieldRange<12, 4>>());
static_assert(te::sbe::CheckNoOverlap<>());
static_assert(te::sbe::CheckNoOverlap<FieldDesc<0, std::uint32_t>>());
static_assert(te::sbe::CheckNoOverlap<FieldRange<2, 0>, FieldRange<0, 4>>());

// Non-overlap negative cases: partial overlap, containment, identical offsets.
static_assert(!te::sbe::CheckNoOverlap<FieldDesc<0, std::uint32_t>,
                                       FieldDesc<3, std::uint32_t>>());
static_assert(!te::sbe::CheckNoOverlap<FieldDesc<4, std::uint32_t>,
                                       FieldDesc<1, std::uint32_t>>());
static_assert(!te::sbe::CheckNoOverlap<FieldDesc<0, std::uint32_t>,
                                       FieldDesc<0, std::uint8_t>>());
static_assert(!te::sbe::CheckNoOverlap<FieldDesc<0, std::uint32_t>,
                                       FieldDesc<1, std::uint8_t>>());
static_assert(!te::sbe::CheckNoOverlap<FieldDesc<0, std::uint8_t>,
                                       FieldDesc<2, std::uint8_t>,
                                       FieldDesc<2, std::uint8_t>>());
// Three contiguous adjacent fields are legal (touching endpoints only).
static_assert(te::sbe::CheckNoOverlap<FieldDesc<0, std::uint8_t>,
                                      FieldDesc<2, std::uint8_t>,
                                      FieldDesc<1, std::uint8_t>>());
static_assert(!te::sbe::CheckNoOverlap<FieldDesc<0, std::uint8_t>,
                                       FieldDesc<2, std::uint16_t>,
                                       FieldDesc<1, std::uint16_t>>());
static_assert(!te::sbe::CheckNoOverlap<FieldRange<0, 8>, FieldRange<7, 4>,
                                       FieldRange<12, 4>>());

// Overflow-safe interval math with extreme offsets.
static_assert(te::sbe::CheckNoOverlap<FieldDesc<0, std::uint32_t>,
                                      FieldDesc<kSizeMax - 1, std::uint16_t>>());
static_assert(te::sbe::CheckNoOverlap<FieldDesc<kSizeMax - 1, std::uint16_t>,
                                      FieldDesc<0, std::uint32_t>>());
static_assert(te::sbe::CheckNoOverlap<FieldRange<kSizeMax, 8>, FieldRange<0, 8>>());
static_assert(!te::sbe::CheckNoOverlap<FieldRange<kSizeMax - 3, 8>,
                                       FieldRange<kSizeMax - 5, 8>>());

// MessageSchema composition.
using OrderSchema =
    MessageSchema<1, 10, 2, 16, FieldDesc<0, std::uint32_t>,
                  FieldDesc<4, std::uint64_t>, FieldDesc<12, std::uint32_t>>;

static_assert(OrderSchema::kSchemaId == 1);
static_assert(OrderSchema::kTemplateId == 10);
static_assert(OrderSchema::kVersion == 2);
static_assert(OrderSchema::kBlockLength == 16);
static_assert(OrderSchema::kFieldCount == 3);
static_assert(std::is_same_v<
              OrderSchema::Bounds,
              SchemaBounds<16, FieldDesc<0, std::uint32_t>,
                           FieldDesc<4, std::uint64_t>,
                           FieldDesc<12, std::uint32_t>>>);
static_assert(OrderSchema::Bounds::kValid);

// ---------------------------------------------------------------------------
// Route uniqueness helper checks
// ---------------------------------------------------------------------------

struct DummyHandler {
    constexpr void operator()(const MessageHeader&, std::span<const std::byte>) const noexcept {}
};

using RouteA = HandlerRoute<1, 10, DummyHandler>;
using RouteB = HandlerRoute<2, 10, DummyHandler>;
using RouteC = HandlerRoute<1, 10, DummyHandler>;
using RouteD = HandlerRoute<1, 11, DummyHandler>;

// Same template_id under different schema_ids is legal and distinct.
static_assert(RoutesUnique<RouteA, RouteB>());
// Different template_id under the same schema_id is legal and distinct.
static_assert(RoutesUnique<RouteA, RouteD>());
static_assert(RoutesUnique<RouteA, RouteB, RouteD>());
static_assert(RoutesUnique<>());
static_assert(RoutesUnique<RouteA>());
// Duplicate (schema_id, template_id) pairs are rejected.
static_assert(!RoutesUnique<RouteA, RouteC>());
static_assert(!RoutesUnique<RouteC, RouteA>());
static_assert(!RoutesUnique<RouteA, RouteB, RouteC>());
static_assert(!RoutesUnique<RouteB, RouteA, RouteC>());
static_assert(!RoutesUnique<RouteB, RouteA, RouteA>());

using UniqDispatcher = TemplateDispatcher<Endianness::kLittle, RouteA, RouteB, RouteD>;
static_assert(UniqDispatcher::kRouteCount == 3);
static_assert(UniqDispatcher::kRoutesUnique);
static_assert(UniqDispatcher::kOrder == Endianness::kLittle);

// ---------------------------------------------------------------------------
// Runtime dispatcher helpers
// ---------------------------------------------------------------------------

struct CallLog {
    int s1_t10 = 0;
    int s2_t10 = 0;
    int s1_t20 = 0;
    int unknown_calls = 0;
    MessageHeader last_header{};
    std::size_t last_body_size = 0;
    std::byte first_body_byte{0};
    bool body_matches = false;
};

template <Endianness Order>
std::size_t BuildFrame(std::span<std::byte> out, const MessageHeader& header,
                       std::span<const std::byte> body) {
    const std::size_t total = MessageHeader::kEncodedBytes + body.size();
    if (out.size() < total) {
        return 0;
    }
    if (EncodeMessageHeader<Order>(header, out) != CodecStatus::kOk) {
        return 0;
    }
    if (!body.empty()) {
        std::memcpy(out.data() + MessageHeader::kEncodedBytes, body.data(), body.size());
    }
    return total;
}

void TestSchemaBoundsRuntimeHelpers() {
    CHECK(ContiguousFields::kValid);
    CHECK(GappedFields::kValid);
    CHECK(RangeFields::kValid);
    CHECK(te::sbe::CheckWithinBlock<8, FieldDesc<7, std::uint16_t>>() == false);
    CHECK(te::sbe::CheckNoOverlap<FieldDesc<0, std::uint32_t>,
                                  FieldDesc<3, std::uint32_t>>() == false);
    CHECK(te::sbe::CheckNoOverlap<FieldDesc<0, std::uint32_t>,
                                  FieldDesc<4, std::uint32_t>>() == true);
    CHECK(te::sbe::CheckNoOverlap<FieldDesc<kSizeMax - 1, std::uint16_t>,
                                  FieldDesc<0, std::uint32_t>>() == true);
}

void TestMultiSchemaSameTemplateIsolation() {
    CallLog log;
    auto dispatcher = MakeDispatcher(
        MakeRoute<1, 10>([&log](const MessageHeader& header,
                                std::span<const std::byte> body) noexcept {
            ++log.s1_t10;
            log.last_header = header;
            log.last_body_size = body.size();
            if (!body.empty()) {
                log.first_body_byte = body[0];
            }
            return CodecStatus::kOk;
        }),
        MakeRoute<2, 10>([&log](const MessageHeader& header,
                                std::span<const std::byte> body) noexcept {
            ++log.s2_t10;
            log.last_header = header;
            log.last_body_size = body.size();
            if (!body.empty()) {
                log.first_body_byte = body[0];
            }
            return CodecStatus::kInvalidLength;
        }),
        MakeRoute<1, 20>([&log](const MessageHeader& header,
                                std::span<const std::byte>) noexcept {
            ++log.s1_t20;
            log.last_header = header;
            return CodecStatus::kChecksumMismatch;
        }));

    const std::array<std::byte, 4> body{std::byte{0x11}, std::byte{0x22},
                                        std::byte{0x33}, std::byte{0x44}};

    MessageHeader header{};
    header.block_length = 4;
    header.schema_id = 1;
    header.template_id = 10;
    header.version = 3;

    CHECK(dispatcher.Dispatch(header, body) == CodecStatus::kOk);
    CHECK(log.s1_t10 == 1);
    CHECK(log.s2_t10 == 0);
    CHECK(log.s1_t20 == 0);
    CHECK(log.last_header.schema_id == 1);
    CHECK(log.last_header.template_id == 10);
    CHECK(log.last_header.version == 3);
    CHECK(log.last_body_size == 4);
    CHECK(log.first_body_byte == std::byte{0x11});

    header.schema_id = 2;
    header.template_id = 10;
    CHECK(dispatcher.Dispatch(header, body) == CodecStatus::kInvalidLength);
    CHECK(log.s1_t10 == 1);
    CHECK(log.s2_t10 == 1);
    CHECK(log.s1_t20 == 0);
    CHECK(log.last_header.schema_id == 2);
    CHECK(log.last_header.template_id == 10);

    header.schema_id = 1;
    header.template_id = 20;
    CHECK(dispatcher.Dispatch(header, std::span<const std::byte>{}) ==
          CodecStatus::kChecksumMismatch);
    CHECK(log.s1_t10 == 1);
    CHECK(log.s2_t10 == 1);
    CHECK(log.s1_t20 == 1);
    CHECK(log.last_header.schema_id == 1);
    CHECK(log.last_header.template_id == 20);
}

void TestVoidHandlerReturnsOk() {
    int calls = 0;
    auto dispatcher = MakeDispatcher(MakeRoute<7, 70>(
        [&calls](const MessageHeader&, std::span<const std::byte>) noexcept { ++calls; }));

    MessageHeader header{};
    header.schema_id = 7;
    header.template_id = 70;
    CHECK(dispatcher.Dispatch(header, std::span<const std::byte>{}) == CodecStatus::kOk);
    CHECK(calls == 1);
}

void TestUnknownFallbacks() {
    CallLog log;
    auto dispatcher = MakeDispatcher(
        MakeRoute<1, 10>([&log](const MessageHeader&, std::span<const std::byte>) noexcept {
            ++log.s1_t10;
            return CodecStatus::kOk;
        }),
        MakeRoute<2, 10>([&log](const MessageHeader&, std::span<const std::byte>) noexcept {
            ++log.s2_t10;
            return CodecStatus::kOk;
        }));

    // Known schema, unknown template -> kTemplateMismatch.
    MessageHeader header{};
    header.schema_id = 1;
    header.template_id = 99;
    CHECK(dispatcher.Dispatch(header, std::span<const std::byte>{}) ==
          CodecStatus::kTemplateMismatch);
    // Known template under another schema still counts as schema mismatch.
    header.schema_id = 9;
    header.template_id = 10;
    CHECK(dispatcher.Dispatch(header, std::span<const std::byte>{}) ==
          CodecStatus::kSchemaMismatch);
    // Completely unknown pair.
    header.schema_id = 9;
    header.template_id = 99;
    CHECK(dispatcher.Dispatch(header, std::span<const std::byte>{}) ==
          CodecStatus::kSchemaMismatch);
    CHECK(log.s1_t10 == 0);
    CHECK(log.s2_t10 == 0);

    // on_unknown fallback receives header and body for any unmatched key.
    const std::array<std::byte, 2> body{std::byte{0xAB}, std::byte{0xCD}};
    header.schema_id = 1;
    header.template_id = 99;
    const CodecStatus with_unknown = dispatcher.Dispatch(
        header, body,
        [&log](const MessageHeader& h, std::span<const std::byte> b) noexcept {
            ++log.unknown_calls;
            log.last_header = h;
            log.last_body_size = b.size();
            log.body_matches = b.size() == 2 && b[0] == std::byte{0xAB} &&
                               b[1] == std::byte{0xCD};
            return CodecStatus::kVersionMismatch;
        });
    CHECK(with_unknown == CodecStatus::kVersionMismatch);
    CHECK(log.unknown_calls == 1);
    CHECK(log.last_header.schema_id == 1);
    CHECK(log.last_header.template_id == 99);
    CHECK(log.last_body_size == 2);
    CHECK(log.body_matches);
    CHECK(log.s1_t10 == 0);
    CHECK(log.s2_t10 == 0);

    // Unknown schema + unknown template also falls back to on_unknown.
    header.schema_id = 9;
    header.template_id = 99;
    const CodecStatus unknown_void = dispatcher.Dispatch(
        header, body,
        [&log](const MessageHeader& h, std::span<const std::byte>) noexcept {
            ++log.unknown_calls;
            log.last_header = h;
        });
    CHECK(unknown_void == CodecStatus::kOk);
    CHECK(log.unknown_calls == 2);
    CHECK(log.last_header.schema_id == 9);

    // A matched route must not invoke on_unknown.
    header.schema_id = 1;
    header.template_id = 10;
    const CodecStatus matched = dispatcher.Dispatch(
        header, std::span<const std::byte>{},
        [&log](const MessageHeader&, std::span<const std::byte>) noexcept {
            ++log.unknown_calls;
            return CodecStatus::kDivideByZero;
        });
    CHECK(matched == CodecStatus::kOk);
    CHECK(log.s1_t10 == 1);
    CHECK(log.unknown_calls == 2);

    // Empty dispatcher reports schema mismatch and still falls back.
    TemplateDispatcher<> empty;
    header.schema_id = 1;
    header.template_id = 10;
    CHECK(empty.Dispatch(header, body) == CodecStatus::kSchemaMismatch);
    int empty_unknown = 0;
    CHECK(empty.Dispatch(header, body,
                         [&empty_unknown](const MessageHeader&,
                                          std::span<const std::byte>) noexcept {
                             ++empty_unknown;
                         }) == CodecStatus::kOk);
    CHECK(empty_unknown == 1);
}

template <Endianness Order>
void TestDispatchFrameEndianness() {
    CallLog log;
    auto dispatcher = MakeDispatcher<Order>(
        MakeRoute<1, 10>([&log](const MessageHeader& header,
                                std::span<const std::byte> body) noexcept {
            ++log.s1_t10;
            log.last_header = header;
            log.last_body_size = body.size();
            log.body_matches = body.size() == 3 && body[0] == std::byte{0x01} &&
                               body[1] == std::byte{0x02} && body[2] == std::byte{0x03};
            return CodecStatus::kOk;
        }),
        MakeRoute<2, 10>([&log](const MessageHeader& header,
                                std::span<const std::byte> body) noexcept {
            ++log.s2_t10;
            log.last_header = header;
            log.last_body_size = body.size();
            return CodecStatus::kOk;
        }));

    MessageHeader header{};
    header.block_length = 3;
    header.schema_id = 1;
    header.template_id = 10;
    header.version = 4;

    const std::array<std::byte, 3> body{std::byte{0x01}, std::byte{0x02}, std::byte{0x03}};
    std::array<std::byte, 32> frame{};
    const std::size_t frame_size = BuildFrame<Order>(frame, header, body);
    CHECK(frame_size == 11);

    const std::span<const std::byte> frame_span{frame.data(), frame_size};
    CHECK(dispatcher.DispatchFrame(frame_span) == CodecStatus::kOk);
    CHECK(log.s1_t10 == 1);
    CHECK(log.s2_t10 == 0);
    CHECK(log.last_header.block_length == 3);
    CHECK(log.last_header.schema_id == 1);
    CHECK(log.last_header.template_id == 10);
    CHECK(log.last_header.version == 4);
    CHECK(log.last_body_size == 3);
    CHECK(log.body_matches);

    // Frame with no body still dispatches with an empty body span.
    header.schema_id = 2;
    header.block_length = 0;
    const std::size_t header_only = BuildFrame<Order>(frame, header,
                                                      std::span<const std::byte>{});
    CHECK(header_only == MessageHeader::kEncodedBytes);
    CHECK(dispatcher.DispatchFrame(std::span<const std::byte>{frame.data(), header_only}) ==
          CodecStatus::kOk);
    CHECK(log.s2_t10 == 1);
    CHECK(log.last_header.schema_id == 2);
    CHECK(log.last_body_size == 0);

    // Truncated frames of 0..7 bytes return kTruncated without touching handlers.
    for (std::size_t size = 0; size < MessageHeader::kEncodedBytes; ++size) {
        CHECK(dispatcher.DispatchFrame(std::span<const std::byte>{frame.data(), size}) ==
              CodecStatus::kTruncated);
        int unknown_calls = 0;
        CHECK(dispatcher.DispatchFrame(
                  std::span<const std::byte>{frame.data(), size},
                  [&unknown_calls](const MessageHeader&,
                                   std::span<const std::byte>) noexcept {
                      ++unknown_calls;
                  }) == CodecStatus::kTruncated);
        CHECK(unknown_calls == 0);
    }
    CHECK(log.s1_t10 == 1);
    CHECK(log.s2_t10 == 1);

    // Unknown frame route fallback.
    header.schema_id = 1;
    header.template_id = 77;
    const std::size_t unknown_size = BuildFrame<Order>(frame, header, body);
    CHECK(dispatcher.DispatchFrame(
              std::span<const std::byte>{frame.data(), unknown_size}) ==
          CodecStatus::kTemplateMismatch);
    int unknown_calls = 0;
    CHECK(dispatcher.DispatchFrame(
              std::span<const std::byte>{frame.data(), unknown_size},
              [&unknown_calls](const MessageHeader& h,
                               std::span<const std::byte> b) noexcept {
                  ++unknown_calls;
                  return (h.schema_id == 1 && h.template_id == 77 && b.size() == 3)
                             ? CodecStatus::kOk
                             : CodecStatus::kInvalidLength;
              }) == CodecStatus::kOk);
    CHECK(unknown_calls == 1);
}

void TestDispatchFrameWrongEndianDoesNotMatch() {
    int little_calls = 0;
    auto little_dispatcher = MakeDispatcher<Endianness::kLittle>(
        MakeRoute<1, 10>([&little_calls](const MessageHeader&,
                                         std::span<const std::byte>) noexcept {
            ++little_calls;
            return CodecStatus::kOk;
        }));

    MessageHeader header{};
    header.block_length = 0;
    header.schema_id = 1;
    header.template_id = 10;
    header.version = 1;

    std::array<std::byte, 16> frame{};
    const std::size_t frame_size =
        BuildFrame<Endianness::kBig>(frame, header, std::span<const std::byte>{});
    CHECK(frame_size == MessageHeader::kEncodedBytes);
    CHECK(little_dispatcher.DispatchFrame(
              std::span<const std::byte>{frame.data(), frame_size}) ==
          CodecStatus::kSchemaMismatch);
    CHECK(little_calls == 0);
}

void TestRuntimeRouteFactoryHelpers() {
    MessageHeader header{};
    header.schema_id = 5;
    header.template_id = 50;
    int calls = 0;
    auto route = MakeRoute<5, 50>([&calls](const MessageHeader&,
                                           std::span<const std::byte>) noexcept {
        ++calls;
        return CodecStatus::kOk;
    });
    static_assert(decltype(route)::kSchemaId == 5);
    static_assert(decltype(route)::kTemplateId == 50);

    auto dispatcher = MakeDispatcher(route);
    CHECK(dispatcher.Dispatch(header, std::span<const std::byte>{}) == CodecStatus::kOk);
    CHECK(calls == 1);
}

}  // namespace

int main() {
    TestSchemaBoundsRuntimeHelpers();
    TestMultiSchemaSameTemplateIsolation();
    TestVoidHandlerReturnsOk();
    TestUnknownFallbacks();
    TestDispatchFrameEndianness<Endianness::kLittle>();
    TestDispatchFrameEndianness<Endianness::kBig>();
    TestDispatchFrameWrongEndianDoesNotMatch();
    TestRuntimeRouteFactoryHelpers();

    if (g_failures != 0) {
        std::fprintf(stderr, "te_sbe_schema_dispatch_test: %d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("te_sbe_schema_dispatch_test: all checks passed\n");
    return 0;
}
