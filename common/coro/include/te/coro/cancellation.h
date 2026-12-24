#pragma once

#include "te/coro/callback_awaiter.h"

#include <atomic>
#include <cassert>
#include <coroutine>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <type_traits>
#include <utility>

namespace te::coro {

/// Exception thrown by cancellation-aware awaiters when the associated
/// `std::stop_token` is cancelled before the operation completes.
class OperationCancelled : public std::runtime_error {
public:
    OperationCancelled() : std::runtime_error("operation cancelled") {}
    explicit OperationCancelled(const std::string& msg)
        : std::runtime_error(msg) {}
    explicit OperationCancelled(const char* msg) : std::runtime_error(msg) {}
};

/// Lightweight wrapper around `std::stop_source` providing cooperative
/// cancellation interoperable with standard `std::stop_token`.
class CancellationSource {
public:
    CancellationSource() = default;
    explicit CancellationSource(std::nostopstate_t ns) noexcept : source_(ns) {}

    [[nodiscard]] std::stop_token Token() const noexcept {
        return source_.get_token();
    }

    bool RequestCancel() noexcept { return source_.request_stop(); }

    [[nodiscard]] bool IsCancellationRequested() const noexcept {
        return source_.stop_requested();
    }

    [[nodiscard]] bool StopPossible() const noexcept {
        return source_.stop_possible();
    }

private:
    std::stop_source source_{};
};

namespace detail {

template <typename T>
inline void CancelCallbackState(CallbackState<T>& state) noexcept {
    if (state.called_.exchange(true, std::memory_order_relaxed)) {
        return;
    }
    state.result_.template emplace<2>(
        std::make_exception_ptr(OperationCancelled{}));
    CompleteCallbackState(state);
}

inline void CancelCallbackState(CallbackState<void>& state) noexcept {
    if (state.called_.exchange(true, std::memory_order_relaxed)) {
        return;
    }
    state.ex_ = std::make_exception_ptr(OperationCancelled{});
    CompleteCallbackState(state);
}

}  // namespace detail

/// Cancellation-aware awaiter returned by
/// `FromCancellableCallback<T>(stop_token, start_fn)`.
///
/// Key lifetime & concurrency guarantees:
/// - The stop callback shares `CallbackState::called_` with normal completion,
///   `SetException`, and exceptions thrown by `start_fn`, so at most one winner
///   writes the outcome and resumes the coroutine.
/// - `stop_cb_` is stored on the awaiter (NOT inside `State`) while its handler
///   captures `std::shared_ptr<State>`, eliminating reference cycles and
///   keeping `State` alive for the entire callback execution.
/// - `stop_cb_.reset()` runs in `await_resume()` without holding any lock.
///   It is never invoked from inside the stop callback itself, avoiding
///   self-deadlock when another thread is concurrently executing the callback.
/// - If `stop_token` is already cancelled before `start_fn` runs (including
///   synchronously during `stop_callback` construction), `start_fn` is skipped
///   and `OperationCancelled` is thrown inline.
template <typename T, typename StartFn>
class CancellableCallbackAwaiter {
    static_assert(!std::is_reference_v<T>,
                  "FromCancellableCallback does not support reference types");
    static_assert(!std::is_const_v<T>,
                  "FromCancellableCallback does not support const-qualified types");

public:
    using state_type = detail::CallbackState<T>;
    using callback_type = Callback<T>;

private:
    struct StopHandler {
        std::shared_ptr<state_type> state;
        void operator()() const noexcept {
            // Keep a local strong ref so `state` remains valid even if
            // resuming the coroutine calls `stop_cb_.reset()` and destroys
            // this `StopHandler` before `CancelCallbackState` returns.
            auto local = state;
            detail::CancelCallbackState(*local);
        }
    };

    using StopCallback = std::stop_callback<StopHandler>;

    static_assert(
        std::is_nothrow_constructible_v<StopCallback, const std::stop_token&,
                                        StopHandler>,
        "std::stop_callback<StopHandler> construction must be noexcept");

public:
    CancellableCallbackAwaiter(std::stop_token stop_token, StartFn start_fn)
        : stop_token_(std::move(stop_token)),
          start_fn_(std::move(start_fn)),
          state_(std::make_shared<state_type>()) {}

    CancellableCallbackAwaiter(const CancellableCallbackAwaiter&) = delete;
    CancellableCallbackAwaiter& operator=(const CancellableCallbackAwaiter&) =
        delete;

    CancellableCallbackAwaiter(CancellableCallbackAwaiter&& other) noexcept(
        std::is_nothrow_move_constructible_v<StartFn>)
        : stop_token_(std::move(other.stop_token_)),
          start_fn_(std::move(other.start_fn_)),
          state_(std::move(other.state_)) {
        assert(!other.stop_cb_.has_value() &&
               "Cannot move CancellableCallbackAwaiter after suspension");
    }

    CancellableCallbackAwaiter& operator=(CancellableCallbackAwaiter&&) =
        delete;

    bool await_ready() const noexcept { return false; }

