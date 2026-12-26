#include "te/rpc/circuit_breaker.h"
#include "te/rpc/load_balancer.h"

#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
using te::rpc::CircuitBreaker;
using te::rpc::CircuitBreakerOptions;
using te::rpc::CircuitBreakerTimePoint;
using te::rpc::LeastInflightLoadBalancer;
using te::rpc::RoundRobinLoadBalancer;
using te::rpc::RpcStatus;

bool Check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(
            stderr,
            "circuit_breaker_load_balancer_test failed: %s\n",
            message);
        return false;
    }
    return true;
}

class FakeClock {
public:
    [[nodiscard]] CircuitBreakerTimePoint Now() const noexcept {
        return now_;
    }

    void Advance(std::chrono::milliseconds duration) noexcept {
        now_ += duration;
    }

private:
    CircuitBreakerTimePoint now_{};
};

CircuitBreakerOptions TestOptions(
    FakeClock& clock,
    std::size_t failure_threshold = 1) {
    CircuitBreakerOptions options;
    options.failure_threshold = failure_threshold;
    options.open_duration = std::chrono::milliseconds{10};
    options.clock = [&clock]() {
        return clock.Now();
    };
    return options;
}

bool TestHalfOpenAdmitsExactlyOneConcurrentProbe() {
    FakeClock clock;
    CircuitBreaker breaker(TestOptions(clock));
    breaker.RecordFailure();
    clock.Advance(std::chrono::milliseconds{10});

    constexpr std::size_t kCallerCount = 20;
    std::barrier start{kCallerCount + 1};
    std::array<RpcStatus, kCallerCount> statuses{};
    std::atomic<std::size_t> admitted{0};
    {
        std::vector<std::jthread> callers;
        callers.reserve(kCallerCount);
        for (std::size_t i = 0; i < kCallerCount; ++i) {
            callers.emplace_back([&, i]() {
                start.arrive_and_wait();
                if (breaker.AllowRequest()) {
                    statuses[i] = RpcStatus::kOk;
                    admitted.fetch_add(1, std::memory_order_relaxed);
                } else {
                    statuses[i] = RpcStatus::kCircuitOpen;
                }
            });
        }
        start.arrive_and_wait();
    }

    std::size_t rejected = 0;
    for (const auto status : statuses) {
        if (status == RpcStatus::kCircuitOpen) {
            ++rejected;
        }
    }
    return Check(
               admitted.load(std::memory_order_relaxed) == 1 &&
                   rejected == kCallerCount - 1,
               "HalfOpen did not admit exactly one concurrent probe") &&
           Check(
               breaker.CurrentState() ==
                       CircuitBreaker::State::HalfOpen &&
                   !breaker.AllowRequest(),
               "HalfOpen lost its in-flight probe gate");
}

bool TestSemanticErrorsDoNotTripClosedBreaker() {
    FakeClock clock;
    CircuitBreaker breaker(TestOptions(clock, 3));
    const std::array ignored{
        RpcStatus::kMethodNotFound,
        RpcStatus::kBadRequest,
        RpcStatus::kCancelled,
        RpcStatus::kLoopStopped,
    };

    for (const auto status : ignored) {
        for (std::size_t i = 0; i < 4096; ++i) {
            breaker.RecordResult(status);
        }
        if (!Check(
                breaker.CurrentState() ==
                    CircuitBreaker::State::Closed,
                "non-remote status opened a Closed breaker")) {
            return false;
        }
    }

    breaker.RecordResult(RpcStatus::kTimeout);
    breaker.RecordResult(RpcStatus::kConnectionClosed);
    if (!Check(
            breaker.CurrentState() ==
                CircuitBreaker::State::Closed,
            "remote failures tripped below the threshold")) {
        return false;
    }
    breaker.RecordResult(RpcStatus::kOverloaded);
    return Check(
        breaker.CurrentState() == CircuitBreaker::State::Open,
        "consecutive remote failures did not open the breaker");
}

