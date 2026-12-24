#include "te/coro/task.h"

#include <coroutine>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace {

using te::coro::Task;
using te::coro::detail::Trampoline;
using FinalAwaiter = te::coro::detail::TaskPromiseBase::FinalAwaiter;

// Compile-time noexcept contract checks for symmetric transfer / trampoline.
static_assert(noexcept(Trampoline::Transfer(std::coroutine_handle<>{})));
static_assert(noexcept(std::declval<const FinalAwaiter&>().await_ready()));
static_assert(
    noexcept(std::declval<const FinalAwaiter&>().await_suspend(
        std::declval<std::coroutine_handle<Task<int>::promise_type>>())));
static_assert(
    noexcept(std::declval<const FinalAwaiter&>().await_suspend(
        std::declval<std::coroutine_handle<Task<void>::promise_type>>())));
static_assert(noexcept(std::declval<const FinalAwaiter&>().await_resume()));
static_assert(
    noexcept(std::declval<Task<int>::Awaiter&>().await_suspend(
        std::declval<std::coroutine_handle<>>())));
static_assert(
    noexcept(std::declval<Task<void>::Awaiter&>().await_suspend(
        std::declval<std::coroutine_handle<>>())));

constexpr int kDeepChainDepth = TE_CORO_USE_TRAMPOLINE ? 10000 : 100000;
constexpr std::uintptr_t kMaxStackDriftBytes = 4096;

template <typename T>
struct TestRunner {
    struct promise_type {
        std::variant<std::monostate, T, std::exception_ptr> result{};

