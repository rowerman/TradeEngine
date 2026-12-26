#include "te/rpc/retry_policy.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace te::rpc {

namespace {

constexpr std::uint64_t kJitterSeed = 0x9e3779b97f4a7c15ULL;
std::atomic<std::uint64_t> jitter_sequence{kJitterSeed};

std::uint64_t SplitMix64(std::uint64_t value) noexcept {
    value += 0x9e3779b97f4a7c15ULL;
    value = (value ^ (value >> 30U)) * 0xbf58476d1ce4e5b9ULL;
    value = (value ^ (value >> 27U)) * 0x94d049bb133111ebULL;
    return value ^ (value >> 31U);
}

}  // namespace

bool IsRetryableStatus(RpcStatus status) noexcept {
    switch (status) {
        case RpcStatus::kTimeout:
        case RpcStatus::kConnectionClosed:
        case RpcStatus::kOverloaded:
        case RpcStatus::kInternalError:
            return true;
        case RpcStatus::kOk:
        case RpcStatus::kBadRequest:
        case RpcStatus::kMethodNotFound:
        case RpcStatus::kCancelled:
        case RpcStatus::kCircuitOpen:
        case RpcStatus::kLoopStopped:
        case RpcStatus::kCrcMismatch:
        case RpcStatus::kProtocolError:
            return false;
    }
    return false;
}

RetryPolicy::RetryPolicy(RetryPolicyOptions options)
    : options_(std::move(options)) {
    if (!std::isfinite(options_.backoff_multiplier) ||
        options_.backoff_multiplier <= 0.0) {
        throw std::invalid_argument(
            "RetryPolicy backoff_multiplier must be positive and finite");
    }
    if (!std::isfinite(options_.jitter) ||
        options_.jitter < 0.0 || options_.jitter > 1.0) {
        throw std::invalid_argument(
            "RetryPolicy jitter must be between zero and one");
    }

    max_backoff_ = std::max(
        options_.max_backoff,
        std::chrono::milliseconds::zero());
    initial_backoff_ = std::clamp(
        options_.initial_backoff,
        std::chrono::milliseconds::zero(),
        max_backoff_);
    options_.max_backoff = max_backoff_;
    options_.initial_backoff = initial_backoff_;
}

bool RetryPolicy::IsRetryable(RpcStatus status) const {
    if (options_.retryable_status) {
        return options_.retryable_status(status);
    }
    return IsRetryableStatus(status);
}

std::chrono::milliseconds RetryPolicy::BackoffForAttempt(
    std::uint32_t retry_attempt) const noexcept {
    if (initial_backoff_ == std::chrono::milliseconds::zero() ||
        max_backoff_ == std::chrono::milliseconds::zero()) {
        return std::chrono::milliseconds::zero();
    }

    const long double maximum =
        static_cast<long double>(max_backoff_.count());
    const long double initial =
        static_cast<long double>(initial_backoff_.count());
    const long double multiplier =
        static_cast<long double>(options_.backoff_multiplier);
    long double delay =
        initial *
        std::pow(multiplier, static_cast<long double>(retry_attempt));
    if (!std::isfinite(delay) || delay >= maximum) {
        delay = maximum;
    }

    if (options_.jitter > 0.0) {
        const auto sequence =
            jitter_sequence.fetch_add(1, std::memory_order_relaxed);
        const auto random =
            SplitMix64(sequence ^ static_cast<std::uint64_t>(retry_attempt));
        const auto unit =
            static_cast<long double>(random >> 11U) /
            static_cast<long double>((std::uint64_t{1} << 53U) - 1U);
        delay *= 1.0L + options_.jitter * (unit * 2.0L - 1.0L);
        delay = std::clamp(delay, 0.0L, maximum);
    }

    if (delay >= maximum) {
        return max_backoff_;
    }
    return std::chrono::milliseconds{
        static_cast<std::chrono::milliseconds::rep>(delay)};
}

}  // namespace te::rpc
