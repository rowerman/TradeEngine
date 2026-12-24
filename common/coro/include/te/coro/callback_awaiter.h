#pragma once

#include <atomic>
#include <cassert>
#include <coroutine>
#include <cstdint>
#include <exception>
#include <memory>
#include <type_traits>
#include <utility>
#include <variant>

namespace te::coro {

namespace detail {

enum class CallbackPhase : std::uint8_t {
    kPending = 0,
    kSuspended = 1,
    kCompleted = 2,
};

struct CallbackStateBase {
    // Single-writer guard preventing concurrent duplicate callbacks from racing
    // on `result_` / `ex_` or resuming the continuation more than once.
    std::atomic<bool> called_{false};
    std::atomic<CallbackPhase> state_{CallbackPhase::kPending};
    std::coroutine_handle<> continuation_{};
};

template <typename T>
struct CallbackState : CallbackStateBase {
    // Index-based access avoids ambiguity when T is std::monostate or
    // std::exception_ptr, and supports non-default-constructible / move-only T.
    std::variant<std::monostate, T, std::exception_ptr> result_{};

    T ConsumeResult() {
        if (result_.index() == 2) {
            std::rethrow_exception(std::exchange(std::get<2>(result_), nullptr));
        }
        assert(result_.index() == 1 &&
               "CallbackState completed without storing a value or exception");
        return std::move(std::get<1>(result_));
    }
};

template <>
struct CallbackState<void> : CallbackStateBase {
    std::exception_ptr ex_{};

    void ConsumeResult() {
        if (ex_) {
            std::rethrow_exception(std::exchange(ex_, nullptr));
        }
    }
};

inline void CompleteCallbackState(CallbackStateBase& state) noexcept {
    // `acq_rel` publishes the written result/exception when transitioning from
    // `kPending`, and synchronizes-with `await_suspend`'s `CAS` release of
    // `continuation_` when observing `kSuspended`.
    const CallbackPhase prev = state.state_.exchange(
        CallbackPhase::kCompleted, std::memory_order_acq_rel);
    assert(prev != CallbackPhase::kCompleted &&
           "Callback state transitioned to kCompleted more than once");
    if (prev == CallbackPhase::kSuspended) {
        const std::coroutine_handle<> continuation = state.continuation_;
        assert(continuation && "Callback continuation handle must be non-null");
        // Do not access `state` or the enclosing `Callback` after resuming;
        // resumption may complete the coroutine and destroy both.
        continuation.resume();
    }
}

}  // namespace detail

/// Copyable, thread-safe single-shot completion handle passed to `start_fn`
/// by `FromCallback`.
///
/// The shared state outlives the awaiting coroutine frame so late or concurrent
/// duplicate callbacks remain memory-safe and are silently ignored after the
/// first winning call.
template <typename T = void>
class Callback {
    static_assert(!std::is_reference_v<T>,
                  "Callback does not support reference types");
    static_assert(!std::is_const_v<T>,
                  "Callback does not support const-qualified types");

public:
    Callback() noexcept = default;
    explicit Callback(std::shared_ptr<detail::CallbackState<T>> state) noexcept
        : state_(std::move(state)) {}

    void SetValue(T value) const noexcept { SetValueFromRef(value); }

    void operator()(T value) const noexcept { SetValueFromRef(value); }

    void SetException(std::exception_ptr ex) const noexcept {
        assert(ex != nullptr &&
               "Callback::SetException called with null exception_ptr");
        if (!ex || !state_) {
            return;
        }
        if (state_->called_.exchange(true, std::memory_order_relaxed)) {
            return;
        }
        state_->result_.template emplace<2>(std::move(ex));
        detail::CompleteCallbackState(*state_);
    }

private:
    void SetValueFromRef(T& value) const noexcept {
        if (!state_) {
            return;
        }
        if (state_->called_.exchange(true, std::memory_order_relaxed)) {
            return;
        }
        try {
            state_->result_.template emplace<1>(std::move(value));
        } catch (...) {
            state_->result_.template emplace<2>(std::current_exception());
        }
        detail::CompleteCallbackState(*state_);
    }

