#include "te/net/base/countdown_latch.h"
#include "te/net/event_loop.h"
#include "te/net/event_loop_thread.h"
#include "te/net/tcp_connection.h"
#include "te/net/tcp_server.h"
#include "te/rpc/codec.h"

#include <arpa/inet.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <atomic>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <utility>
#include <vector>

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define TE_RPC_COUNT_ALLOCATIONS 0
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define TE_RPC_COUNT_ALLOCATIONS 0
#endif
#endif

#ifndef TE_RPC_COUNT_ALLOCATIONS
#define TE_RPC_COUNT_ALLOCATIONS 1
#endif

#if TE_RPC_COUNT_ALLOCATIONS
static std::atomic<bool> g_count_allocations{false};
static std::atomic<std::size_t> g_allocation_count{0};

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static void* AllocateForTest(std::size_t size) {
    if (g_count_allocations.load(std::memory_order_relaxed)) {
        g_allocation_count.fetch_add(1, std::memory_order_relaxed);
    }
    void* memory = std::malloc(size == 0 ? 1 : size);
    if (memory == nullptr) {
        throw std::bad_alloc{};
    }
    return memory;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static void FreeForTest(void* memory) noexcept {
    std::free(memory);
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static void* AllocateAlignedForTest(
    std::size_t size,
    std::align_val_t alignment) {
    if (g_count_allocations.load(std::memory_order_relaxed)) {
        g_allocation_count.fetch_add(1, std::memory_order_relaxed);
    }
    const std::size_t alignment_value =
        static_cast<std::size_t>(alignment);
    if (size >
        std::numeric_limits<std::size_t>::max() -
            (alignment_value - 1)) {
        throw std::bad_alloc{};
    }
    const std::size_t allocation_size =
        size == 0 ? alignment_value
                  : (size + alignment_value - 1) /
                        alignment_value * alignment_value;
    void* const memory =
        std::aligned_alloc(alignment_value, allocation_size);
    if (memory == nullptr) {
        throw std::bad_alloc{};
    }
    return memory;
}

void* operator new(std::size_t size) {
    return AllocateForTest(size);
}

void* operator new[](std::size_t size) {
    return AllocateForTest(size);
}

void* operator new(
    std::size_t size,
    std::align_val_t alignment) {
    return AllocateAlignedForTest(size, alignment);
}

void* operator new[](
    std::size_t size,
    std::align_val_t alignment) {
    return AllocateAlignedForTest(size, alignment);
}

void operator delete(void* memory) noexcept {
    FreeForTest(memory);
}

void operator delete(void* memory, std::size_t) noexcept {
    FreeForTest(memory);
}

void operator delete[](void* memory) noexcept {
    FreeForTest(memory);
}

void operator delete[](void* memory, std::size_t) noexcept {
    FreeForTest(memory);
}

void operator delete(
    void* memory,
    std::align_val_t) noexcept {
    FreeForTest(memory);
}

void operator delete[](
    void* memory,
    std::align_val_t) noexcept {
    FreeForTest(memory);
}

void operator delete(
    void* memory,
    std::size_t,
    std::align_val_t) noexcept {
    FreeForTest(memory);
}

void operator delete[](
    void* memory,
    std::size_t,
    std::align_val_t) noexcept {
    FreeForTest(memory);
}
#endif

namespace {

#if TE_RPC_COUNT_ALLOCATIONS
class ScopedAllocationCounting {
 public:
    ScopedAllocationCounting() noexcept {
        g_allocation_count.store(0, std::memory_order_relaxed);
        g_count_allocations.store(true, std::memory_order_release);
    }

    ~ScopedAllocationCounting() {
        g_count_allocations.store(false, std::memory_order_release);
    }
};
#endif

bool Check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "codec_test failed: %s\n", message);
        return false;
    }
    return true;
}

te::rpc::RpcFrameHeader MakeHeader(
    std::uint8_t flags,
    std::uint16_t status = 0,
    std::uint64_t request_id = 0x0102030405060708ULL) {
    return te::rpc::RpcFrameHeader{
        te::rpc::kProtocolMagic,
        te::rpc::kProtocolVersion,
        flags,
        status,
        0,
        request_id,
        0x11223344U,
        0xA5A5A5A5U,
    };
}

