#include "te/coro/sync_wait.h"

#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstdio>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>

namespace {

using te::coro::SyncWait;
using te::coro::Task;

// Compile-time checks for SyncWaitTask FinalAwaiter noexcept contract.
using SyncFinalAwaiter = te::coro::detail::SyncWaitPromiseBase::FinalAwaiter;
static_assert(noexcept(std::declval<const SyncFinalAwaiter&>().await_ready()));
static_assert(noexcept(std::declval<const SyncFinalAwaiter&>().await_suspend(
    std::declval<
        std::coroutine_handle<te::coro::detail::SyncWaitPromise<int>>>())));
static_assert(noexcept(std::declval<const SyncFinalAwaiter&>().await_resume()));
static_assert(
    noexcept(std::declval<te::coro::detail::SyncWaitPromise<int>&>()
                 .unhandled_exception()));
static_assert(
    noexcept(std::declval<te::coro::detail::SyncWaitPromise<void>&>()
                 .unhandled_exception()));
static_assert(
    noexcept(std::declval<te::coro::detail::SyncWaitPromise<int&>&>()
                 .unhandled_exception()));

#define EXPECT_TRUE(cond)                                                     \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,      \
                         #cond);                                              \
            return false;                                                     \
        }                                                                     \
    } while (0)

#define EXPECT_EQ(lhs, rhs) EXPECT_TRUE((lhs) == (rhs))

struct CustomError : std::runtime_error {
    int code;
    CustomError(const std::string& msg, int c)
        : std::runtime_error(msg), code(c) {}
};

struct NonCopyable {
    static inline std::atomic<int> copy_count{0};
    int value = 0;

    explicit NonCopyable(int v) : value(v) {}
    NonCopyable(const NonCopyable&) {
        ++copy_count;
        throw std::logic_error("Unexpected copy");
    }
    NonCopyable& operator=(const NonCopyable&) {
        ++copy_count;
        throw std::logic_error("Unexpected copy");
    }
    NonCopyable(NonCopyable&&) = default;
    NonCopyable& operator=(NonCopyable&&) = default;
};

struct NonDefaultConstructible {
    int value;
    explicit NonDefaultConstructible(int v) : value(v) {}
};

// Awaiter that resumes the suspended coroutine on a separate std::thread.
// `delay_us == 0` resumes immediately (maximizes race window with caller).
struct ResumeOnNewThread {
    std::thread* worker = nullptr;
    int delay_us = 0;

    bool await_ready() const noexcept { return false; }

    void await_suspend(std::coroutine_handle<> h) const {
        // Copy fields before spawning: the worker may call `h.resume()` and
        // destroy this awaiter's coroutine frame before `await_suspend` returns.
        std::thread* out = worker;
        int delay = delay_us;
        *out = std::thread([h, delay]() mutable {
            if (delay > 0) {
                std::this_thread::sleep_for(std::chrono::microseconds(delay));
            }
            h.resume();
        });
    }

    void await_resume() const noexcept {}
};

Task<int> ReturnInt(int v) { co_return v; }

Task<std::string> ReturnString(std::string s) { co_return std::move(s); }

Task<void> SetFlag(bool* flag) {
    *flag = true;
    co_return;
}

Task<int&> ReturnRef(int& target) { co_return target; }

Task<const int&> ReturnConstRef(const int& target) { co_return target; }

Task<NonCopyable&> ReturnNonCopyableRef(NonCopyable& target) {
    co_return target;
}

Task<std::unique_ptr<int>> ReturnUniquePtr(int v) {
    co_return std::make_unique<int>(v);
}

Task<NonDefaultConstructible> ReturnNonDefault(int v) {
    co_return NonDefaultConstructible{v};
}

Task<std::exception_ptr> ReturnExceptionPtrValue(const char* msg) {
    co_return std::make_exception_ptr(std::runtime_error(msg));
}

Task<std::monostate> ReturnMonostate() { co_return std::monostate{}; }

Task<int> ThrowInt(int code) {
    throw CustomError("int failure", code);
    co_return 0;
}

Task<void> ThrowVoid(int code) {
    throw CustomError("void failure", code);
    co_return;
}

Task<int&> ThrowRef(int& target, int code) {
    throw CustomError("ref failure", code);
    co_return target;
}

Task<int> CrossThreadInt(std::thread* worker, int delay_us, int value) {
    co_await ResumeOnNewThread{worker, delay_us};
    co_return value;
}

Task<void> CrossThreadVoid(std::thread* worker, int delay_us,
                           std::atomic<int>* marker) {
    co_await ResumeOnNewThread{worker, delay_us};
    marker->store(99, std::memory_order_release);
}

Task<int&> CrossThreadRef(std::thread* worker, int delay_us, int& target) {
    co_await ResumeOnNewThread{worker, delay_us};
    target += 10;
    co_return target;
}

Task<int> CrossThreadThrow(std::thread* worker, int delay_us, int code) {
    co_await ResumeOnNewThread{worker, delay_us};
    throw CustomError("cross-thread boom", code);
    co_return 0;
}

Task<int> DeepChain(int depth) {
    if (depth == 0) {
        co_return 1;
    }
    co_return 1 + co_await DeepChain(depth - 1);
}

bool TestBasicValues() {
    EXPECT_EQ(SyncWait(ReturnInt(42)), 42);
    EXPECT_EQ(SyncWait(ReturnString("hello coro")), "hello coro");

    bool ran = false;
    SyncWait(SetFlag(&ran));
    EXPECT_TRUE(ran);

    auto ndc = SyncWait(ReturnNonDefault(77));
    EXPECT_EQ(ndc.value, 77);
    return true;
}

