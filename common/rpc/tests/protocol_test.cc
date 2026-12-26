#include "te/rpc/protocol.h"
#include "te/rpc/types.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string_view>
#include <type_traits>

namespace {

bool Check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "protocol_test failed: %s\n", message);
        return false;
    }
    return true;
}

struct StatusExpectation {
    te::rpc::RpcStatus status;
    std::uint16_t value;
    std::string_view name;
    bool client_semantic_error;
};

}  // namespace

int main() {
    static_assert(sizeof(te::rpc::RpcFrameHeader) == 24);
    static_assert(std::is_trivially_copyable_v<te::rpc::RpcFrameHeader>);
    static_assert(std::is_standard_layout_v<te::rpc::RpcFrameHeader>);
    static_assert(te::rpc::ToString(te::rpc::RpcStatus::kOk) == "Ok");
    static_assert(te::rpc::IsClientSemanticError(te::rpc::RpcStatus::kBadRequest));
    static_assert(!te::rpc::HasUnknownFlags(0x00));
    static_assert(te::rpc::HasUnknownFlags(0x80));
    static_assert(!te::rpc::IsResponse(0x00));
    static_assert(te::rpc::IsResponse(te::rpc::kFlagIsResponse));
    static_assert(!te::rpc::IsHeartbeat(0x00));
    static_assert(te::rpc::IsHeartbeat(te::rpc::kFlagIsHeartbeat));
    static_assert(!te::rpc::HasCrc32c(0x00));
    static_assert(te::rpc::HasCrc32c(te::rpc::kFlagHasCrc32c));
    static_assert(!te::rpc::IsCompressed(0x00));
    static_assert(te::rpc::IsCompressed(te::rpc::kFlagCompressed));
    static_assert(
        [] {
            constexpr te::rpc::RpcFrameHeader header{
                te::rpc::kProtocolMagic,
                te::rpc::kProtocolVersion,
                te::rpc::kFlagHasCrc32c,
                static_cast<std::uint16_t>(te::rpc::RpcStatus::kOk),
                0xBEEF,
                0x8001020304050607ULL,
                0x80010203U,
                0x80A0B0C0U,
            };
            std::array<std::uint8_t, te::rpc::kFrameHeaderSize> bytes{};
            te::rpc::EncodeFrameHeader(header, bytes);
            te::rpc::RpcFrameHeader decoded{};
            te::rpc::DecodeFrameHeader(bytes, decoded);
            return decoded.magic == header.magic && decoded.version == header.version &&
                   decoded.flags == header.flags && decoded.status == header.status &&
                   decoded.reserved == header.reserved && decoded.req_id == header.req_id &&
                   decoded.method_id == header.method_id &&
                   decoded.crc32c == header.crc32c;
        }());

    if (!Check(te::rpc::kFrameLengthPrefixSize == 4, "length prefix size") ||
        !Check(te::rpc::kFrameHeaderSize == 24, "frame header size") ||
        !Check(te::rpc::kProtocolMagic == 0x5250, "protocol magic") ||
        !Check(te::rpc::kProtocolVersion == 1, "protocol version") ||
        !Check(te::rpc::kMaxFrameSize ==
                   te::rpc::kMaxPayloadSize + te::rpc::kFrameHeaderSize,
               "maximum frame size") ||
        !Check(offsetof(te::rpc::RpcFrameHeader, magic) == 0, "magic offset") ||
        !Check(offsetof(te::rpc::RpcFrameHeader, version) == 2, "version offset") ||
        !Check(offsetof(te::rpc::RpcFrameHeader, flags) == 3, "flags offset") ||
        !Check(offsetof(te::rpc::RpcFrameHeader, status) == 4, "status offset") ||
        !Check(offsetof(te::rpc::RpcFrameHeader, reserved) == 6, "reserved offset") ||
        !Check(offsetof(te::rpc::RpcFrameHeader, req_id) == 8, "req_id offset") ||
        !Check(offsetof(te::rpc::RpcFrameHeader, method_id) == 16, "method_id offset") ||
        !Check(offsetof(te::rpc::RpcFrameHeader, crc32c) == 20, "crc32c offset")) {
        return 1;
    }

    if (!Check(te::rpc::kFlagIsResponse == 0x01, "response flag") ||
        !Check(te::rpc::kFlagIsHeartbeat == 0x02, "heartbeat flag") ||
        !Check(te::rpc::kFlagHasCrc32c == 0x04, "CRC flag") ||
        !Check(te::rpc::kFlagCompressed == 0x08, "compression flag") ||
        !Check(te::rpc::kKnownFlagsMask == 0x0F, "known flag mask") ||
        !Check(!te::rpc::HasUnknownFlags(0x00), "zero flags rejected") ||
        !Check(te::rpc::HasUnknownFlags(0x10), "bit 4 accepted") ||
        !Check(te::rpc::HasUnknownFlags(0x20), "bit 5 accepted") ||
        !Check(te::rpc::HasUnknownFlags(0x40), "bit 6 accepted") ||
        !Check(te::rpc::HasUnknownFlags(0x80), "bit 7 accepted") ||
        !Check(te::rpc::HasUnknownFlags(te::rpc::kFlagIsResponse | 0x80),
               "mixed known and unknown flags accepted") ||
        !Check(te::rpc::HasUnknownFlags(0xFF), "all flags accepted") ||
        !Check(!te::rpc::IsResponse(0x00) && te::rpc::IsResponse(0x0F), "response helper") ||
        !Check(!te::rpc::IsHeartbeat(0x00) && te::rpc::IsHeartbeat(0x0F),
               "heartbeat helper") ||
        !Check(!te::rpc::HasCrc32c(0x00) && te::rpc::HasCrc32c(0x0F), "CRC helper") ||
        !Check(!te::rpc::IsCompressed(0x00) && te::rpc::IsCompressed(0x0F),
               "compression helper")) {
        return 1;
    }

    constexpr std::array<StatusExpectation, 12> expectations{{
        {te::rpc::RpcStatus::kOk, 0, "Ok", false},
        {te::rpc::RpcStatus::kBadRequest, 1, "BadRequest", true},
        {te::rpc::RpcStatus::kMethodNotFound, 2, "MethodNotFound", true},
        {te::rpc::RpcStatus::kTimeout, 3, "Timeout", false},
        {te::rpc::RpcStatus::kCancelled, 4, "Cancelled", true},
        {te::rpc::RpcStatus::kConnectionClosed, 5, "ConnectionClosed", false},
        {te::rpc::RpcStatus::kOverloaded, 6, "Overloaded", false},
        {te::rpc::RpcStatus::kCircuitOpen, 7, "CircuitOpen", false},
        {te::rpc::RpcStatus::kLoopStopped, 8, "LoopStopped", false},
        {te::rpc::RpcStatus::kInternalError, 9, "InternalError", false},
        {te::rpc::RpcStatus::kCrcMismatch, 10, "CrcMismatch", false},
        {te::rpc::RpcStatus::kProtocolError, 11, "ProtocolError", false},
    }};
    for (const auto& expected : expectations) {
        if (!Check(static_cast<std::uint16_t>(expected.status) == expected.value,
                   "status value") ||
            !Check(te::rpc::ToString(expected.status) == expected.name, "status name") ||
            !Check(te::rpc::IsClientSemanticError(expected.status) ==
                       expected.client_semantic_error,
                   "client semantic classification")) {
            return 1;
        }
    }
    if (!Check(te::rpc::ToString(static_cast<te::rpc::RpcStatus>(0xFFFF)) == "Unknown",
               "unknown status")) {
        return 1;
    }

    const te::rpc::CallOptions options;
    if (!Check(options.timeout == std::chrono::milliseconds{5000}, "default timeout") ||
        !Check(!options.idempotent, "default idempotency") ||
        !Check(options.max_retries == 0, "default retries") ||
        !Check(options.enable_crc32c, "default CRC") ||
        !Check(!options.stop_token.stop_possible(), "default stop token")) {
        return 1;
    }

    const te::rpc::RpcFrameHeader header{
        te::rpc::kProtocolMagic,
        te::rpc::kProtocolVersion,
        static_cast<std::uint8_t>(
            te::rpc::kFlagIsResponse | te::rpc::kFlagHasCrc32c),
        static_cast<std::uint16_t>(te::rpc::RpcStatus::kOverloaded),
        0,
        0x0102030405060708ULL,
        0xA1B2C3D4U,
        0xCAFEBABEU,
    };
    constexpr std::array<std::uint8_t, te::rpc::kFrameHeaderSize> expected_bytes{
        0x52, 0x50, 0x01, 0x05,
        0x00, 0x06, 0x00, 0x00,
        0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
        0xA1, 0xB2, 0xC3, 0xD4,
        0xCA, 0xFE, 0xBA, 0xBE,
    };
    std::array<std::uint8_t, te::rpc::kFrameHeaderSize> bytes{};
    te::rpc::EncodeFrameHeader(header, bytes);
    if (!Check(bytes == expected_bytes, "big-endian header encoding")) {
        return 1;
    }

    te::rpc::RpcFrameHeader decoded{};
    te::rpc::DecodeFrameHeader(bytes, decoded);
    if (!Check(decoded.magic == header.magic, "decoded magic") ||
        !Check(decoded.version == header.version, "decoded version") ||
        !Check(decoded.flags == header.flags, "decoded flags") ||
        !Check(decoded.status == header.status, "decoded status") ||
        !Check(decoded.reserved == header.reserved, "decoded reserved") ||
        !Check(decoded.req_id == header.req_id, "decoded request id") ||
        !Check(decoded.method_id == header.method_id, "decoded method id") ||
        !Check(decoded.crc32c == header.crc32c, "decoded CRC")) {
        return 1;
    }

    const te::rpc::RpcFrameHeader round_trip_header{
        static_cast<std::uint16_t>(0x8001),
        static_cast<std::uint8_t>(0x81),
        static_cast<std::uint8_t>(0x8F),
        static_cast<std::uint16_t>(0x8002),
        static_cast<std::uint16_t>(0xBEEF),
        static_cast<std::uint64_t>(0x8001020304050607ULL),
        static_cast<std::uint32_t>(0x80010203U),
        static_cast<std::uint32_t>(0x80A0B0C0U),
    };
    te::rpc::EncodeFrameHeader(round_trip_header, bytes);
    te::rpc::RpcFrameHeader prefilled{
        0xAAAA,
        0xAA,
        0xAA,
        0xAAAA,
        0xAAAA,
        0xAAAAAAAAAAAAAAAAULL,
        0xAAAAAAAAU,
        0xAAAAAAAAU,
    };
    te::rpc::DecodeFrameHeader(bytes, prefilled);
    if (!Check(prefilled.magic == round_trip_header.magic, "round-trip magic") ||
        !Check(prefilled.version == round_trip_header.version, "round-trip version") ||
        !Check(prefilled.flags == round_trip_header.flags, "round-trip flags") ||
        !Check(prefilled.status == round_trip_header.status, "round-trip status") ||
        !Check(prefilled.reserved == round_trip_header.reserved, "round-trip reserved") ||
        !Check(prefilled.req_id == round_trip_header.req_id, "round-trip request id") ||
        !Check(prefilled.method_id == round_trip_header.method_id,
               "round-trip method id") ||
        !Check(prefilled.crc32c == round_trip_header.crc32c, "round-trip CRC")) {
        return 1;
    }

    const te::rpc::RpcFrameHeader zero_header{};
    te::rpc::EncodeFrameHeader(zero_header, bytes);
    if (!Check(bytes ==
                   std::array<std::uint8_t, te::rpc::kFrameHeaderSize>{},
               "all-zero header encoding")) {
        return 1;
    }
    te::rpc::DecodeFrameHeader(bytes, prefilled);
    if (!Check(prefilled.magic == 0 && prefilled.version == 0 && prefilled.flags == 0 &&
                   prefilled.status == 0 && prefilled.reserved == 0 &&
                   prefilled.req_id == 0 && prefilled.method_id == 0 &&
                   prefilled.crc32c == 0,
               "all-zero header round trip")) {
        return 1;
    }

    const te::rpc::RpcFrameHeader ff_header{
        0xFFFF,
        0xFF,
        0xFF,
        0xFFFF,
        0xFFFF,
        0xFFFFFFFFFFFFFFFFULL,
        0xFFFFFFFFU,
        0xFFFFFFFFU,
    };
    constexpr std::array<std::uint8_t, te::rpc::kFrameHeaderSize> ff_bytes{
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    };
    te::rpc::EncodeFrameHeader(ff_header, bytes);
    if (!Check(bytes == ff_bytes, "all-FF header encoding")) {
        return 1;
    }
    te::rpc::DecodeFrameHeader(bytes, decoded);
    if (!Check(decoded.magic == 0xFFFF && decoded.version == 0xFF &&
                   decoded.flags == 0xFF && decoded.status == 0xFFFF &&
                   decoded.reserved == 0xFFFF &&
                   decoded.req_id == 0xFFFFFFFFFFFFFFFFULL &&
                   decoded.method_id == 0xFFFFFFFFU &&
                   decoded.crc32c == 0xFFFFFFFFU,
               "all-FF header round trip")) {
        return 1;
    }

    return 0;
}