std::string MakeWire(
    const te::rpc::RpcCodec& codec,
    const te::rpc::RpcFrameHeader& header,
    std::string_view payload) {
    te::net::Buffer out;
    Check(codec.Encode(header, payload, &out), "test frame encode");
    return std::string(out.ToStringView());
}

template <typename Mutate>
bool CheckMalformedFrame(
    const te::rpc::RpcCodec& codec,
    std::string wire,
    Mutate mutate,
    te::rpc::DecodeStatus expected,
    const char* message) {
    mutate(wire);
    te::net::Buffer input;
    input.Append(wire);

    int frame_count = 0;
    int error_count = 0;
    te::rpc::DecodeStatus callback_status =
        te::rpc::DecodeStatus::kOk;
    const te::rpc::DecodeStatus result = codec.Decode(
        &input,
        [&frame_count](const te::rpc::RpcFrameHeader&,
                       std::string_view) { ++frame_count; },
        [&](te::rpc::DecodeStatus status) {
            ++error_count;
            callback_status = status;
        });
    return Check(
               result == expected &&
                   callback_status == expected &&
                   error_count == 1 && frame_count == 0 &&
                   te::rpc::ShouldForceClose(result),
               message) &&
           Check(te::rpc::ToRpcStatus(result) ==
                     (expected == te::rpc::DecodeStatus::kCrcMismatch
                          ? te::rpc::RpcStatus::kCrcMismatch
                          : te::rpc::RpcStatus::kProtocolError),
                 "decode status mapping");
}

bool TestCrc32c() {
    constexpr char kCheck[] = "123456789";
    const auto* const bytes =
        reinterpret_cast<const std::uint8_t*>(kCheck);
    if (!Check(te::rpc::ComputeCrc32c(bytes, 9) == 0xE3069283U,
               "CRC32C standard check vector") ||
        !Check(te::rpc::ComputeCrc32c(nullptr, 0) == 0,
               "CRC32C empty input")) {
        return false;
    }

    const std::uint32_t prefix = te::rpc::ComputeCrc32c(bytes, 4);
    const std::uint32_t chained =
        te::rpc::ComputeCrc32c(bytes + 4, 5, prefix);
    if (!Check(chained == 0xE3069283U, "CRC32C incremental chaining") ||
        !Check(te::rpc::ComputeCrc32c(bytes, 0, prefix) == prefix,
               "CRC32C empty incremental input")) {
        return false;
    }

    const auto header = MakeHeader(0);
    std::array<std::uint8_t, te::rpc::kFrameHeaderSize> wire{};
    te::rpc::EncodeFrameHeader(header, wire);
    std::array<std::uint8_t, te::rpc::kFrameHeaderSize> zeroed = wire;
    std::fill(zeroed.begin() + 20, zeroed.end(), 0U);
    std::uint32_t expected =
        te::rpc::ComputeCrc32c(zeroed.data(), zeroed.size());
    constexpr std::string_view payload = "framed payload";
    expected = te::rpc::ComputeCrc32c(
        reinterpret_cast<const std::uint8_t*>(payload.data()),
        payload.size(),
        expected);
    return Check(
        te::rpc::ComputeFrameCrc32c(
            std::span<const std::uint8_t, te::rpc::kFrameHeaderSize>{
                wire},
            payload) == expected,
        "CRC32C frame coverage");
}

