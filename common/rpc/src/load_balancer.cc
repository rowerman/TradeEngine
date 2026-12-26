#include "te/rpc/load_balancer.h"

#include <limits>
#include <utility>

namespace te::rpc {

RoundRobinLoadBalancer::RoundRobinLoadBalancer(
    std::size_t node_count)
    : node_count_(node_count) {}

std::optional<std::size_t> RoundRobinLoadBalancer::Select(
    const HealthyMask& healthy_mask) {
    const std::lock_guard lock(mutex_);
    if (node_count_ == 0 || healthy_mask.empty()) {
        return std::nullopt;
    }

    auto index = cursor_;
    for (std::size_t checked = 0;
         checked < node_count_;
         ++checked) {
        if (index < healthy_mask.size() && healthy_mask[index]) {
            cursor_ = index + 1 == node_count_ ? 0 : index + 1;
            return index;
        }
        index = index + 1 == node_count_ ? 0 : index + 1;
    }
    return std::nullopt;
}

LeastInflightLoadBalancer::InflightGuard::InflightGuard(
    InflightGuard&& other) noexcept
    : owner_(std::exchange(other.owner_, nullptr)),
      index_(other.index_) {}

LeastInflightLoadBalancer::InflightGuard&
LeastInflightLoadBalancer::InflightGuard::operator=(
    InflightGuard&& other) noexcept {
    if (this != &other) {
        Reset();
        owner_ = std::exchange(other.owner_, nullptr);
        index_ = other.index_;
    }
    return *this;
}

LeastInflightLoadBalancer::InflightGuard::~InflightGuard() {
    Reset();
}

void LeastInflightLoadBalancer::InflightGuard::Reset() noexcept {
    if (owner_ != nullptr) {
        owner_->DecrementInflight(index_);
        owner_ = nullptr;
    }
}

LeastInflightLoadBalancer::LeastInflightLoadBalancer(
    std::size_t node_count)
    : node_count_(node_count), inflight_(node_count, 0) {}

std::optional<std::size_t> LeastInflightLoadBalancer::Select(
    const HealthyMask& healthy_mask) {
    const std::lock_guard lock(mutex_);
    return SelectLocked(healthy_mask);
}

std::optional<LeastInflightLoadBalancer::InflightGuard>
LeastInflightLoadBalancer::Acquire(
    const HealthyMask& healthy_mask) {
    const std::lock_guard lock(mutex_);
    const auto index = SelectLocked(healthy_mask);
    if (!index.has_value()) {
        return std::nullopt;
    }

    auto& count = inflight_[*index];
    if (count != std::numeric_limits<std::size_t>::max()) {
        ++count;
    }
    return InflightGuard{this, *index};
}

void LeastInflightLoadBalancer::IncrementInflight(
    std::size_t index) {
    const std::lock_guard lock(mutex_);
    if (index >= inflight_.size()) {
        return;
    }
    auto& count = inflight_[index];
    if (count != std::numeric_limits<std::size_t>::max()) {
        ++count;
    }
}

void LeastInflightLoadBalancer::DecrementInflight(
    std::size_t index) noexcept {
    const std::lock_guard lock(mutex_);
    if (index < inflight_.size() && inflight_[index] != 0) {
        --inflight_[index];
    }
}

std::optional<std::size_t>
LeastInflightLoadBalancer::InflightCount(std::size_t index) const {
    const std::lock_guard lock(mutex_);
    if (index >= inflight_.size()) {
        return std::nullopt;
    }
    return inflight_[index];
}

std::optional<std::size_t>
LeastInflightLoadBalancer::SelectLocked(
    const HealthyMask& healthy_mask) {
    if (node_count_ == 0 || healthy_mask.empty()) {
        return std::nullopt;
    }

    std::optional<std::size_t> selected;
    auto minimum = std::numeric_limits<std::size_t>::max();
    auto index = cursor_;
    for (std::size_t checked = 0;
         checked < node_count_;
         ++checked) {
        if (index < healthy_mask.size() && healthy_mask[index] &&
            (!selected.has_value() || inflight_[index] < minimum)) {
            selected = index;
            minimum = inflight_[index];
        }
        index = index + 1 == node_count_ ? 0 : index + 1;
    }

    if (selected.has_value()) {
        cursor_ = *selected + 1 == node_count_
                      ? 0
                      : *selected + 1;
    }
    return selected;
}

}  // namespace te::rpc