    std::shared_ptr<detail::CallbackState<T>> state_{};
};

template <>
class Callback<void> {
public:
    Callback() noexcept = default;
    explicit Callback(
        std::shared_ptr<detail::CallbackState<void>> state) noexcept
        : state_(std::move(state)) {}

    void SetValue() const noexcept {
        if (!state_) {
            return;
        }
        if (state_->called_.exchange(true, std::memory_order_relaxed)) {
            return;
        }
        detail::CompleteCallbackState(*state_);
    }

    void operator()() const noexcept { SetValue(); }

    void SetException(std::exception_ptr ex) const noexcept {
        assert(ex != nullptr &&
               "Callback<void>::SetException called with null exception_ptr");
        if (!ex || !state_) {
            return;
        }
        if (state_->called_.exchange(true, std::memory_order_relaxed)) {
            return;
        }
        state_->ex_ = std::move(ex);
        detail::CompleteCallbackState(*state_);
    }

private:
    std::shared_ptr<detail::CallbackState<void>> state_{};
};

/// Awaiter returned by `FromCallback<T>(start_fn)`.
///
/// Always suspends to invoke `start_fn(Callback<T>)`. If the callback fires
/// synchronously inside `start_fn`, or if `start_fn` throws before the callback
/// fires, `await_suspend` returns `false` and resumes inline without yielding.
template <typename T, typename StartFn>
class CallbackAwaiter {
    static_assert(!std::is_reference_v<T>,
                  "FromCallback does not support reference types");
    static_assert(!std::is_const_v<T>,
                  "FromCallback does not support const-qualified types");

public:
    using state_type = detail::CallbackState<T>;
    using callback_type = Callback<T>;

    explicit CallbackAwaiter(StartFn start_fn)
        : start_fn_(std::move(start_fn)),
          state_(std::make_shared<state_type>()) {}

    CallbackAwaiter(const CallbackAwaiter&) = delete;
    CallbackAwaiter& operator=(const CallbackAwaiter&) = delete;
    CallbackAwaiter(CallbackAwaiter&&) = default;
    CallbackAwaiter& operator=(CallbackAwaiter&&) = default;

    bool await_ready() const noexcept { return false; }

    bool await_suspend(std::coroutine_handle<> h) noexcept {
        assert(state_ != nullptr &&
               "CallbackAwaiter suspended with null state (moved-from?)");
        state_->continuation_ = h;

        try {
            std::move(start_fn_)(callback_type{state_});
        } catch (...) {
            callback_type{state_}.SetException(std::current_exception());
        }

        detail::CallbackPhase expected = detail::CallbackPhase::kPending;
        // Release publishes `continuation_` to any racing callback observing
        // `kSuspended`; acquire on failure synchronizes-with the callback's
        // `exchange(kCompleted, acq_rel)` before `await_resume()`.
        return state_->state_.compare_exchange_strong(
            expected, detail::CallbackPhase::kSuspended,
            std::memory_order_acq_rel, std::memory_order_acquire);
    }

    T await_resume() {
        assert(state_ != nullptr &&
               "CallbackAwaiter::await_resume called without active state");
        return state_->ConsumeResult();
    }

private:
    StartFn start_fn_;
    std::shared_ptr<state_type> state_{};
};

/// Bridge a callback-based async operation into a `co_await`-able expression.
///
/// `start_fn` is invoked inside `await_suspend` with a `Callback<T>` handle.
/// Call `cb(value)` / `cb.SetValue(value)` (or `cb()` / `cb.SetValue()` for
/// `void`) or `cb.SetException(ex)` from any thread to complete the await.
template <typename T = void, typename StartFn>
[[nodiscard]] inline CallbackAwaiter<T, std::decay_t<StartFn>> FromCallback(
    StartFn&& start_fn) {
    return CallbackAwaiter<T, std::decay_t<StartFn>>{
        std::forward<StartFn>(start_fn)};
}

}  // namespace te::coro