bool TestEncodeDecodeRoundTrip() {
    constexpr std::string_view payload = "round-trip payload";
    const te::rpc::RpcCodec codec;
    te::rpc::RpcFrameHeader header = MakeHeader(
        te::rpc::kFlagHasCrc32c);
    te::net::Buffer encoded;
    if (!Check(codec.Encode(header, payload, &encoded),
               "CRC frame encode") ||
        !Check(encoded.ReadableBytes() ==
                   4 + te::rpc::kFrameHeaderSize + payload.size(),
               "encoded frame size")) {
        return false;
    }

    const auto* const prefix =
        reinterpret_cast<const std::uint8_t*>(encoded.Peek());
    const auto expected_length = static_cast<std::uint32_t>(
        te::rpc::kFrameHeaderSize + payload.size());
    if (!Check(prefix[0] == (expected_length >> 24U) &&
                   prefix[1] == (expected_length >> 16U) &&
                   prefix[2] == (expected_length >> 8U) &&
                   prefix[3] == expected_length,
               "big-endian frame length")) {
        return false;
    }

    std::vector<te::rpc::RpcFrameHeader> headers;
    std::vector<std::string> payloads;
    const te::rpc::DecodeStatus result = codec.Decode(
        &encoded,
        [&](const te::rpc::RpcFrameHeader& decoded,
            std::string_view decoded_payload) {
            headers.push_back(decoded);
            payloads.emplace_back(decoded_payload);
        });
    if (!Check(result == te::rpc::DecodeStatus::kNeedMoreData,
               "decode drains to need-more") ||
        !Check(headers.size() == 1 && payloads.size() == 1,
               "CRC frame decoded count") ||
        !Check(encoded.ReadableBytes() == 0,
               "decoded frame retrieved")) {
        return false;
    }

    const auto& decoded = headers.front();
    if (!Check(decoded.magic == header.magic &&
                   decoded.version == header.version &&
                   decoded.flags == header.flags &&
                   decoded.status == header.status &&
                   decoded.reserved == header.reserved &&
                   decoded.req_id == header.req_id &&
                   decoded.method_id == header.method_id,
               "round-trip header fields") ||
        !Check(decoded.crc32c != header.crc32c,
               "encode replaces CRC field") ||
        !Check(payloads.front() == payload,
               "round-trip payload")) {
        return false;
    }

    te::rpc::RpcFrameHeader no_crc = MakeHeader(0);
    const std::string_view null_payload{nullptr, 0};
    te::net::Buffer null_payload_output;
    te::net::Buffer no_crc_encoded;
    if (!Check(codec.Encode(no_crc, "", &no_crc_encoded),
               "empty frame without CRC encode")) {
        return false;
    }
    headers.clear();
    payloads.clear();
    const te::rpc::DecodeStatus empty_result = codec.Decode(
        &no_crc_encoded,
        [&](const te::rpc::RpcFrameHeader& decoded,
            std::string_view decoded_payload) {
            headers.push_back(decoded);
            payloads.emplace_back(decoded_payload);
        });
    return Check(
               empty_result == te::rpc::DecodeStatus::kNeedMoreData &&
                   headers.size() == 1 && payloads.size() == 1 &&
                   payloads.front().empty() &&
                   headers.front().crc32c == 0,
               "empty non-CRC frame round trip") &&
           Check(codec.Encode(no_crc, payload, nullptr) == false,
                 "encode rejects null output") &&
           Check(codec.Encode(
                     no_crc,
                     null_payload,
                     &null_payload_output),
                 "encode accepts null empty string_view");
}

bool TestLargePayloadAndConfiguration() {
    constexpr std::size_t kPayloadSize = 256U * 1024U;
    std::string payload(kPayloadSize, '\0');
    for (std::size_t index = 0; index < payload.size(); ++index) {
        payload[index] = static_cast<char>(index & 0xFFU);
    }

    const te::rpc::RpcCodec codec(kPayloadSize +
                                  te::rpc::kFrameHeaderSize);
    te::net::Buffer encoded;
    const auto header = MakeHeader(te::rpc::kFlagHasCrc32c);
    if (!Check(codec.Encode(header, payload, &encoded),
               "large payload encode")) {
        return false;
    }

    std::string decoded_payload;
    std::size_t decoded_count = 0;
    const te::rpc::DecodeStatus result = codec.Decode(
        &encoded,
        [&](const te::rpc::RpcFrameHeader&,
            std::string_view frame_payload) {
            ++decoded_count;
            decoded_payload.assign(frame_payload);
        });
    if (!Check(result == te::rpc::DecodeStatus::kNeedMoreData &&
                   decoded_count == 1 &&
                   decoded_payload == payload,
               "large payload round trip")) {
        return false;
    }

    const te::rpc::RpcCodec tiny(
        te::rpc::kFrameHeaderSize + 2);
    te::net::Buffer tiny_output;
    if (!Check(!tiny.Encode(MakeHeader(0), "123", &tiny_output),
               "configured frame limit") ||
        !Check(tiny.Encode(MakeHeader(0), "12", &tiny_output),
               "configured frame limit boundary")) {
        return false;
    }

    bool rejected_small_limit = false;
    try {
        const te::rpc::RpcCodec invalid(
            te::rpc::kFrameHeaderSize - 1);
        static_cast<void>(invalid);
    } catch (const std::invalid_argument&) {
        rejected_small_limit = true;
    }
    if (!Check(rejected_small_limit,
               "reject frame limit below header size")) {
        return false;
    }

    const std::array<std::size_t, 2> invalid_upper_limits{
        te::rpc::kMaxFrameSize + 1,
        static_cast<std::size_t>(
            std::numeric_limits<std::int32_t>::max()) +
            1,
    };
    bool rejected_upper_limit = true;
    for (const std::size_t limit : invalid_upper_limits) {
        try {
            const te::rpc::RpcCodec invalid(limit);
            static_cast<void>(invalid);
            rejected_upper_limit = false;
        } catch (const std::invalid_argument&) {
        }
        if (!Check(rejected_upper_limit,
                   "reject frame limit above supported maximum")) {
            return false;
        }
        rejected_upper_limit = true;
    }
    return true;
}