bool TestClosedSuccessResetsConsecutiveFailures() {
    FakeClock clock;
    CircuitBreaker breaker(TestOptions(clock, 3));
    breaker.RecordFailure();
    breaker.RecordFailure();
    breaker.RecordSuccess();
    breaker.RecordFailure();
    breaker.RecordFailure();
    if (!Check(
            breaker.CurrentState() ==
                CircuitBreaker::State::Closed,
            "Closed success did not reset the failure sequence")) {
        return false;
    }
    breaker.RecordFailure();
    return Check(
        breaker.CurrentState() == CircuitBreaker::State::Open,
        "failures after a success did not open at the threshold");
}

bool TestHalfOpenSuccessClosesBreaker() {
    FakeClock clock;
    CircuitBreaker breaker(TestOptions(clock));
    breaker.RecordFailure();
    clock.Advance(std::chrono::milliseconds{10});

    if (!Check(
            breaker.AllowRequest() &&
                breaker.CurrentState() ==
                    CircuitBreaker::State::HalfOpen &&
                !breaker.AllowRequest(),
            "cooldown did not admit exactly one HalfOpen probe")) {
        return false;
    }

    breaker.RecordResult(RpcStatus::kOk);
    return Check(
        breaker.CurrentState() == CircuitBreaker::State::Closed &&
            breaker.AllowRequest(),
        "successful probe did not close the breaker");
}

bool TestHalfOpenFailureRefreshesCooldown() {
    FakeClock clock;
    CircuitBreaker breaker(TestOptions(clock));
    breaker.RecordFailure();
    clock.Advance(std::chrono::milliseconds{10});
    if (!Check(
            breaker.AllowRequest(),
            "breaker did not enter HalfOpen after the initial cooldown")) {
        return false;
    }

    clock.Advance(std::chrono::milliseconds{7});
    breaker.RecordResult(RpcStatus::kTimeout);
    if (!Check(
            breaker.CurrentState() ==
                CircuitBreaker::State::Open,
            "failed probe did not reopen the breaker")) {
        return false;
    }

    clock.Advance(std::chrono::milliseconds{9});
    if (!Check(
            !breaker.AllowRequest(),
            "failed probe did not restart the full cooldown")) {
        return false;
    }
    clock.Advance(std::chrono::milliseconds{1});
    return Check(
        breaker.AllowRequest() &&
            breaker.CurrentState() ==
                CircuitBreaker::State::HalfOpen,
        "breaker did not admit a new probe after the refreshed cooldown");
}

bool TestHalfOpenIgnoredStatusReleasesProbeSlot() {
    const std::array ignored{
        RpcStatus::kBadRequest,
        RpcStatus::kMethodNotFound,
        RpcStatus::kCancelled,
        RpcStatus::kLoopStopped,
    };
    for (const auto status : ignored) {
        FakeClock clock;
        CircuitBreaker breaker(TestOptions(clock));
        breaker.RecordFailure();
        clock.Advance(std::chrono::milliseconds{10});
        if (!Check(
                breaker.AllowRequest(),
                "test could not create a HalfOpen probe")) {
            return false;
        }

        breaker.RecordResult(status);
        if (!Check(
                breaker.CurrentState() ==
                        CircuitBreaker::State::HalfOpen &&
                    breaker.AllowRequest() &&
                    breaker.CurrentState() ==
                        CircuitBreaker::State::HalfOpen,
                "ignored probe result closed, reopened, or retained its slot")) {
            return false;
        }
        breaker.RecordSuccess();
    }
    return true;
}

bool TestResetClearsFailuresAndState() {
    FakeClock clock;
    CircuitBreaker breaker(TestOptions(clock, 2));
    breaker.RecordFailure();
    breaker.Reset();
    breaker.RecordFailure();
    if (!Check(
            breaker.CurrentState() ==
                CircuitBreaker::State::Closed,
            "Reset did not clear the previous failure count")) {
        return false;
    }
    breaker.RecordFailure();
    breaker.Reset();
    return Check(
        breaker.CurrentState() == CircuitBreaker::State::Closed &&
            breaker.AllowRequest(),
        "Reset did not restore the Closed state");
}