    bool await_suspend(std::coroutine_handle<> h) noexcept {
        assert(state_ != nullptr &&
               "CancellableCallbackAwaiter suspended with null state");
        state_->continuation_ = h;

        if (stop_token_.stop_requested()) {
            detail::CancelCallbackState(*state_);
            return false;
        }

        bool already_cancelled = false;
        if (stop_token_.stop_possible()) {
            // If `request_stop()` raced between the check above and here,
            // `emplace` invokes `StopHandler` synchronously on this thread
            // and marks `state_` completed with `OperationCancelled`.
            stop_cb_.emplace(stop_token_, StopHandler{state_});
            already_cancelled = stop_token_.stop_requested();
        }

        if (!already_cancelled) {
            try {
                std::move(start_fn_)(callback_type{state_});
            } catch (...) {
                callback_type{state_}.SetException(std::current_exception());
            }
        }

        detail::CallbackPhase expected = detail::CallbackPhase::kPending;
        // Release publishes `continuation_` to any racing callback/cancel
        // observing `kSuspended`; acquire on failure synchronizes-with the
        // winner's `exchange(kCompleted, acq_rel)` before `await_resume()`.
        return state_->state_.compare_exchange_strong(
            expected, detail::CallbackPhase::kSuspended,
            std::memory_order_acq_rel, std::memory_order_acquire);
    }

    T await_resume() {
        // Deregister without holding any lock. If a concurrent stop callback is
        // still running on another thread, `reset()` waits for it to finish.
        stop_cb_.reset();
        assert(state_ != nullptr &&
               "CancellableCallbackAwaiter::await_resume called without active state");
        return state_->ConsumeResult();
    }

private:
    // Member order ensures `stop_cb_` is destroyed before `state_` if the
    // awaiter is destroyed without `await_resume()` having run.
    std::stop_token stop_token_{};
    StartFn start_fn_;
    std::shared_ptr<state_type> state_{};
    std::optional<StopCallback> stop_cb_{};
};

/// Bridge a callback-based async operation with cooperative cancellation.
///
/// `start_fn` is invoked inside `await_suspend` with a `Callback<T>` handle
/// unless `stop_token` is already cancelled. The first call among `cb(...)`,
/// `cb.SetException(...)`, a throwing `start_fn`, or `stop_token` cancellation
/// wins; all subsequent calls are safely ignored.
template <typename T = void, typename StartFn>
[[nodiscard]] inline CancellableCallbackAwaiter<T, std::decay_t<StartFn>>
FromCancellableCallback(std::stop_token stop_token, StartFn&& start_fn) {
    return CancellableCallbackAwaiter<T, std::decay_t<StartFn>>{
        std::move(stop_token), std::forward<StartFn>(start_fn)};
}

/// Awaiter returned by `WaitForCancellation(stop_token)`.
///
/// Completes immediately if `stop_token` is already cancelled; otherwise
/// suspends until `request_stop()` is called on the associated stop source.
/// Note: awaiting a default-constructed (non-stop-possible) `std::stop_token`
/// suspends indefinitely because it can never be cancelled.
class WaitForCancellationAwaiter {
    struct State {
        std::atomic<detail::CallbackPhase> state_{
            detail::CallbackPhase::kPending};
        std::coroutine_handle<> continuation_{};
    };

    struct StopHandler {
        std::shared_ptr<State> state;
        void operator()() const noexcept {
            // Keep a local strong ref so `state` remains valid even if
            // resuming the coroutine calls `stop_cb_.reset()` and destroys
            // this `StopHandler` inline.
            auto local = state;
            const detail::CallbackPhase prev = local->state_.exchange(
                detail::CallbackPhase::kCompleted, std::memory_order_acq_rel);
            assert(prev != detail::CallbackPhase::kCompleted &&
                   "WaitForCancellation state completed more than once");
            if (prev == detail::CallbackPhase::kSuspended) {
                const std::coroutine_handle<> continuation =
                    local->continuation_;
                assert(continuation &&
                       "WaitForCancellation continuation handle must be non-null");
                continuation.resume();
            }
        }
    };

    using StopCallback = std::stop_callback<StopHandler>;

    static_assert(
        std::is_nothrow_constructible_v<StopCallback, const std::stop_token&,
                                        StopHandler>,
        "std::stop_callback<StopHandler> construction must be noexcept");

public:
    explicit WaitForCancellationAwaiter(std::stop_token stop_token) noexcept
        : stop_token_(std::move(stop_token)) {}

    WaitForCancellationAwaiter(const WaitForCancellationAwaiter&) = delete;
    WaitForCancellationAwaiter& operator=(const WaitForCancellationAwaiter&) =
        delete;

    WaitForCancellationAwaiter(WaitForCancellationAwaiter&& other) noexcept
        : stop_token_(std::move(other.stop_token_)),
          state_(std::move(other.state_)) {
        assert(!other.stop_cb_.has_value() &&
               "Cannot move WaitForCancellationAwaiter after suspension");
    }

    WaitForCancellationAwaiter& operator=(WaitForCancellationAwaiter&&) =
        delete;

    bool await_ready() const noexcept { return stop_token_.stop_requested(); }

    bool await_suspend(std::coroutine_handle<> h) {
        if (stop_token_.stop_requested()) {
            return false;
        }
        if (!stop_token_.stop_possible()) {
            return true;
        }

        state_ = std::make_shared<State>();
        state_->continuation_ = h;
        stop_cb_.emplace(stop_token_, StopHandler{state_});

        detail::CallbackPhase expected = detail::CallbackPhase::kPending;
        return state_->state_.compare_exchange_strong(
            expected, detail::CallbackPhase::kSuspended,
            std::memory_order_acq_rel, std::memory_order_acquire);
    }

    void await_resume() noexcept {
        stop_cb_.reset();
        state_.reset();
    }

private:
    std::stop_token stop_token_{};
    std::shared_ptr<State> state_{};
    std::optional<StopCallback> stop_cb_{};
};

/// Suspend until `stop_token` has cancellation requested (returns immediately
/// if already cancelled).
[[nodiscard]] inline WaitForCancellationAwaiter WaitForCancellation(
    std::stop_token stop_token) noexcept {
    return WaitForCancellationAwaiter{std::move(stop_token)};
}

}  // namespace te::coro
