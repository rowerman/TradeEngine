#pragma once

#include <chrono>
#include <cstdint>
#include <stop_token>
#include <string_view>

namespace te::rpc {

// Values are part of the wire protocol.
enum class RpcStatus : std::uint16_t {
    kOk = 0,
    kBadRequest = 1,
    kMethodNotFound = 2,
    kTimeout = 3,
    kCancelled = 4,
    kConnectionClosed = 5,
    kOverloaded = 6,
    kCircuitOpen = 7,
    kLoopStopped = 8,
    kInternalError = 9,
    kCrcMismatch = 10,
    kProtocolError = 11,
};

constexpr std::string_view ToString(RpcStatus status) noexcept {
    switch (status) {
        case RpcStatus::kOk:
            return "Ok";
        case RpcStatus::kBadRequest:
            return "BadRequest";
        case RpcStatus::kMethodNotFound:
            return "MethodNotFound";
        case RpcStatus::kTimeout:
            return "Timeout";
        case RpcStatus::kCancelled:
            return "Cancelled";
        case RpcStatus::kConnectionClosed:
            return "ConnectionClosed";
        case RpcStatus::kOverloaded:
            return "Overloaded";
        case RpcStatus::kCircuitOpen:
            return "CircuitOpen";
        case RpcStatus::kLoopStopped:
            return "LoopStopped";
        case RpcStatus::kInternalError:
            return "InternalError";
        case RpcStatus::kCrcMismatch:
            return "CrcMismatch";
        case RpcStatus::kProtocolError:
            return "ProtocolError";
    }
    return "Unknown";
}

constexpr bool IsClientSemanticError(RpcStatus status) noexcept {
    return status == RpcStatus::kBadRequest ||
           status == RpcStatus::kMethodNotFound ||
           status == RpcStatus::kCancelled;
}

struct CallOptions {
    // max_retries is applied only when idempotent is true.
    std::chrono::milliseconds timeout{5000};
    bool idempotent{false};
    std::uint32_t max_retries{0};
    bool enable_crc32c{true};
    std::stop_token stop_token{};
};

}  // namespace te::rpc