        TestRunner get_return_object() noexcept {
            return TestRunner{
                std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() noexcept { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        void return_value(T value) noexcept(
            std::is_nothrow_move_constructible_v<T>) {
            result.template emplace<1>(std::move(value));
        }
        void unhandled_exception() noexcept {
            result.template emplace<2>(std::current_exception());
        }
    };

    explicit TestRunner(std::coroutine_handle<promise_type> h) noexcept
        : handle(h) {}
    TestRunner(const TestRunner&) = delete;
    TestRunner& operator=(const TestRunner&) = delete;
    ~TestRunner() {
        if (handle) {
            handle.destroy();
        }
    }

    std::coroutine_handle<promise_type> handle;
};

template <>
struct TestRunner<void> {
    struct promise_type {
        std::exception_ptr exception{};

        TestRunner get_return_object() noexcept {
            return TestRunner{
                std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() noexcept { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {
            exception = std::current_exception();
        }
    };

    explicit TestRunner(std::coroutine_handle<promise_type> h) noexcept
        : handle(h) {}
    TestRunner(const TestRunner&) = delete;
    TestRunner& operator=(const TestRunner&) = delete;
    ~TestRunner() {
        if (handle) {
            handle.destroy();
        }
    }

    std::coroutine_handle<promise_type> handle;
};

template <typename T>
TestRunner<T> DriveTask(Task<T> task) {
    co_return co_await std::move(task);
}

TestRunner<void> DriveVoidTask(Task<void> task) {
    co_await std::move(task);
}

// Intentionally unaware of Trampoline: verifies that plain `handle.resume()`
// drivers also avoid stack overflow in Debug/ASan/TSan builds.
template <typename T>
T RunTaskPlainResume(Task<T>&& task) {
    auto runner = DriveTask(std::move(task));
    while (!runner.handle.done()) {
        runner.handle.resume();
    }
    if (runner.handle.promise().result.index() == 2) {
        std::rethrow_exception(
            std::move(std::get<2>(runner.handle.promise().result)));
    }
    return std::move(std::get<1>(runner.handle.promise().result));
}

void RunTaskPlainResume(Task<void>&& task) {
    auto runner = DriveVoidTask(std::move(task));
    while (!runner.handle.done()) {
        runner.handle.resume();
    }
    if (runner.handle.promise().exception) {
        std::rethrow_exception(runner.handle.promise().exception);
    }
}

template <typename T>
T RunTaskWithTrampolineHelper(Task<T>&& task) {
    auto runner = DriveTask(std::move(task));
    while (!runner.handle.done()) {
        Trampoline::Resume(runner.handle);
    }
    if (runner.handle.promise().result.index() == 2) {
        std::rethrow_exception(
            std::move(std::get<2>(runner.handle.promise().result)));
    }
    return std::move(std::get<1>(runner.handle.promise().result));
}

void RunTaskWithTrampolineHelper(Task<void>&& task) {
    auto runner = DriveVoidTask(std::move(task));
    while (!runner.handle.done()) {
        Trampoline::Resume(runner.handle);
    }
    if (runner.handle.promise().exception) {
        std::rethrow_exception(runner.handle.promise().exception);
    }
}

bool Check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "task_trampoline_test failed: %s\n", message);
        return false;
    }
    return true;
}

#if defined(__GNUC__) || defined(__clang__)
// Use the real hardware frame address so ASan's FakeStack (stack-use-after-
// return instrumentation) does not masquerade as call-stack growth.
__attribute__((noinline))
std::uintptr_t CurrentStackAddress() noexcept {
    return reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0));
}
#else
std::uintptr_t CurrentStackAddress() noexcept {
    volatile unsigned char marker = 0;
    return reinterpret_cast<std::uintptr_t>(&marker);
}
#endif

std::uintptr_t AbsDiff(std::uintptr_t a, std::uintptr_t b) noexcept {
    return a > b ? (a - b) : (b - a);
}

struct StackStats {
    int sample_high = 0;
    int sample_low = 0;
    std::uintptr_t down_high = 0;
    std::uintptr_t down_low = 0;
    std::uintptr_t up_low = 0;
    std::uintptr_t up_high = 0;
};

Task<int> DeepIntChain(int depth, StackStats* stats) {
    if (depth == stats->sample_high) {
        stats->down_high = CurrentStackAddress();
    } else if (depth == stats->sample_low) {
        stats->down_low = CurrentStackAddress();
    }

    if (depth == 0) {
        co_return 0;
    }
    const int child = co_await DeepIntChain(depth - 1, stats);

    if (depth == stats->sample_low) {
        stats->up_low = CurrentStackAddress();
    } else if (depth == stats->sample_high) {
        stats->up_high = CurrentStackAddress();
    }
    co_return child + 1;
}

Task<void> DeepVoidChain(int depth, int* counter, StackStats* stats) {
    if (depth == stats->sample_high) {
        stats->down_high = CurrentStackAddress();
    } else if (depth == stats->sample_low) {
        stats->down_low = CurrentStackAddress();
    }

    ++(*counter);
    if (depth == 0) {
        co_return;
    }
    co_await DeepVoidChain(depth - 1, counter, stats);

    if (depth == stats->sample_low) {
        stats->up_low = CurrentStackAddress();
    } else if (depth == stats->sample_high) {
        stats->up_high = CurrentStackAddress();
    }
}

Task<int> DeepIntThrowChain(int depth) {
    if (depth == 0) {
        throw std::runtime_error("deep_int_boom");
    }
    co_return (co_await DeepIntThrowChain(depth - 1)) + 1;
}

Task<void> DeepVoidThrowChain(int depth) {
    if (depth == 0) {
        throw std::logic_error("deep_void_boom");
    }
    co_await DeepVoidThrowChain(depth - 1);
}

Task<int> HoldTokenAndReturn(std::shared_ptr<int> token, int value) {
    (void)token;
    co_return value;
}

Task<int> HoldTokenAndThrow(std::shared_ptr<int> token) {
    (void)token;
    throw std::runtime_error("guard_throw");
    co_return 0;
}

Task<bool> TestImmediateFrameDestroyOnResume() {
    auto token = std::make_shared<int>(1);
    auto check = [&token](int value) {
        return value == 7 && token.use_count() == 1;
    };
    const bool ok_normal = check(co_await HoldTokenAndReturn(token, 7));
    if (!ok_normal) {
        co_return false;
    }

    bool caught = false;
    try {
        (void)(co_await HoldTokenAndThrow(token));
    } catch (const std::runtime_error& e) {
        caught = (std::string(e.what()) == "guard_throw") &&
                 (token.use_count() == 1);
    }
    co_return caught;
}

bool TestDeepIntChainAndStackDepth() {
    StackStats stats{};
    stats.sample_high = kDeepChainDepth - 10;
    stats.sample_low = 10;

    const int result =
        RunTaskPlainResume(DeepIntChain(kDeepChainDepth, &stats));
    if (!Check(result == kDeepChainDepth, "DeepIntChain sum mismatch")) {
        return false;
    }
    if (!Check(stats.down_high != 0 && stats.down_low != 0 &&
                   stats.up_low != 0 && stats.up_high != 0,
               "DeepIntChain stack samples were not captured")) {
        return false;
    }
    const auto down_drift = AbsDiff(stats.down_high, stats.down_low);
    const auto up_drift = AbsDiff(stats.up_high, stats.up_low);
    std::printf(
        "task_trampoline_test: mode=%s depth=%d int_down_drift=%zu "
        "int_up_drift=%zu\n",
        TE_CORO_USE_TRAMPOLINE ? "trampoline" : "symmetric_transfer",
        kDeepChainDepth, static_cast<size_t>(down_drift),
        static_cast<size_t>(up_drift));
    if (!Check(down_drift < kMaxStackDriftBytes,
               "DeepIntChain descent stack depth grew unexpectedly")) {
        return false;
    }
    if (!Check(up_drift < kMaxStackDriftBytes,
               "DeepIntChain unwind stack depth grew unexpectedly")) {
        return false;
    }
    return true;
}

bool TestDeepVoidChainAndStackDepth() {
    StackStats stats{};
    stats.sample_high = kDeepChainDepth - 10;
    stats.sample_low = 10;
    int counter = 0;

    RunTaskPlainResume(DeepVoidChain(kDeepChainDepth, &counter, &stats));
    if (!Check(counter == kDeepChainDepth + 1,
               "DeepVoidChain counter mismatch")) {
        return false;
    }
    if (!Check(stats.down_high != 0 && stats.down_low != 0 &&
                   stats.up_low != 0 && stats.up_high != 0,
               "DeepVoidChain stack samples were not captured")) {
        return false;
    }
    const auto down_drift = AbsDiff(stats.down_high, stats.down_low);
    const auto up_drift = AbsDiff(stats.up_high, stats.up_low);
    if (!Check(down_drift < kMaxStackDriftBytes,
               "DeepVoidChain descent stack depth grew unexpectedly")) {
        return false;
    }
    if (!Check(up_drift < kMaxStackDriftBytes,
               "DeepVoidChain unwind stack depth grew unexpectedly")) {
        return false;
    }
    return true;
}

bool TestDeepExceptionPropagation() {
    bool caught_int = false;
    try {
        (void)RunTaskPlainResume(DeepIntThrowChain(kDeepChainDepth));
    } catch (const std::runtime_error& e) {
        caught_int = (std::string(e.what()) == "deep_int_boom");
    }
    if (!Check(caught_int,
               "DeepIntThrowChain did not propagate exception accurately")) {
        return false;
    }

    bool caught_void = false;
    try {
        RunTaskPlainResume(DeepVoidThrowChain(kDeepChainDepth));
    } catch (const std::logic_error& e) {
        caught_void = (std::string(e.what()) == "deep_void_boom");
    }
    if (!Check(caught_void,
               "DeepVoidThrowChain did not propagate exception accurately")) {
        return false;
    }
    return true;
}

bool TestTrampolineResumeHelper() {
    StackStats stats{};
    stats.sample_high = kDeepChainDepth - 10;
    stats.sample_low = 10;
    const int result =
        RunTaskWithTrampolineHelper(DeepIntChain(kDeepChainDepth, &stats));
    if (!Check(result == kDeepChainDepth,
               "Trampoline::Resume DeepIntChain sum mismatch")) {
        return false;
    }
    if (!Check(stats.down_high != 0 && stats.down_low != 0 &&
                   stats.up_low != 0 && stats.up_high != 0,
               "Trampoline::Resume stack samples were not captured")) {
        return false;
    }
    if (!Check(AbsDiff(stats.down_high, stats.down_low) < kMaxStackDriftBytes,
               "Trampoline::Resume descent stack drift exceeded bound")) {
        return false;
    }
    return Check(AbsDiff(stats.up_high, stats.up_low) < kMaxStackDriftBytes,
                 "Trampoline::Resume unwind stack drift exceeded bound");
}

Task<void> IncrementOnResume(int* count) {
    ++(*count);
    co_return;
}

bool TestTrampolineQueueBacklogAndOverflow() {
    // Enqueue 80 suspended tasks (> ThreadState::kCapacity == 64) from inside
    // a single Trampoline-driven coroutine frame to exercise both the ring
    // buffer backlog and the overflow fallback path.
    constexpr int kFanout = 80;
    int completed = 0;
    std::vector<Task<void>::Awaiter> awaiters;
    awaiters.reserve(kFanout);
    for (int i = 0; i < kFanout; ++i) {
        awaiters.push_back(IncrementOnResume(&completed).operator co_await());
    }

    auto driver = [&]() -> Task<void> {
        struct FanoutAwaiter {
            std::vector<Task<void>::Awaiter>* awaiters;
            bool await_ready() const noexcept { return false; }
            void await_suspend(std::coroutine_handle<> self) noexcept {
                for (auto& awaiter : *awaiters) {
                    auto next = awaiter.await_suspend(std::noop_coroutine());
                    if (next && next != std::noop_coroutine()) {
                        next.resume();
                    }
                }
                Trampoline::Transfer(self);
            }
            void await_resume() const noexcept {}
        };
        co_await FanoutAwaiter{&awaiters};
    };

    RunTaskWithTrampolineHelper(driver());
    for (auto& awaiter : awaiters) {
        awaiter.await_resume();
    }
    return Check(completed == kFanout,
                 "Trampoline backlog/overflow dropped a task");
}

}  // namespace

int main() {
    if (!TestDeepIntChainAndStackDepth()) {
        return 1;
    }
    if (!TestDeepVoidChainAndStackDepth()) {
        return 1;
    }
    if (!TestDeepExceptionPropagation()) {
        return 1;
    }
    if (!TestTrampolineResumeHelper()) {
        return 1;
    }
    if (!TestTrampolineQueueBacklogAndOverflow()) {
        return 1;
    }
    if (!Check(RunTaskPlainResume(TestImmediateFrameDestroyOnResume()),
               "Awaiter frame was not destroyed immediately in await_resume")) {
        return 1;
    }
    return 0;
}