bool TestStickyPackets() {
    const te::rpc::RpcCodec codec;
    te::net::Buffer encoded;
    const std::array<std::string_view, 3> payloads{
        "first", "", "third payload"};
    for (std::size_t index = 0; index < payloads.size(); ++index) {
        if (!Check(codec.Encode(
                       MakeHeader(
                                  static_cast<std::uint8_t>(
                                      te::rpc::kFlagIsResponse |
                                      (index % 2 == 0
                                           ? 0
                                           : te::rpc::kFlagHasCrc32c)),
                                  static_cast<std::uint16_t>(index + 1),
                                  index + 10),
                       payloads[index],
                       &encoded),
                   "sticky frame encode")) {
            return false;
        }
    }

    std::vector<std::uint64_t> request_ids;
    std::vector<std::string> decoded_payloads;
    const te::rpc::DecodeStatus result = codec.Decode(
        &encoded,
        [&](const te::rpc::RpcFrameHeader& header,
            std::string_view payload) {
            request_ids.push_back(header.req_id);
            decoded_payloads.emplace_back(payload);
        });
    if (!Check(result == te::rpc::DecodeStatus::kNeedMoreData &&
                   encoded.ReadableBytes() == 0,
               "sticky decode completion") ||
        !Check(request_ids == std::vector<std::uint64_t>{10, 11, 12},
               "sticky request order") ||
        !Check(decoded_payloads.size() == payloads.size(),
               "sticky payload count")) {
        return false;
    }
    for (std::size_t index = 0; index < payloads.size(); ++index) {
        if (!Check(decoded_payloads[index] == payloads[index],
                   "sticky payload order")) {
            return false;
        }
    }
    return true;
}

bool TestFrameConsumedWhenCallbackThrows() {
    const te::rpc::RpcCodec codec;
    const std::string first =
        MakeWire(codec, MakeHeader(0, 0, 7), "first");
    const std::string second =
        MakeWire(codec, MakeHeader(0, 0, 8), "second");
    te::net::Buffer input;
    input.Append(first);
    input.Append(second);

    std::vector<std::uint64_t> delivered_ids;
    bool caught_exception = false;
    try {
        codec.Decode(
            &input,
            [&](const te::rpc::RpcFrameHeader& header,
                std::string_view) {
                delivered_ids.push_back(header.req_id);
                throw std::runtime_error("callback failure");
            });
    } catch (const std::runtime_error&) {
        caught_exception = true;
    }

    if (!Check(caught_exception, "callback exception propagates") ||
        !Check(input.ReadableBytes() == second.size(),
               "throwing callback consumes dispatched frame")) {
        return false;
    }

    const te::rpc::DecodeStatus result = codec.Decode(
        &input,
        [&](const te::rpc::RpcFrameHeader& header,
            std::string_view) {
            delivered_ids.push_back(header.req_id);
        });
    return Check(
               result == te::rpc::DecodeStatus::kNeedMoreData &&
                   input.ReadableBytes() == 0,
               "next sticky frame decodes after thrown exception") &&
           Check(
               delivered_ids == std::vector<std::uint64_t>{7, 8},
               "sticky frames delivered once after callback exception");
}

