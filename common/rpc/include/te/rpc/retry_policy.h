#pragma once

#include "te/coro/cancellation.h"
#include "te/coro/task.h"
#include "te/rpc/event_loop_executor.h"
#include "te/rpc/rpc_channel.h"

#include <chrono>
#include <concepts>
#include <cstdint>
#include <functional>

namespace te::rpc {

struct RetryPolicyOptions {
    std::chrono::milliseconds initial_backoff{10};
    std::chrono::milliseconds max_backoff{500};
    double backoff_multiplier{2.0};

    // Fractional jitter in [0, 1]. Each delay varies by +/- jitter around its
    // exponential value. Zero disables jitter and produces deterministic
    // delays.
    double jitter{0.0};

    // An empty predicate selects IsRetryableStatus().
    std::function<bool(RpcStatus)> retryable_status{};
};

[[nodiscard]] bool IsRetryableStatus(RpcStatus status) noexcept;

class RetryPolicy final {
public:
    explicit RetryPolicy(RetryPolicyOptions options = {});

    [[nodiscard]] const RetryPolicyOptions& Options() const noexcept {
        return options_;
    }

    [[nodiscard]] bool IsRetryable(RpcStatus status) const;

    // retry_attempt is zero-based: zero computes the delay before the first
    // retry, one before the second retry, and so on.
    [[nodiscard]] std::chrono::milliseconds BackoffForAttempt(
        std::uint32_t retry_attempt) const noexcept;

    [[nodiscard]] std::chrono::milliseconds ComputeBackoff(
        std::uint32_t retry_attempt) const noexcept {
        return BackoffForAttempt(retry_attempt);
    }

private:
    RetryPolicyOptions options_;
    std::chrono::milliseconds initial_backoff_;
    std::chrono::milliseconds max_backoff_;
};

namespace detail {

[[nodiscard]] inline std::chrono::steady_clock::time_point SaturatingDeadline(
    std::chrono::steady_clock::time_point now,
    std::chrono::milliseconds timeout) noexcept {
    const auto max_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::time_point::max() - now);
    if (timeout >= max_ms) {
        return std::chrono::steady_clock::time_point::max();
    }
    return now + timeout;
}

[[nodiscard]] inline std::chrono::milliseconds RemainingBudget(
    std::chrono::steady_clock::time_point deadline,
    std::chrono::steady_clock::time_point now) noexcept {
    if (now >= deadline) {
        return std::chrono::milliseconds::zero();
    }
    return std::chrono::ceil<std::chrono::milliseconds>(deadline - now);
}

}  // namespace detail

// Executes one logical RPC with retry policy. AttemptFn receives options for
// exactly one attempt and must issue a fresh RpcChannel::Call or
// RpcClient::Call on every invocation. These calls allocate a new req_id, so a
// late response from an earlier attempt cannot satisfy a later attempt.
//
// AttemptFn must be callable as AttemptFn&(CallOptions) and return
// te::coro::Task<RpcResult>.
//
// executor must outlive the returned lazy Task. Exceptions thrown by AttemptFn
// or a custom retryable_status predicate propagate directly. Cancellation and
// loop-stop errors from AsyncSleep are converted to an RpcResult.
template <typename AttemptFn>
requires std::invocable<AttemptFn&, CallOptions>
[[nodiscard]] te::coro::Task<RpcResult> ExecuteWithRetry(
    EventLoopExecutor& executor,
    RetryPolicy policy,
    CallOptions options,
    AttemptFn attempt) {
    if (options.stop_token.stop_requested()) {
        co_return RpcResult{RpcStatus::kCancelled, {}};
    }
    if (options.timeout <= std::chrono::milliseconds::zero()) {
        co_return RpcResult{RpcStatus::kTimeout, {}};
    }

    const auto deadline = detail::SaturatingDeadline(
        std::chrono::steady_clock::now(), options.timeout);
    std::uint32_t retries_used = 0;

    while (true) {
        if (options.stop_token.stop_requested()) {
            co_return RpcResult{RpcStatus::kCancelled, {}};
        }

        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            co_return RpcResult{RpcStatus::kTimeout, {}};
        }

        const auto remaining =
            detail::RemainingBudget(deadline, now);
        if (remaining <= std::chrono::milliseconds::zero()) {
            co_return RpcResult{RpcStatus::kTimeout, {}};
        }

        CallOptions attempt_options = options;
        attempt_options.timeout = remaining;
        RpcResult result = co_await attempt(attempt_options);

        if (result.status == RpcStatus::kOk ||
            !options.idempotent ||
            retries_used >= options.max_retries ||
            !policy.IsRetryable(result.status)) {
            co_return result;
        }

        if (options.stop_token.stop_requested()) {
            co_return RpcResult{RpcStatus::kCancelled, {}};
        }

        const auto delay =
            policy.BackoffForAttempt(retries_used);
        const auto before_sleep =
            std::chrono::steady_clock::now();
        const auto remaining_before_sleep =
            detail::RemainingBudget(deadline, before_sleep);
        if (remaining_before_sleep <= std::chrono::milliseconds::zero() ||
            delay >= remaining_before_sleep) {
            co_return RpcResult{RpcStatus::kTimeout, {}};
        }

        try {
            co_await AsyncSleep(executor, delay, options.stop_token);
        } catch (const te::coro::OperationCancelled&) {
            co_return RpcResult{RpcStatus::kCancelled, {}};
        } catch (const RpcError& error) {
            if (options.stop_token.stop_requested()) {
                co_return RpcResult{RpcStatus::kCancelled, {}};
            }
            co_return RpcResult{error.status(), {}};
        }

        ++retries_used;
    }
}

}  // namespace te::rpc