bool TestReferences() {
    int x = 5;
    int& rx = SyncWait(ReturnRef(x));
    EXPECT_TRUE(&rx == &x);
    rx = 123;
    EXPECT_EQ(x, 123);

    auto const_ref_task = ReturnConstRef(x);
    const int& crx = SyncWait(std::move(const_ref_task));
    EXPECT_TRUE(&crx == &x);
    EXPECT_EQ(crx, 123);

    NonCopyable::copy_count.store(0);
    NonCopyable nc{10};
    NonCopyable& rnc = SyncWait(ReturnNonCopyableRef(nc));
    EXPECT_TRUE(&rnc == &nc);
    rnc.value = 55;
    EXPECT_EQ(nc.value, 55);
    EXPECT_EQ(NonCopyable::copy_count.load(), 0);
    return true;
}

bool TestMoveOnly() {
    auto ptr = SyncWait(ReturnUniquePtr(2026));
    EXPECT_TRUE(ptr != nullptr);
    EXPECT_EQ(*ptr, 2026);
    return true;
}

bool TestSpecialValueTypes() {
    auto ep = SyncWait(ReturnExceptionPtrValue("payload error"));
    EXPECT_TRUE(ep != nullptr);
    bool caught = false;
    try {
        std::rethrow_exception(ep);
    } catch (const std::runtime_error& e) {
        caught = (std::string(e.what()) == "payload error");
    }
    EXPECT_TRUE(caught);

    auto ms = SyncWait(ReturnMonostate());
    static_assert(std::is_same_v<decltype(ms), std::monostate>);
    EXPECT_TRUE(ms == std::monostate{});
    return true;
}

bool TestExceptions() {
    {
        bool caught = false;
        try {
            (void)SyncWait(ThrowInt(11));
        } catch (const CustomError& e) {
            caught = (e.code == 11 && std::string(e.what()) == "int failure");
        }
        EXPECT_TRUE(caught);
    }
    {
        bool caught = false;
        try {
            SyncWait(ThrowVoid(22));
        } catch (const CustomError& e) {
            caught = (e.code == 22 && std::string(e.what()) == "void failure");
        }
        EXPECT_TRUE(caught);
    }
    {
        int x = 0;
        bool caught = false;
        try {
            (void)SyncWait(ThrowRef(x, 33));
        } catch (const CustomError& e) {
            caught = (e.code == 33 && std::string(e.what()) == "ref failure");
        }
        EXPECT_TRUE(caught);
    }
    return true;
}

bool TestEmptyAndMovedFromTask() {
    {
        Task<int> empty;
        bool caught = false;
        try {
            (void)SyncWait(std::move(empty));
        } catch (const std::logic_error&) {
            caught = true;
        }
        EXPECT_TRUE(caught);
    }
    {
        Task<void> original = SetFlag(nullptr);
        Task<void> moved = std::move(original);
        bool caught = false;
        try {
            SyncWait(std::move(original));
        } catch (const std::logic_error&) {
            caught = true;
        }
        EXPECT_TRUE(caught);
        // `moved` was never started, so destroying it is safe.
    }
    {
        Task<int&> empty_ref;
        bool caught = false;
        try {
            (void)SyncWait(std::move(empty_ref));
        } catch (const std::logic_error&) {
            caught = true;
        }
        EXPECT_TRUE(caught);
    }
    return true;
}

bool TestCrossThreadResume() {
    for (int delay_us : {0, 200}) {
        {
            std::thread worker;
            int res = SyncWait(CrossThreadInt(&worker, delay_us, 777));
            worker.join();
            EXPECT_EQ(res, 777);
        }
        {
            std::thread worker;
            std::atomic<int> marker{0};
            SyncWait(CrossThreadVoid(&worker, delay_us, &marker));
            worker.join();
            EXPECT_EQ(marker.load(std::memory_order_acquire), 99);
        }
        {
            std::thread worker;
            int target = 5;
            int& ref = SyncWait(CrossThreadRef(&worker, delay_us, target));
            worker.join();
            EXPECT_TRUE(&ref == &target);
            EXPECT_EQ(target, 15);
        }
        {
            std::thread worker;
            bool caught = false;
            try {
                (void)SyncWait(CrossThreadThrow(&worker, delay_us, 44));
            } catch (const CustomError& e) {
                caught = (e.code == 44 &&
                          std::string(e.what()) == "cross-thread boom");
            }
            worker.join();
            EXPECT_TRUE(caught);
        }
    }
    return true;
}

bool TestCrossThreadStress() {
    constexpr int kIterations = 1000;
    for (int i = 0; i < kIterations; ++i) {
        std::thread worker;
        int val = SyncWait(CrossThreadInt(&worker, 0, i));
        worker.join();
        EXPECT_EQ(val, i);
    }
    return true;
}

bool TestDeepChain() {
    constexpr int kDepth = 5000;
    EXPECT_EQ(SyncWait(DeepChain(kDepth)), kDepth + 1);
    return true;
}

}  // namespace

int main() {
    struct TestCase {
        const char* name;
        bool (*fn)();
    };

    const TestCase tests[] = {
        {"BasicValues", TestBasicValues},
        {"References", TestReferences},
        {"MoveOnly", TestMoveOnly},
        {"SpecialValueTypes", TestSpecialValueTypes},
        {"Exceptions", TestExceptions},
        {"EmptyAndMovedFromTask", TestEmptyAndMovedFromTask},
        {"CrossThreadResume", TestCrossThreadResume},
        {"CrossThreadStress", TestCrossThreadStress},
        {"DeepChain", TestDeepChain},
    };

    int failed = 0;
    for (const auto& t : tests) {
        if (!t.fn()) {
            std::fprintf(stderr, "FAILED: %s\n", t.name);
            ++failed;
        } else {
            std::printf("PASSED: %s\n", t.name);
        }
    }
    return failed == 0 ? 0 : 1;
}