bool TestStalePermitResultsAreIgnoredDuringHalfOpen() {
    const std::array stale_results{
        RpcStatus::kOk,
        RpcStatus::kTimeout,
        RpcStatus::kBadRequest,
        RpcStatus::kLoopStopped,
    };
    for (const auto stale_status : stale_results) {
        FakeClock clock;
        CircuitBreaker breaker(TestOptions(clock));
        const auto stale = breaker.TryAcquire();
        breaker.RecordFailure();
        clock.Advance(std::chrono::milliseconds{10});
        const auto active = breaker.TryAcquire();
        if (!Check(
                stale.has_value() && active.has_value() &&
                    breaker.CurrentState() ==
                        CircuitBreaker::State::HalfOpen,
                "test could not create a stale Closed permit and active probe")) {
            return false;
        }

        breaker.RecordResult(*stale, stale_status);
        if (!Check(
                breaker.CurrentState() ==
                        CircuitBreaker::State::HalfOpen &&
                    !breaker.AllowRequest(),
                "stale permit closed, reopened, or released the active probe")) {
            return false;
        }
        breaker.RecordSuccess(*active);
    }
    return true;
}

bool TestCircuitOpenResultIsIgnored() {
    FakeClock clock;
    CircuitBreaker breaker(TestOptions(clock));
    const auto permit = breaker.TryAcquire();
    if (!Check(
            permit.has_value(),
            "test could not admit a Closed request")) {
        return false;
    }

    breaker.RecordResult(RpcStatus::kCircuitOpen);
    breaker.RecordResult(*permit, RpcStatus::kCircuitOpen);
    if (!Check(
            breaker.CurrentState() == CircuitBreaker::State::Closed,
            "kCircuitOpen changed a Closed breaker")) {
        return false;
    }

    breaker.RecordFailure(*permit);
    clock.Advance(std::chrono::milliseconds{10});
    const auto probe = breaker.TryAcquire();
    if (!Check(
            probe.has_value(),
            "test could not create a HalfOpen probe")) {
        return false;
    }
    breaker.RecordResult(RpcStatus::kCircuitOpen);
    breaker.RecordResult(*probe, RpcStatus::kCircuitOpen);
    return Check(
        breaker.CurrentState() ==
                CircuitBreaker::State::HalfOpen &&
            !breaker.AllowRequest(),
        "kCircuitOpen changed a HalfOpen probe");
}

bool TestResetClearsHalfOpenProbe() {
    FakeClock clock;
    CircuitBreaker breaker(TestOptions(clock));
    breaker.RecordFailure();
    clock.Advance(std::chrono::milliseconds{10});
    const auto probe = breaker.TryAcquire();
    if (!Check(
            probe.has_value() &&
                breaker.CurrentState() ==
                    CircuitBreaker::State::HalfOpen,
            "test could not create a HalfOpen probe")) {
        return false;
    }

    breaker.Reset();
    const auto permit = breaker.TryAcquire();
    return Check(
        breaker.CurrentState() == CircuitBreaker::State::Closed &&
            permit.has_value() && !permit->is_probe,
        "Reset left a HalfOpen probe active");
}

bool TestRoundRobinDistributionAndHealthFiltering() {
    RoundRobinLoadBalancer balancer(5);
    const std::vector<bool> all_healthy(5, true);
    const std::array expected{
        std::size_t{0},
        std::size_t{1},
        std::size_t{2},
        std::size_t{3},
        std::size_t{4},
        std::size_t{0},
    };
    for (const auto expected_index : expected) {
        if (!Check(
                balancer.Select(all_healthy) == expected_index,
                "round robin distribution was not sequential")) {
            return false;
        }
    }

    RoundRobinLoadBalancer filtered(5);
    const std::vector<bool> healthy{true, false, true, false, true};
    const std::array filtered_expected{
        std::size_t{0},
        std::size_t{2},
        std::size_t{4},
        std::size_t{0},
    };
    for (const auto expected_index : filtered_expected) {
        if (!Check(
                filtered.Select(healthy) == expected_index,
                "round robin did not skip unhealthy nodes")) {
            return false;
        }
    }

    const std::vector<bool> all_unhealthy(5, false);
    const std::vector<bool> empty;
    RoundRobinLoadBalancer no_nodes(0);
    return Check(
               !filtered.Select(all_unhealthy).has_value() &&
                   !filtered.Select(empty).has_value() &&
                   !no_nodes.Select(all_healthy).has_value(),
               "round robin did not return empty for no healthy nodes");
}