bool TestStickyMalformedFrameStopsDecode() {
    const te::rpc::RpcCodec codec;
    const std::string first =
        MakeWire(codec, MakeHeader(0, 0, 31), "valid");
    std::string malformed =
        MakeWire(codec, MakeHeader(0, 0, 32), "bad magic");
    malformed[4] ^= 0x01;
    const std::string third =
        MakeWire(codec, MakeHeader(0, 0, 33), "not decoded");

    te::net::Buffer input;
    input.Append(first);
    input.Append(malformed);
    input.Append(third);

    std::size_t delivered_count = 0;
    std::size_t error_count = 0;
    te::rpc::DecodeStatus error_status =
        te::rpc::DecodeStatus::kOk;
    const te::rpc::DecodeStatus result = codec.Decode(
        &input,
        [&](const te::rpc::RpcFrameHeader&,
            std::string_view) {
            ++delivered_count;
        },
        [&](te::rpc::DecodeStatus status) {
            ++error_count;
            error_status = status;
        });
    return Check(
               result == te::rpc::DecodeStatus::kBadMagic &&
                   error_status == result && error_count == 1 &&
                   delivered_count == 1,
               "sticky malformed frame reports error after first frame") &&
           Check(
               input.ReadableBytes() ==
                   malformed.size() + third.size(),
               "sticky malformed frame stops decode loop");
}

bool TestFragmentedInput() {
    constexpr std::string_view payload = "fragmented payload";
    const te::rpc::RpcCodec codec;
    const auto header = MakeHeader(te::rpc::kFlagHasCrc32c);
    const std::string wire = MakeWire(codec, header, payload);

    te::net::Buffer fragmented;
    std::string delivered;
    std::size_t callback_count = 0;
    for (std::size_t index = 0; index < wire.size(); ++index) {
        fragmented.Append(&wire[index], 1);
        const te::rpc::DecodeStatus result = codec.Decode(
            &fragmented,
            [&](const te::rpc::RpcFrameHeader&,
                std::string_view decoded_payload) {
                ++callback_count;
                delivered.assign(decoded_payload);
            });
        const bool final_byte = index + 1 == wire.size();
        if (!Check(result == te::rpc::DecodeStatus::kNeedMoreData,
                   "fragmented decode status") ||
            !Check(callback_count == (final_byte ? 1U : 0U),
                   "fragmented callback timing")) {
            return false;
        }
    }
    return Check(delivered == payload,
                 "fragmented payload content") &&
           Check(fragmented.ReadableBytes() == 0,
                 "fragmented frame retrieved");
}

bool TestInvalidLengths() {
    const te::rpc::RpcCodec codec;
    const std::array<std::int32_t, 6> lengths{
        0,
        std::numeric_limits<std::int32_t>::min(),
        std::numeric_limits<std::int32_t>::max(),
        -1,
        static_cast<std::int32_t>(te::rpc::kFrameHeaderSize - 1),
        static_cast<std::int32_t>(te::rpc::kMaxFrameSize + 1),
    };
    for (const std::int32_t length : lengths) {
        te::net::Buffer input;
        input.AppendInt32(length);
        int error_count = 0;
        te::rpc::DecodeStatus error_status =
            te::rpc::DecodeStatus::kOk;
        const te::rpc::DecodeStatus result = codec.Decode(
            &input,
            [](const te::rpc::RpcFrameHeader&, std::string_view) {},
            [&](te::rpc::DecodeStatus status) {
                ++error_count;
                error_status = status;
            });
        if (!Check(result == te::rpc::DecodeStatus::kInvalidLength &&
                       error_status == result && error_count == 1,
                   "invalid frame length status") ||
            !Check(te::rpc::ShouldForceClose(result),
                   "invalid length forces close") ||
            !Check(input.ReadableBytes() ==
                       te::rpc::kFrameLengthPrefixSize,
                   "invalid length is not consumed")) {
            return false;
        }
    }
    return true;
}

bool TestNullDecodeBuffer() {
    const te::rpc::RpcCodec codec;
    std::size_t error_count = 0;
    te::rpc::DecodeStatus error_status =
        te::rpc::DecodeStatus::kOk;
    const te::rpc::DecodeStatus result = codec.Decode(
        nullptr,
        [](const te::rpc::RpcFrameHeader&, std::string_view) {},
        [&](te::rpc::DecodeStatus status) {
            ++error_count;
            error_status = status;
        });
    return Check(
               result == te::rpc::DecodeStatus::kInvalidLength &&
                   error_status == result && error_count == 1,
               "null decode buffer reports invalid length");
}

