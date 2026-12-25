#pragma once

#include <atomic>
#include <coroutine>

namespace te::coro {

// Lock-free manual-reset asynchronous event (classic cppcoro design).
//
// Once Set() is called, the event remains set: all currently suspended waiters
// are resumed and subsequent `co_await event` expressions continue without
// suspending until Reset() is called.
//
// Lifetime precondition:
//   Each suspended waiter stores its intrusive list node (`Awaiter`) inside
//   its coroutine frame. A coroutine suspended on `co_await event` MUST NOT be
//   destroyed before `event.Set()` resumes it.
//
// Destruction-on-resume guarantee:
//   `Set()` detaches the waiter list atomically before resuming any waiter,
//   reads `next_` and `continuation_` before calling `resume()`, and never
//   accesses `this` after `resume()`. A resumed waiter may therefore safely
//   destroy the `AsyncEvent` once no other waiters will access it.
//
// Resumed waiters execute synchronously on the caller of `Set()` (LIFO order).
// Waiters requiring a specific execution context should `co_await SwitchTo(exec)`
// after waking up.
class AsyncEvent {
public:
    class Awaiter {
    public:
        explicit Awaiter(const AsyncEvent* event) noexcept : event_(event) {}

        Awaiter(const Awaiter&) = delete;
        Awaiter& operator=(const Awaiter&) = delete;
        Awaiter(Awaiter&&) = delete;
        Awaiter& operator=(Awaiter&&) = delete;

        bool await_ready() const noexcept { return event_->IsSet(); }

        bool await_suspend(std::coroutine_handle<> continuation) noexcept {
            continuation_ = continuation;

            void* old = event_->state_.load(std::memory_order_acquire);
            while (old != static_cast<const void*>(event_)) {
                next_ = static_cast<Awaiter*>(old);
                if (event_->state_.compare_exchange_weak(
                        old, this, std::memory_order_release,
                        std::memory_order_acquire)) {
                    return true;
                }
            }
            return false;
        }

        void await_resume() const noexcept {}

    private:
        friend class AsyncEvent;

        const AsyncEvent* event_;
        std::coroutine_handle<> continuation_{};
        Awaiter* next_ = nullptr;
    };

    explicit AsyncEvent(bool initially_set = false) noexcept
        : state_(initially_set ? static_cast<void*>(this) : nullptr) {}

    ~AsyncEvent() = default;

    // Non-copyable and non-movable because `this` is used as the `kSet`
    // sentinel value in `state_`.
    AsyncEvent(const AsyncEvent&) = delete;
    AsyncEvent& operator=(const AsyncEvent&) = delete;
    AsyncEvent(AsyncEvent&&) = delete;
    AsyncEvent& operator=(AsyncEvent&&) = delete;

    [[nodiscard]] bool IsSet() const noexcept {
        return state_.load(std::memory_order_acquire) ==
               static_cast<const void*>(this);
    }

    // Transitions from set to unset. Idempotent and never discards waiters
    // that are already suspended on the event.
    void Reset() noexcept {
        void* old = this;
        state_.compare_exchange_strong(old, nullptr,
                                       std::memory_order_acq_rel,
                                       std::memory_order_relaxed);
    }

    // Transitions to set and resumes all currently suspended waiters.
    // Idempotent if already set.
    void Set() noexcept {
        void* old = state_.exchange(this, std::memory_order_acq_rel);
        if (old == this) {
            return;
        }

        auto* waiter = static_cast<Awaiter*>(old);
        while (waiter != nullptr) {
            auto* next = waiter->next_;
            std::coroutine_handle<> continuation = waiter->continuation_;
            waiter = next;
            continuation.resume();
        }
        // Do NOT access `this` past continuation.resume().
    }

    Awaiter operator co_await() const noexcept { return Awaiter{this}; }

private:
    // Three states:
    //   - `this`    : set (kSet sentinel; no valid Awaiter* can equal `this`)
    //   - `nullptr` : unset, no waiters
    //   - `Awaiter*`: unset, head of intrusive singly-linked waiter list
    mutable std::atomic<void*> state_;
};

}  // namespace te::coro
