#include "te/coro/version.h"
#include "te/net/version.h"
#include "te/rpc/version.h"

#include <coroutine>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

struct CoroutineProbe {
    struct promise_type {
        int value = 0;

        CoroutineProbe get_return_object() noexcept {
            return CoroutineProbe{
                std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() noexcept { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        void return_value(int result) noexcept { value = result; }
        void unhandled_exception() noexcept { std::abort(); }
    };

    explicit CoroutineProbe(std::coroutine_handle<promise_type> coroutine) noexcept
        : handle(coroutine) {}
    CoroutineProbe(const CoroutineProbe&) = delete;
    CoroutineProbe& operator=(const CoroutineProbe&) = delete;
    ~CoroutineProbe() {
        if (handle) {
            handle.destroy();
        }
    }

    std::coroutine_handle<promise_type> handle;
};

CoroutineProbe RunProbe(int* step) {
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

bool CheckVersion(const char* version, const char* expected, const char* message) {
    return Check(version != nullptr && std::strcmp(version, expected) == 0, message);
}

}  // namespace

int main() {
    if (!CheckVersion(te::rpc::Version(), te::rpc::kVersionString, "rpc version mismatch") ||
        !CheckVersion(te::net::Version(), te::net::kVersionString, "net linkage mismatch") ||
        !CheckVersion(te::coro::Version(), te::coro::kVersionString, "coro linkage mismatch")) {
        return 1;
    }

    int step = 0;
    CoroutineProbe probe = RunProbe(&step);
    if (!Check(static_cast<bool>(probe.handle), "coroutine handle is empty") ||
        !Check(step == 0, "coroutine should start lazily")) {
        return 1;
    }

    probe.handle.resume();
    if (!Check(step == 1 && !probe.handle.done(), "coroutine first resume failed")) {
        return 1;
    }

    probe.handle.resume();
    if (!Check(step == 2 && probe.handle.done(), "coroutine second resume failed") ||
        !Check(probe.handle.promise().value == 42, "coroutine value mismatch")) {
        return 1;
    }

    return 0;
}
