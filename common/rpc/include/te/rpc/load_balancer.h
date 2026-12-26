#pragma once

#include <cstddef>
#include <mutex>
#include <optional>
#include <vector>

namespace te::rpc {

using HealthyMask = std::vector<bool>;

class LoadBalancer {
public:
    virtual ~LoadBalancer() = default;

    // Nodes at or beyond healthy_mask.size() are treated as unhealthy. The
    // caller must not modify healthy_mask concurrently with this call.
    [[nodiscard]] virtual std::optional<std::size_t> Select(
        const HealthyMask& healthy_mask) = 0;
};

class RoundRobinLoadBalancer final : public LoadBalancer {
public:
    explicit RoundRobinLoadBalancer(std::size_t node_count);

    [[nodiscard]] std::size_t NodeCount() const noexcept {
        return node_count_;
    }

    [[nodiscard]] std::optional<std::size_t> Select(
        const HealthyMask& healthy_mask) override;

private:
    const std::size_t node_count_;
    std::mutex mutex_;
    std::size_t cursor_{0};
};

class LeastInflightLoadBalancer final : public LoadBalancer {
public:
    class InflightGuard {
    public:
        InflightGuard(const InflightGuard&) = delete;
        InflightGuard& operator=(const InflightGuard&) = delete;

        InflightGuard(InflightGuard&& other) noexcept;
        InflightGuard& operator=(InflightGuard&& other) noexcept;
        ~InflightGuard();

        [[nodiscard]] std::size_t Index() const noexcept {
            return index_;
        }

    private:
        friend class LeastInflightLoadBalancer;

        InflightGuard(
            LeastInflightLoadBalancer* owner,
            std::size_t index) noexcept
            : owner_(owner), index_(index) {}

        void Reset() noexcept;

        LeastInflightLoadBalancer* owner_{nullptr};
        std::size_t index_{0};
    };

    explicit LeastInflightLoadBalancer(std::size_t node_count);

    [[nodiscard]] std::size_t NodeCount() const noexcept {
        return node_count_;
    }

    // Select accounts only for counts already recorded by IncrementInflight or
    // Acquire. It does not change a count.
    [[nodiscard]] std::optional<std::size_t> Select(
        const HealthyMask& healthy_mask) override;

    // Selects and increments under one lock. Prefer this method when multiple
    // callers select concurrently. The load balancer must outlive the guard.
    [[nodiscard]] std::optional<InflightGuard> Acquire(
        const HealthyMask& healthy_mask);

    // Out-of-range indices are ignored. Increment saturates at size_t::max;
    // decrement never reduces a count below zero.
    void IncrementInflight(std::size_t index);
    void DecrementInflight(std::size_t index) noexcept;

    [[nodiscard]] std::optional<std::size_t> InflightCount(
        std::size_t index) const;

private:
    [[nodiscard]] std::optional<std::size_t> SelectLocked(
        const HealthyMask& healthy_mask);

    const std::size_t node_count_;
    mutable std::mutex mutex_;
    std::vector<std::size_t> inflight_;
    std::size_t cursor_{0};
};

}  // namespace te::rpc