bool TestHeaderValidation() {
    const te::rpc::RpcCodec codec;
    const std::string valid = MakeWire(codec, MakeHeader(0), "x");

    if (!CheckMalformedFrame(
            codec,
            valid,
            [](std::string& wire) { wire[4] ^= 0x01; },
            te::rpc::DecodeStatus::kBadMagic,
            "bad magic") ||
        !CheckMalformedFrame(
            codec,
            valid,
            [](std::string& wire) { wire[6] = 2; },
            te::rpc::DecodeStatus::kUnsupportedVersion,
            "unsupported version") ||
        !CheckMalformedFrame(
            codec,
            valid,
            [](std::string& wire) { wire[7] |= 0x80; },
            te::rpc::DecodeStatus::kUnknownFlags,
            "unknown flags") ||
        !CheckMalformedFrame(
            codec,
            valid,
            [](std::string& wire) { wire[11] = 1; },
            te::rpc::DecodeStatus::kNonZeroReserved,
            "non-zero reserved") ||
        !CheckMalformedFrame(
            codec,
            valid,
            [](std::string& wire) { wire[9] = 1; },
            te::rpc::DecodeStatus::kInvalidRequestStatus,
            "non-zero request status")) {
        return false;
    }

    for (const auto status : {
             te::rpc::DecodeStatus::kInvalidLength,
             te::rpc::DecodeStatus::kBadMagic,
             te::rpc::DecodeStatus::kUnsupportedVersion,
             te::rpc::DecodeStatus::kUnknownFlags,
             te::rpc::DecodeStatus::kNonZeroReserved,
             te::rpc::DecodeStatus::kInvalidRequestStatus,
             te::rpc::DecodeStatus::kCrcMismatch}) {
        if (!Check(te::rpc::ShouldForceClose(status),
                   "error status forces close") ||
            !Check(!te::rpc::ShouldForceClose(
                       te::rpc::DecodeStatus::kNeedMoreData),
                   "partial frame does not force close")) {
            return false;
        }
    }
    return Check(te::rpc::ToRpcStatus(te::rpc::DecodeStatus::kOk) ==
                     te::rpc::RpcStatus::kOk &&
                     te::rpc::ToRpcStatus(
                         te::rpc::DecodeStatus::kNeedMoreData) ==
                         te::rpc::RpcStatus::kOk &&
                     te::rpc::ToRpcStatus(
                         te::rpc::DecodeStatus::kCrcMismatch) ==
                         te::rpc::RpcStatus::kCrcMismatch,
                 "successful and CRC decode status mapping");
}

bool TestCrcMismatch() {
    constexpr std::string_view payload = "CRC-protected payload";
    const te::rpc::RpcCodec codec;
    const std::string wire = MakeWire(
        codec,
        MakeHeader(te::rpc::kFlagHasCrc32c),
        payload);
    const std::size_t payload_offset =
        te::rpc::kFrameLengthPrefixSize + te::rpc::kFrameHeaderSize;

    return CheckMalformedFrame(
               codec,
               wire,
               [](std::string& frame) { frame[12] ^= 0x01; },
               te::rpc::DecodeStatus::kCrcMismatch,
               "header bit flip CRC mismatch") &&
           CheckMalformedFrame(
               codec,
               wire,
               [payload_offset](std::string& frame) {
                   frame[payload_offset] ^= 0x01;
               },
               te::rpc::DecodeStatus::kCrcMismatch,
               "payload bit flip CRC mismatch") &&
           CheckMalformedFrame(
               codec,
               wire,
               [](std::string& frame) {
                   frame[7] ^= te::rpc::kFlagCompressed;
               },
               te::rpc::DecodeStatus::kCrcMismatch,
               "flags bit flip CRC mismatch");
}

bool TestZeroAllocationDecode() {
#if TE_RPC_COUNT_ALLOCATIONS
    const te::rpc::RpcCodec codec;
    te::net::Buffer encoded;
    Check(codec.Encode(
              MakeHeader(te::rpc::kFlagHasCrc32c, 0, 1),
              "allocation frame one",
              &encoded),
          "allocation frame one encode");
    Check(codec.Encode(
              MakeHeader(0, 0, 2),
              "allocation frame two",
              &encoded),
          "allocation frame two encode");
    Check(codec.Encode(
              MakeHeader(te::rpc::kFlagHasCrc32c, 0, 3),
              "",
              &encoded),
          "allocation frame three encode");

    std::array<std::uint64_t, 3> request_ids{};
    std::array<std::size_t, 3> payload_sizes{};
    std::size_t frame_count = 0;
    te::rpc::DecodeStatus result;
    {
        const ScopedAllocationCounting allocation_counter;
        result = codec.Decode(
            &encoded,
            [&](const te::rpc::RpcFrameHeader& header,
                std::string_view payload) {
                if (frame_count < request_ids.size()) {
                    request_ids[frame_count] = header.req_id;
                    payload_sizes[frame_count] = payload.size();
                }
                ++frame_count;
            });
    }

    return Check(
               result == te::rpc::DecodeStatus::kNeedMoreData &&
                   frame_count == request_ids.size() &&
                   request_ids[0] == 1 && request_ids[1] == 2 &&
                   request_ids[2] == 3 &&
                   payload_sizes[0] ==
                       std::strlen("allocation frame one") &&
                   payload_sizes[1] ==
                       std::strlen("allocation frame two") &&
                   payload_sizes[2] == 0,
               "zero allocation decode content") &&
           Check(g_allocation_count.load(std::memory_order_relaxed) == 0,
                 "decode hot path allocates zero memory");
#else
    return true;
#endif
}

