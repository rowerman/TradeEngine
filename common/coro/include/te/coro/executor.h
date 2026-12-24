#pragma once

#include <coroutine>
#include <functional>

namespace te::coro {

// Minimal scheduler abstraction for posting work and resuming suspended
// coroutines without coupling callers to a specific runtime or event loop.
class Executor {
public:
    virtual ~Executor() = default;

    // Schedule `task` for execution.
    //
    // Exception guarantee: implementations must provide the strong exception
    // guarantee — either `task` is successfully accepted/enqueued, or an
    // exception is thrown and `task` was not enqueued (no partial state
    // change). An empty `std::function<void()>` should be treated as a no-op.
    virtual void Post(std::function<void()> task) = 0;

    // Schedule resumption of a suspended coroutine handle.
    //
    // Null handles, `std::noop_coroutine()`, and already-completed handles
    // (`done() == true`) are silently ignored without invoking `Post`.
    virtual void Resume(std::coroutine_handle<> h) {
        if (!h || h == std::noop_coroutine() || h.done()) {
            return;
        }
        Post([h]() mutable { h.resume(); });
    }
};

// Awaiter returned by `SwitchTo(Executor&)` that always suspends and
// reschedules the awaiting coroutine onto the target executor.
class SwitchToAwaiter {
public:
    explicit SwitchToAwaiter(Executor& exec) noexcept : exec_(&exec) {}

    bool await_ready() const noexcept { return false; }

    // If `exec_->Resume(h)` (e.g., `Post`) throws before enqueueing `h`,
    // C++20 resumes the coroutine and rethrows the exception at the
    // `co_await SwitchTo(exec)` expression (allowing `try`/`catch` inside
    // the coroutine or propagation via `unhandled_exception()`).
    void await_suspend(std::coroutine_handle<> h) const { exec_->Resume(h); }

    void await_resume() const noexcept {}

private:
    Executor* exec_;
};

// Suspend the current coroutine and resume it on `exec`.
[[nodiscard]] inline SwitchToAwaiter SwitchTo(Executor& exec) noexcept {
    return SwitchToAwaiter{exec};
}

}  // namespace te::coro
