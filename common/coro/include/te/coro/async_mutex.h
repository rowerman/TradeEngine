#pragma once

#include <atomic>
#include <cassert>
#include <coroutine>
#include <utility>

namespace te::coro {

// Starvation-free asynchronous mutex using a dual-list FIFO design (classic
// cppcoro::async_mutex).
//
// Contending waiters push themselves atomically onto a lock-free LIFO stack
// (`state_`). When the lock holder calls `Unlock()` and its private FIFO list
// (`waiters_`) is empty, it atomically detaches the LIFO stack, reverses it
// into FIFO arrival order, and transfers lock ownership directly to the head
// waiter without releasing the lock.
//
// Lifetime precondition:
//   Each suspended waiter stores its intrusive list node (`LockAwaiter`)
//   inside its coroutine frame. A coroutine suspended on `ScopedLock()` or
//   `LockAsync()` MUST NOT be destroyed before it acquires the lock and is
//   resumed.
//
// Destruction-on-resume guarantee:
//   `Unlock()` finishes all reads and writes to `this` and `next_owner` before
//   calling `continuation.resume()`, and never accesses `this` afterwards. A
//   resumed waiter may therefore safely destroy the `AsyncMutex` (for example,
//   immediately after releasing the lock) while `Unlock()` is still on the
//   call stack.
//
// Resumed waiters execute synchronously on the caller of `Unlock()`. Waiters
// requiring a specific execution context should `co_await SwitchTo(exec)`
// after acquiring the lock (or before releasing it, as appropriate).
class AsyncMutex {
public:
    class LockAwaiter {
    public:
        explicit LockAwaiter(AsyncMutex* mutex) noexcept : mutex_(mutex) {}

        LockAwaiter(const LockAwaiter&) = delete;
        LockAwaiter& operator=(const LockAwaiter&) = delete;
        LockAwaiter(LockAwaiter&&) = delete;
        LockAwaiter& operator=(LockAwaiter&&) = delete;

        bool await_ready() const noexcept { return false; }

        bool await_suspend(std::coroutine_handle<> continuation) noexcept {
            continuation_ = continuation;

            void* old = mutex_->state_.load(std::memory_order_relaxed);
            while (true) {
                if (old == static_cast<void*>(mutex_)) {
                    if (mutex_->state_.compare_exchange_weak(
                            old, nullptr,
                            std::memory_order_acquire,
                            std::memory_order_relaxed)) {
                        return false;
                    }
                } else {
                    next_ = static_cast<LockAwaiter*>(old);
                    if (mutex_->state_.compare_exchange_weak(
                            old, this,
                            std::memory_order_release,
                            std::memory_order_relaxed)) {
                        return true;
                    }
                }
            }
        }

        void await_resume() const noexcept {}

    protected:
        AsyncMutex* mutex_;

    private:
        friend class AsyncMutex;

        std::coroutine_handle<> continuation_{};
        LockAwaiter* next_ = nullptr;
    };

    class AsyncLockGuard {
    public:
        AsyncLockGuard() noexcept = default;
        explicit AsyncLockGuard(AsyncMutex* mutex) noexcept : mutex_(mutex) {}

        ~AsyncLockGuard() {
            if (mutex_ != nullptr) {
                mutex_->Unlock();
            }
        }

        AsyncLockGuard(const AsyncLockGuard&) = delete;
        AsyncLockGuard& operator=(const AsyncLockGuard&) = delete;

        AsyncLockGuard(AsyncLockGuard&& other) noexcept
            : mutex_(std::exchange(other.mutex_, nullptr)) {}

        AsyncLockGuard& operator=(AsyncLockGuard&& other) noexcept {
            if (this != &other) {
                AsyncMutex* old =
                    std::exchange(mutex_, std::exchange(other.mutex_, nullptr));
                if (old != nullptr) {
                    old->Unlock();
                }
            }
            return *this;
        }

        void Unlock() noexcept {
            if (mutex_ != nullptr) {
                AsyncMutex* mutex = std::exchange(mutex_, nullptr);
                mutex->Unlock();
            }
        }

        [[nodiscard]] bool OwnsLock() const noexcept {
            return mutex_ != nullptr;
        }

    private:
        AsyncMutex* mutex_ = nullptr;
    };

    class ScopedLockAwaiter : public LockAwaiter {
    public:
        using LockAwaiter::LockAwaiter;

        [[nodiscard]] AsyncLockGuard await_resume() const noexcept {
            return AsyncLockGuard{mutex_};
        }
    };

    AsyncMutex() noexcept : state_(this) {}
    ~AsyncMutex() = default;

    // Non-copyable and non-movable because `this` is used as the `kUnlocked`
    // sentinel value in `state_` and waiters reference `this`.
    AsyncMutex(const AsyncMutex&) = delete;
    AsyncMutex& operator=(const AsyncMutex&) = delete;
    AsyncMutex(AsyncMutex&&) = delete;
    AsyncMutex& operator=(AsyncMutex&&) = delete;

    // Attempts to acquire the lock without suspending.
    [[nodiscard]] bool TryLock() noexcept {
        void* expected = this;
        return state_.compare_exchange_strong(expected, nullptr,
                                              std::memory_order_acquire,
                                              std::memory_order_relaxed);
    }

    // Releases the lock, or transfers ownership directly to the next queued
    // waiter in FIFO order. Must only be called by the current lock holder.
    void Unlock() noexcept {
        assert(state_.load(std::memory_order_relaxed) != this);

        LockAwaiter* head = waiters_;
        if (head == nullptr) {
            void* expected = nullptr;
            if (state_.compare_exchange_strong(expected, this,
                                               std::memory_order_release,
                                               std::memory_order_relaxed)) {
                return;
            }

            // Acquire the newly pushed LIFO waiter stack.
            head = static_cast<LockAwaiter*>(
                state_.exchange(nullptr, std::memory_order_acquire));

            // Reverse LIFO -> FIFO so waiters are resumed in arrival order.
            LockAwaiter* reversed = nullptr;
            while (head != nullptr) {
                LockAwaiter* next = head->next_;
                head->next_ = reversed;
                reversed = head;
                head = next;
            }
            head = reversed;
        }

        assert(head != nullptr);
        LockAwaiter* next_owner = head;
        waiters_ = next_owner->next_;

        std::coroutine_handle<> continuation = next_owner->continuation_;
        continuation.resume();
        // Do NOT access `this` or `next_owner` past continuation.resume().
    }

    // Acquires the lock asynchronously and returns an RAII move-only guard.
    [[nodiscard]] ScopedLockAwaiter ScopedLock() noexcept {
        return ScopedLockAwaiter{this};
    }

    // Acquires the lock asynchronously; caller must pair with `Unlock()`.
    [[nodiscard]] LockAwaiter LockAsync() noexcept {
        return LockAwaiter{this};
    }

private:
    // Three states:
    //   - `this`        : unlocked (kUnlocked; no valid LockAwaiter* == `this`)
    //   - `nullptr`     : locked, no waiters in the atomic LIFO stack
    //   - `LockAwaiter*`: locked, head of intrusive LIFO waiter stack
    std::atomic<void*> state_;

    // FIFO waiter queue, accessed exclusively by the current lock holder.
    LockAwaiter* waiters_ = nullptr;
};

}  // namespace te::coro