int ConnectToLoopback(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }

    timeval timeout{};
    timeout.tv_sec = 3;
    if (::setsockopt(
            fd,
            SOL_SOCKET,
            SO_RCVTIMEO,
            &timeout,
            sizeof(timeout)) != 0 ||
        ::setsockopt(
            fd,
            SOL_SOCKET,
            SO_SNDTIMEO,
            &timeout,
            sizeof(timeout)) != 0) {
        ::close(fd);
        return -1;
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    if (::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr) != 1 ||
        ::connect(
            fd,
            reinterpret_cast<const sockaddr*>(&address),
            sizeof(address)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

bool SendAndObserveDisconnect(
    std::uint16_t port,
    std::string_view bytes) {
    const int fd = ConnectToLoopback(port);
    if (!Check(fd >= 0, "loopback connect")) {
        return false;
    }

    std::size_t sent = 0;
    while (sent < bytes.size()) {
        const ssize_t result = ::send(
            fd,
            bytes.data() + sent,
            bytes.size() - sent,
            MSG_NOSIGNAL);
        if (result > 0) {
            sent += static_cast<std::size_t>(result);
            continue;
        }
        if (result < 0 && errno == EINTR) {
            continue;
        }
        ::close(fd);
        return Check(false, "malformed frame send");
    }

    char byte = 0;
    ssize_t received = 0;
    do {
        received = ::recv(fd, &byte, 1, 0);
    } while (received < 0 && errno == EINTR);
    const int receive_error = errno;
    ::close(fd);
    return Check(
        received == 0 ||
            (received < 0 && receive_error == ECONNRESET),
        "peer observes immediate disconnect");
}

bool TestOnMessageStopsAfterConnectionClose() {
    const te::rpc::RpcCodec codec;
    const std::string first =
        MakeWire(codec, MakeHeader(0, 0, 41), "first");
    const std::string second =
        MakeWire(codec, MakeHeader(0, 0, 42), "second");
    te::net::Buffer batch;
    batch.Append(first);
    batch.Append(second);

    int sockets[2]{-1, -1};
    if (!Check(
            ::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0,
            "connection close test socketpair")) {
        return false;
    }

    te::net::EventLoopThread loop_thread(
        nullptr,
        "RpcCodecStickyCloseLoop");
    te::net::EventLoop* const loop = loop_thread.StartLoop();
    if (!Check(loop != nullptr, "connection close test loop start")) {
        ::close(sockets[0]);
        ::close(sockets[1]);
        return false;
    }

    te::net::TcpConnectionPtr connection;
    te::net::CountDownLatch established(1);
    te::net::CountDownLatch cleaned_up(1);
    loop->RunInLoop([&]() {
        connection = std::make_shared<te::net::TcpConnection>(
            loop,
            "RpcCodecStickyCloseConnection",
            sockets[0],
            te::net::InetAddress{},
            te::net::InetAddress{});
        sockets[0] = -1;
        connection->SetCloseCallback(
            [loop, &cleaned_up](
                const te::net::TcpConnectionPtr& closed) {
                loop->QueueInLoop(
                    [closed, &cleaned_up]() {
                        closed->ConnectDestroyed();
                        cleaned_up.CountDown();
                    });
            });
        connection->ConnectEstablished();
        established.CountDown();
    });
    established.Wait();

    std::size_t delivered_count = 0;
    const te::rpc::DecodeStatus result = codec.OnMessage(
        connection,
        &batch,
        [&](const te::rpc::RpcFrameHeader&,
            std::string_view) {
            ++delivered_count;
            connection->ForceClose();
        });
    cleaned_up.Wait();

    const bool success =
        Check(
            result == te::rpc::DecodeStatus::kNeedMoreData &&
                delivered_count == 1,
            "sticky decode stops after callback closes connection") &&
        Check(
            batch.ReadableBytes() == second.size(),
            "frame after disconnected callback remains undecoded");

    connection.reset();
    ::close(sockets[1]);
    if (sockets[0] >= 0) {
        ::close(sockets[0]);
    }
    return success;
}

bool TestForceCloseOnProtocolError() {
    const te::rpc::RpcCodec codec;
    te::net::EventLoopThread server_thread(
        nullptr,
        "RpcCodecForceCloseServer");
    te::net::EventLoop* const server_loop = server_thread.StartLoop();
    if (!Check(server_loop != nullptr, "server loop start")) {
        return false;
    }

    std::unique_ptr<te::net::TcpServer> server;
    bool server_started = false;
    std::array<te::rpc::DecodeStatus, 2> decode_results{};
    std::size_t decode_count = 0;
    te::net::CountDownLatch started(1);
    server_loop->RunInLoop([&]() {
        server = std::make_unique<te::net::TcpServer>(
            server_loop,
            te::net::InetAddress(0, true, false),
            "RpcCodecForceCloseServer");
        server->SetMessageCallback(
            [&codec, &decode_results, &decode_count](
                const te::net::TcpConnectionPtr& connection,
                te::net::Buffer* buffer,
                te::net::Timestamp) {
                const te::rpc::DecodeStatus status = codec.OnMessage(
                    connection,
                    buffer,
                    [](const te::rpc::RpcFrameHeader&,
                       std::string_view) {});
                if (decode_count < decode_results.size()) {
                    decode_results[decode_count] = status;
                }
                ++decode_count;
            });
        server_started = server->Start();
        started.CountDown();
    });
    started.Wait();

    const std::uint16_t port =
        server_started ? server->LocalAddress().Port() : 0;
    bool success = Check(server_started && port > 0,
                         "force-close server start");

    if (success) {
        te::net::Buffer oversized;
        oversized.AppendInt32(
            static_cast<std::int32_t>(te::rpc::kMaxFrameSize + 1));
        success =
            SendAndObserveDisconnect(
                port, oversized.ToStringView()) &&
            success;
    }

    if (success) {
        std::string bad_magic = MakeWire(
            codec, MakeHeader(0), "bad magic");
        bad_magic[4] ^= 0x01;
        success =
            SendAndObserveDisconnect(port, bad_magic) && success;
    }

    if (server) {
        te::net::CountDownLatch stopped(1);
        server_loop->RunInLoop([&]() {
            server.reset();
            stopped.CountDown();
        });
        stopped.Wait();
    }

    if (success) {
        success = Check(
            decode_count == decode_results.size() &&
                decode_results[0] ==
                    te::rpc::DecodeStatus::kInvalidLength &&
                decode_results[1] ==
                    te::rpc::DecodeStatus::kBadMagic,
            "OnMessage returns protocol error statuses");
    }
    return success;
}

}  // namespace

int main() {
    static_assert(
        te::rpc::kMaxFrameSize ==
        te::rpc::kMaxPayloadSize + te::rpc::kFrameHeaderSize);
    bool success = true;
    if (!TestCrc32c()) {
        success = false;
    }
    if (!TestEncodeDecodeRoundTrip()) {
        success = false;
    }
    if (!TestLargePayloadAndConfiguration()) {
        success = false;
    }
    if (!TestStickyPackets()) {
        success = false;
    }
    if (!TestFrameConsumedWhenCallbackThrows()) {
        success = false;
    }
    if (!TestStickyMalformedFrameStopsDecode()) {
        success = false;
    }
    if (!TestFragmentedInput()) {
        success = false;
    }
    if (!TestInvalidLengths()) {
        success = false;
    }
    if (!TestNullDecodeBuffer()) {
        success = false;
    }
    if (!TestHeaderValidation()) {
        success = false;
    }
    if (!TestCrcMismatch()) {
        success = false;
    }
    if (!TestZeroAllocationDecode()) {
        success = false;
    }
    if (!TestOnMessageStopsAfterConnectionClose()) {
        success = false;
    }
    if (!TestForceCloseOnProtocolError()) {
        success = false;
    }
    return success ? 0 : 1;
}
