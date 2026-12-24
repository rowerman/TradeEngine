#include "te/coro/version.h"

#include <coroutine>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

struct SmokeCoroutine {
    struct promise_type {
        int value = 0;

        SmokeCoroutine get_return_object() noexcept {
            return SmokeCoroutine{
                std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() noexcept { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        void return_value(int v) noexcept { value = v; }
        void unhandled_exception() noexcept { std::abort(); }
    };

    using handle_type = std::coroutine_handle<promise_type>;

    explicit SmokeCoroutine(handle_type h) noexcept : handle(h) {}
    SmokeCoroutine(const SmokeCoroutine&) = delete;
    SmokeCoroutine& operator=(const SmokeCoroutine&) = delete;
    SmokeCoroutine(SmokeCoroutine&& other) noexcept : handle(other.handle) {
        other.handle = {};
    }
    SmokeCoroutine& operator=(SmokeCoroutine&& other) noexcept {
        if (this != &other) {
            if (handle) {
                handle.destroy();
            }
            handle = other.handle;
            other.handle = {};
        }
        return *this;
    }
    ~SmokeCoroutine() {
        if (handle) {
            handle.destroy();
        }
    }

    handle_type handle;
};

SmokeCoroutine MakeSmokeCoroutine(int* step) {
    *step = 1;
    co_await std::suspend_always{};
    *step = 2;
    co_return 42;
}

bool Check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "smoke_test failed: %s\n", message);
        return false;
    }
    return true;
}

}  // namespace

int main() {
    if (!Check(te::coro::Version() != nullptr, "Version() returned nullptr")) {
        return 1;
    }
    if (!Check(std::strcmp(te::coro::Version(), te::coro::kVersionString) == 0,
               "Version() mismatch")) {
        return 1;
    }

    int step = 0;
    SmokeCoroutine coro = MakeSmokeCoroutine(&step);
    if (!Check(static_cast<bool>(coro.handle), "coroutine handle is empty")) {
        return 1;
    }
    if (!Check(!coro.handle.done(), "coroutine should be suspended initially")) {
        return 1;
    }
    if (!Check(step == 0, "coroutine should be lazy before first resume")) {
        return 1;
    }

    coro.handle.resume();
    if (!Check(step == 1, "coroutine did not run to first suspend point")) {
        return 1;
    }
    if (!Check(!coro.handle.done(), "coroutine should not be done at mid suspend")) {
        return 1;
    }

    coro.handle.resume();
    if (!Check(step == 2, "coroutine did not resume past suspend point")) {
        return 1;
    }
    if (!Check(coro.handle.done(), "coroutine should be done after co_return")) {
        return 1;
    }
    if (!Check(coro.handle.promise().value == 42, "coroutine return value mismatch")) {
        return 1;
    }

    return 0;
}
