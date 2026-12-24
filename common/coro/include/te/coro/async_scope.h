#pragma once

#include "te/coro/task.h"

#include <cassert>
#include <coroutine>
#include <cstddef>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace te::coro {

class AsyncScope;

namespace detail {

class ScopedTask {
public:
    struct promise_type {
        struct FinalAwaiter {
            bool await_ready() const noexcept { return false; }

            std::coroutine_handle<> await_suspend(
                std::coroutine_handle<promise_type> h) const noexcept;

            void await_resume() const noexcept {}
        };

        ScopedTask get_return_object() noexcept {
            return ScopedTask{
                std::coroutine_handle<promise_type>::from_promise(*this)};
        }

        std::suspend_always initial_suspend() const noexcept { return {}; }
        FinalAwaiter final_suspend() const noexcept { return {}; }
        void return_void() const noexcept {}

        void unhandled_exception() noexcept {
            exception_ = std::current_exception();
        }

        AsyncScope* scope_ = nullptr;
        std::exception_ptr exception_{};
    };

    using handle_type = std::coroutine_handle<promise_type>;

    ScopedTask() noexcept = default;
    explicit ScopedTask(handle_type handle) noexcept : handle_(handle) {}

    ScopedTask(const ScopedTask&) = delete;
    ScopedTask& operator=(const ScopedTask&) = delete;

    ScopedTask(ScopedTask&& other) noexcept
        : handle_(std::exchange(other.handle_, {})) {}

    ScopedTask& operator=(ScopedTask&& other) noexcept {
        if (this != &other) {
            if (handle_) {
                handle_.destroy();
            }
            handle_ = std::exchange(other.handle_, {});
        }
        return *this;
    }

    ~ScopedTask() {
        // Only destroys if never started. Once Start() transfers ownership,
        // the coroutine destroys itself in FinalAwaiter::await_suspend().
        if (handle_) {
            handle_.destroy();
        }
    }

    void Start(AsyncScope& scope) noexcept {
        assert(handle_ && "ScopedTask::Start called on empty handle");
        handle_type h = std::exchange(handle_, {});
        h.promise().scope_ = &scope;
        Trampoline::Resume(h);
    }

private:
    handle_type handle_{};
};

// Take `Task<void>` by value so it is move-constructed into the coroutine
// frame before `MakeScopedTask` returns (safe even when `Trampoline` defers
// initial resumption).
inline ScopedTask MakeScopedTask(Task<void> task) {
    co_await std::move(task);
}

}  // namespace detail

/// Non-blocking structured concurrency scope for launching `Task<void>` work
/// and asynchronously awaiting completion via `co_await scope.Join()`.
///
/// Lifetime contract: all spawned tasks must finish and `Join()` must complete
/// before destroying `AsyncScope` (asserted in Debug builds).
///
/// Concurrency contract: `Spawn()` is thread-safe and may be called
/// concurrently with other `Spawn()` calls or from inside spawned tasks.
/// At most one coroutine may await `Join()` at a time.
///
/// Exception contract: uncaught exceptions from spawned tasks do not call
/// `std::terminate()`. All remaining active tasks continue running to
/// completion; once the active count reaches zero, `Join()` rethrows the first
/// captured exception and clears it so the scope can be reused.
class AsyncScope {
public:
    AsyncScope() = default;

    ~AsyncScope() {
        assert(ActiveCount() == 0 && "AsyncScope destroyed with active tasks");
    }

    AsyncScope(const AsyncScope&) = delete;
    AsyncScope& operator=(const AsyncScope&) = delete;
    AsyncScope(AsyncScope&&) = delete;
    AsyncScope& operator=(AsyncScope&&) = delete;

    /// Launches `task` inside this scope.
    /// Throws `std::logic_error` if `task` is empty, moved-from, or done.
    void Spawn(Task<void>&& task);

    /// Returns a lazy `Task<void>` that suspends until all active tasks in
    /// this scope complete, then rethrows the first uncaught exception if any.
    [[nodiscard]] Task<void> Join();

    /// Returns the number of currently active (not yet destroyed) tasks.
    [[nodiscard]] std::size_t ActiveCount() const noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        return active_;
    }

private:
    friend struct detail::ScopedTask::promise_type::FinalAwaiter;

    class JoinAwaiter {
    public:
        explicit JoinAwaiter(AsyncScope& scope) noexcept : scope_(&scope) {}

        bool await_ready() const noexcept { return false; }

        bool await_suspend(std::coroutine_handle<> h) noexcept {
            std::lock_guard<std::mutex> lock(scope_->mu_);
            if (scope_->active_ == 0) {
                return false;
            }
            assert(!scope_->waiter_ &&
                   "Only one coroutine may Join() an AsyncScope at a time");
            scope_->waiter_ = h;
            return true;
        }

        void await_resume() {
            std::exception_ptr error;
            {
                std::lock_guard<std::mutex> lock(scope_->mu_);
                if (scope_->has_error_) {
                    scope_->has_error_ = false;
                    error = std::exchange(scope_->first_error_, nullptr);
                }
            }
            if (error) {
                std::rethrow_exception(std::move(error));
            }
        }

    private:
        AsyncScope* scope_;
    };

    std::coroutine_handle<> OnTaskComplete(std::exception_ptr ex) noexcept {
        std::coroutine_handle<> to_resume{};
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (ex && !has_error_) {
                has_error_ = true;
                first_error_ = std::move(ex);
            }
            assert(active_ > 0 && "AsyncScope active count underflow");
            --active_;
            if (active_ == 0 && waiter_) {
                to_resume = std::exchange(waiter_, {});
            }
        }
        return to_resume;
    }

    mutable std::mutex mu_;
    std::size_t active_ = 0;
    std::coroutine_handle<> waiter_{};
    bool has_error_ = false;
    std::exception_ptr first_error_{};
};

inline void AsyncScope::Spawn(Task<void>&& task) {
    if (!task.valid() || task.done()) {
        throw std::logic_error(
            "Cannot Spawn an empty, moved-from, or completed Task");
    }

    {
        std::lock_guard<std::mutex> lock(mu_);
        ++active_;
    }

    detail::ScopedTask scoped;
    try {
        scoped = detail::MakeScopedTask(std::move(task));
    } catch (...) {
        // Frame allocation failed before the coroutine started; roll back
        // the active count and wake any waiter if needed.
        if (auto to_resume = OnTaskComplete(nullptr)) {
            detail::Trampoline::Resume(to_resume);
        }
        throw;
    }

    scoped.Start(*this);
}

inline Task<void> AsyncScope::Join() {
    co_await JoinAwaiter{*this};
}

namespace detail {

inline std::coroutine_handle<>
ScopedTask::promise_type::FinalAwaiter::await_suspend(
    std::coroutine_handle<promise_type> h) const noexcept {
    // Capture everything needed from the coroutine frame BEFORE destroying it.
    AsyncScope* scope = h.promise().scope_;
    std::exception_ptr ex = std::exchange(h.promise().exception_, nullptr);
    assert(scope != nullptr &&
           "ScopedTask completed without an attached AsyncScope");

    // Destroy the coroutine frame BEFORE decrementing the active count and
    // potentially waking Join(). Once active_ reaches zero, the waiter may
    // immediately destroy AsyncScope or exit the process.
    h.destroy();

    // Never touch `h`, `h.promise()`, or `this` after `h.destroy()`.
    std::coroutine_handle<> to_resume = scope->OnTaskComplete(std::move(ex));
    return Trampoline::Transfer(to_resume);
}

}  // namespace detail

}  // namespace te::coro