bool TestRoundRobinIsThreadSafe() {
    constexpr std::size_t kNodeCount = 4;
    constexpr std::size_t kThreadCount = 8;
    constexpr std::size_t kCallsPerThread = 500;
    RoundRobinLoadBalancer balancer(kNodeCount);
    const std::vector<bool> healthy(kNodeCount, true);
    std::array<std::atomic<std::size_t>, kNodeCount> counts{};
    std::vector<std::jthread> callers;
    callers.reserve(kThreadCount);
    for (std::size_t thread = 0; thread < kThreadCount; ++thread) {
        callers.emplace_back([&]() {
            for (std::size_t i = 0; i < kCallsPerThread; ++i) {
                const auto index = balancer.Select(healthy);
                if (!index.has_value()) {
                    std::abort();
                }
                counts[*index].fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    callers.clear();

    for (const auto& count : counts) {
        if (!Check(
                count.load(std::memory_order_relaxed) ==
                    kThreadCount * kCallsPerThread / kNodeCount,
                "concurrent round robin selections were uneven")) {
            return false;
        }
    }
    return true;
}

bool TestLeastInflightChoosesMinimumAndTieBreaksEvenly() {
    LeastInflightLoadBalancer balancer(3);
    const std::vector<bool> healthy(3, true);
    std::vector<LeastInflightLoadBalancer::InflightGuard> guards;
    guards.reserve(6);
    for (std::size_t i = 0; i < 6; ++i) {
        auto guard = balancer.Acquire(healthy);
        if (!Check(
                guard.has_value() &&
                    guard->Index() == i % 3,
                "least-inflight tie was not distributed round robin")) {
            return false;
        }
        guards.push_back(std::move(*guard));
    }
    for (std::size_t index = 0; index < 3; ++index) {
        if (!Check(
                balancer.InflightCount(index) == 2,
                "Acquire did not increment each selected node")) {
            return false;
        }
    }
    guards.clear();
    for (std::size_t index = 0; index < 3; ++index) {
        if (!Check(
                balancer.InflightCount(index) == 0,
                "InflightGuard did not decrement its node")) {
            return false;
        }
    }

    balancer.IncrementInflight(0);
    balancer.IncrementInflight(0);
    balancer.IncrementInflight(1);
    {
        const auto first = balancer.Acquire(healthy);
        const auto second = balancer.Acquire(healthy);
        if (!Check(
                first.has_value() && first->Index() == 2 &&
                    second.has_value() && second->Index() == 1,
                "least-inflight did not select the minimum after each update")) {
            return false;
        }
    }
    balancer.DecrementInflight(0);
    balancer.DecrementInflight(0);
    balancer.DecrementInflight(1);
    return Check(
        balancer.InflightCount(0) == 0 &&
            balancer.InflightCount(1) == 0 &&
            balancer.InflightCount(2) == 0,
        "explicit inflight updates did not return counts to zero");
}

bool TestLeastInflightHealthAndBounds() {
    LeastInflightLoadBalancer balancer(3);
    balancer.IncrementInflight(0);
    balancer.IncrementInflight(0);
    balancer.IncrementInflight(0);
    balancer.IncrementInflight(1);
    balancer.IncrementInflight(1);
    balancer.IncrementInflight(2);

    const std::vector<bool> filtered{false, true, true};
    if (!Check(
            balancer.Acquire(filtered).value().Index() == 2,
            "least-inflight selected an unhealthy node or ignored counts")) {
        return false;
    }

    const std::vector<bool> all_unhealthy(3, false);
    const std::vector<bool> empty;
    LeastInflightLoadBalancer no_nodes(0);
    if (!Check(
            !balancer.Acquire(all_unhealthy).has_value() &&
                !balancer.Acquire(empty).has_value() &&
                !no_nodes.Acquire(all_unhealthy).has_value(),
            "least-inflight did not return empty without healthy nodes")) {
        return false;
    }

    balancer.DecrementInflight(0);
    balancer.DecrementInflight(0);
    balancer.DecrementInflight(0);
    balancer.DecrementInflight(0);
    balancer.DecrementInflight(99);
    balancer.IncrementInflight(99);
    return Check(
        balancer.InflightCount(0) == 0 &&
            !balancer.InflightCount(99).has_value(),
        "inflight decrement underflowed or an invalid index was accepted");
}

bool TestLeastInflightSelectDoesNotChangeCounts() {
    LeastInflightLoadBalancer balancer(3);
    balancer.IncrementInflight(0);
    balancer.IncrementInflight(0);
    balancer.IncrementInflight(1);
    const std::vector<bool> healthy(3, true);

    const auto selected = balancer.Select(healthy);
    return Check(
        selected == 2 &&
            balancer.InflightCount(2) == 0,
        "least-inflight Select chose incorrectly or changed counts");
}

bool TestLeastInflightGuardMoveAssignmentReleasesOldNode() {
    LeastInflightLoadBalancer balancer(2);
    const std::vector<bool> healthy(2, true);
    auto first = balancer.Acquire(healthy);
    auto second = balancer.Acquire(healthy);
    if (!Check(
            first.has_value() && first->Index() == 0 &&
                second.has_value() && second->Index() == 1,
            "test could not acquire guards for both nodes")) {
        return false;
    }

    second = std::move(first);
    if (!Check(
            balancer.InflightCount(0) == 1 &&
                balancer.InflightCount(1) == 0,
            "InflightGuard move assignment retained the old node")) {
        return false;
    }
    first.reset();
    second.reset();
    return Check(
        balancer.InflightCount(0) == 0 &&
            balancer.InflightCount(1) == 0,
        "InflightGuard move assignment double-decremented a node");
}

bool TestLeastInflightInflightGuardUnderConcurrency() {
    constexpr std::size_t kNodeCount = 4;
    constexpr std::size_t kThreadCount = 12;
    constexpr std::size_t kIterations = 1000;
    LeastInflightLoadBalancer balancer(kNodeCount);
    const std::vector<bool> healthy(kNodeCount, true);
    std::atomic<bool> failed{false};
    std::vector<std::jthread> callers;
    callers.reserve(kThreadCount);
    for (std::size_t thread = 0; thread < kThreadCount; ++thread) {
        callers.emplace_back([&]() {
            for (std::size_t i = 0; i < kIterations; ++i) {
                auto guard = balancer.Acquire(healthy);
                if (!guard.has_value() || guard->Index() >= kNodeCount) {
                    failed.store(true, std::memory_order_relaxed);
                    return;
                }
                std::this_thread::yield();
            }
        });
    }
    callers.clear();

    if (!Check(
            !failed.load(std::memory_order_relaxed),
            "concurrent Acquire returned an invalid selection")) {
        return false;
    }
    for (std::size_t index = 0; index < kNodeCount; ++index) {
        if (!Check(
                balancer.InflightCount(index) == 0,
                "concurrent InflightGuard left a count behind")) {
            return false;
        }
    }
    return true;
}

}  // namespace

int main() {
    using Test = bool (*)();
    const std::array<Test, 17> tests{{
        TestHalfOpenAdmitsExactlyOneConcurrentProbe,
        TestSemanticErrorsDoNotTripClosedBreaker,
        TestClosedSuccessResetsConsecutiveFailures,
        TestHalfOpenSuccessClosesBreaker,
        TestHalfOpenFailureRefreshesCooldown,
        TestHalfOpenIgnoredStatusReleasesProbeSlot,
        TestResetClearsFailuresAndState,
        TestStalePermitResultsAreIgnoredDuringHalfOpen,
        TestCircuitOpenResultIsIgnored,
        TestResetClearsHalfOpenProbe,
        TestRoundRobinDistributionAndHealthFiltering,
        TestRoundRobinIsThreadSafe,
        TestLeastInflightChoosesMinimumAndTieBreaksEvenly,
        TestLeastInflightHealthAndBounds,
        TestLeastInflightSelectDoesNotChangeCounts,
        TestLeastInflightGuardMoveAssignmentReleasesOldNode,
        TestLeastInflightInflightGuardUnderConcurrency,
    }};
    for (const auto test : tests) {
        if (!test()) {
            return 1;
        }
    }
    return 0;
}
