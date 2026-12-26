#pragma once

#include "te/rpc/types.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>

namespace te::rpc {

using CircuitBreakerTimePoint = std::chrono::steady_clock::time_point;
using CircuitBreakerClockFn =
    std::function<CircuitBreakerTimePoint()>;

struct CircuitBreakerOptions {
    // Number of consecutive remote failures that opens the breaker.
    std::size_t failure_threshold{5};
    std::chrono::milliseconds open_duration{30000};

    // An empty function uses std::chrono::steady_clock::now.
    CircuitBreakerClockFn clock{};
};

class CircuitBreaker final {
public:
    enum class State {
        Closed,
        Open,
        HalfOpen,
    };

    struct Permit {
        std::uint64_t epoch{0};
        bool is_probe{false};
    };

    explicit CircuitBreaker(CircuitBreakerOptions options = {});

    // Admits one request with enough identity to reject a stale completion.
    [[nodiscard]] std::optional<Permit> TryAcquire();

    // Convenience wrapper for callers whose request cannot outlive a state
    // transition. Concurrent callers whose requests may outlive open_duration
    // should retain TryAcquire()'s permit and use the Permit-taking Record*
    // overloads so stale completions are ignored.
    [[nodiscard]] bool AllowRequest();

    // Records the terminal status of a request admitted without retaining its
    // permit. A non-semantic, non-kLoopStopped failure in HalfOpen returns the
    // breaker to Open; a successful probe closes it.
    void RecordResult(RpcStatus status);
    void RecordResult(const Permit& permit, RpcStatus status);

    // Direct outcome recording for callers that already classified a response.
    void RecordSuccess();
    void RecordSuccess(const Permit& permit);
    void RecordFailure();
    void RecordFailure(const Permit& permit);

    [[nodiscard]] State CurrentState() const;

    // Restores the initial Closed state and clears failure/probe state.
    void Reset();

private:
    mutable std::mutex mutex_;
    CircuitBreakerOptions options_;
    State state_{State::Closed};
    std::size_t consecutive_failures_{0};
    CircuitBreakerTimePoint opened_at_{};
    bool half_open_probe_in_flight_{false};
    std::uint64_t epoch_{0};

    [[nodiscard]] bool IsCurrent(const Permit& permit) const noexcept;
    void RecordSuccessLocked() noexcept;
    void RecordFailureLocked();
};

}  // namespace te::rpc
