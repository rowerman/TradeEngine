#include "te/rpc/circuit_breaker.h"

#include <chrono>
#include <stdexcept>
#include <utility>

namespace te::rpc {

CircuitBreaker::CircuitBreaker(CircuitBreakerOptions options)
    : options_(std::move(options)) {
    if (options_.failure_threshold == 0) {
        throw std::invalid_argument{
            "CircuitBreaker failure_threshold must be positive"};
    }
    if (options_.open_duration < std::chrono::milliseconds::zero()) {
        throw std::invalid_argument{
            "CircuitBreaker open_duration must not be negative"};
    }
    if (!options_.clock) {
        options_.clock = []() {
            return std::chrono::steady_clock::now();
        };
    }
}

std::optional<CircuitBreaker::Permit> CircuitBreaker::TryAcquire() {
    const std::lock_guard lock(mutex_);
    if (state_ == State::Closed) {
        return Permit{epoch_, false};
    }
    if (state_ == State::Open) {
        const auto now = options_.clock();
        if (now - opened_at_ >= options_.open_duration) {
            state_ = State::HalfOpen;
            ++epoch_;
            half_open_probe_in_flight_ = true;
            return Permit{epoch_, true};
        }
        return std::nullopt;
    }
    if (half_open_probe_in_flight_) {
        return std::nullopt;
    }
    half_open_probe_in_flight_ = true;
    return Permit{epoch_, true};
}

bool CircuitBreaker::AllowRequest() {
    return TryAcquire().has_value();
}

void CircuitBreaker::RecordResult(RpcStatus status) {
    if (status == RpcStatus::kCircuitOpen) {
        return;
    }
    if (status == RpcStatus::kOk) {
        RecordSuccess();
        return;
    }
    if (IsClientSemanticError(status) ||
        status == RpcStatus::kLoopStopped) {
        const std::lock_guard lock(mutex_);
        if (state_ == State::HalfOpen) {
            half_open_probe_in_flight_ = false;
        }
        return;
    }
    RecordFailure();
}

void CircuitBreaker::RecordResult(
    const Permit& permit,
    RpcStatus status) {
    if (status == RpcStatus::kCircuitOpen) {
        return;
    }

    const std::lock_guard lock(mutex_);
    if (!IsCurrent(permit)) {
        return;
    }
    if (status == RpcStatus::kOk) {
        RecordSuccessLocked();
        return;
    }
    if (IsClientSemanticError(status) ||
        status == RpcStatus::kLoopStopped) {
        if (state_ == State::HalfOpen && permit.is_probe) {
            half_open_probe_in_flight_ = false;
        }
        return;
    }
    RecordFailureLocked();
}

void CircuitBreaker::RecordSuccess() {
    const std::lock_guard lock(mutex_);
    RecordSuccessLocked();
}

void CircuitBreaker::RecordSuccess(const Permit& permit) {
    const std::lock_guard lock(mutex_);
    if (IsCurrent(permit)) {
        RecordSuccessLocked();
    }
}

void CircuitBreaker::RecordSuccessLocked() noexcept {
    if (state_ == State::Closed) {
        consecutive_failures_ = 0;
        return;
    }
    if (state_ == State::HalfOpen &&
        half_open_probe_in_flight_) {
        state_ = State::Closed;
        consecutive_failures_ = 0;
        half_open_probe_in_flight_ = false;
        ++epoch_;
    }
}

void CircuitBreaker::RecordFailure() {
    const std::lock_guard lock(mutex_);
    RecordFailureLocked();
}

void CircuitBreaker::RecordFailure(const Permit& permit) {
    const std::lock_guard lock(mutex_);
    if (IsCurrent(permit)) {
        RecordFailureLocked();
    }
}

void CircuitBreaker::RecordFailureLocked() {
    const auto now = options_.clock();
    if (state_ == State::Closed) {
        ++consecutive_failures_;
        if (consecutive_failures_ >=
            options_.failure_threshold) {
            state_ = State::Open;
            opened_at_ = now;
            consecutive_failures_ = 0;
            half_open_probe_in_flight_ = false;
            ++epoch_;
        }
        return;
    }
    if (state_ == State::HalfOpen &&
        half_open_probe_in_flight_) {
        state_ = State::Open;
        opened_at_ = now;
        consecutive_failures_ = 0;
        half_open_probe_in_flight_ = false;
        ++epoch_;
    }
}

CircuitBreaker::State CircuitBreaker::CurrentState() const {
    const std::lock_guard lock(mutex_);
    return state_;
}

void CircuitBreaker::Reset() {
    const std::lock_guard lock(mutex_);
    state_ = State::Closed;
    consecutive_failures_ = 0;
    opened_at_ = {};
    half_open_probe_in_flight_ = false;
    ++epoch_;
}

bool CircuitBreaker::IsCurrent(const Permit& permit) const noexcept {
    if (permit.epoch != epoch_) {
        return false;
    }
    return state_ != State::HalfOpen ||
           (permit.is_probe && half_open_probe_in_flight_);
}

}  // namespace te::rpc
