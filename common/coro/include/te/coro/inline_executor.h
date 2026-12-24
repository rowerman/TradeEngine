#pragma once

#include <coroutine>
#include <functional>

#include "te/coro/executor.h"
#include "te/coro/task.h"

namespace te::coro {

// Executor that runs posted tasks and resumes coroutines synchronously on the
// caller's thread.
//
// Notes & contracts:
// - `Post()` invokes `task()` directly inline, so deeply nested or recursive
//   `Post()` chains can grow the call stack linearly and risk stack overflow.
//   Prefer an asynchronous executor (e.g., `ThreadPoolExecutor`) or an
//   explicit loop/trampoline for unbounded task chains.
// - `Resume()` delegates to `detail::Trampoline::Resume()`:
//   1. Coroutines resumed through `InlineExecutor::Resume()` must not let
//      exceptions escape `resume()` (`Task` guarantees this via
//      `unhandled_exception() noexcept`).
//   2. When `TE_CORO_USE_TRAMPOLINE == 1` (automatically on Debug/ASan/TSan
//      builds, or opt-in via `-DTE_CORO_USE_TRAMPOLINE=1`) and a trampoline
//      loop is already active on the current thread, `Resume()` enqueues the
//      handle to run on a subsequent iteration of that loop (deferring
//      execution rather than running immediately inline; if the fixed-size
//      queue is full, it falls back to direct `resume()`).
//   3. Under the default `-O2` configuration (`TE_CORO_USE_TRAMPOLINE == 0`),
//      repeated `co_await SwitchTo(inline_exec)` still grows the call stack
//      linearly because `SwitchToAwaiter::await_suspend` returns `void` and
//      cannot perform tail-call symmetric transfer.
class InlineExecutor final : public Executor {
public:
    void Post(std::function<void()> task) override {
        if (!task) {
            return;
        }
        task();
    }

    void Resume(std::coroutine_handle<> h) override {
        if (!h || h == std::noop_coroutine() || h.done()) {
            return;
        }
        detail::Trampoline::Resume(h);
    }
};

// Returns a process-wide stateless `InlineExecutor` instance.
inline InlineExecutor& GetInlineExecutor() noexcept {
    static InlineExecutor exec;
    return exec;
}

}  // namespace te::coro
