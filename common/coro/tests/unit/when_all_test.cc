#include "te/coro/sync_wait.h"
#include "te/coro/thread_pool_executor.h"
#include "te/coro/when_all.h"

#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace {

using te::coro::SwitchTo;
using te::coro::SyncWait;
using te::coro::Task;
using te::coro::ThreadPoolExecutor;
using te::coro::VoidResult;
using te::coro::WhenAll;
using te::coro::WhenAllResultT;

// Compile-time checks for result mappings and noexcept contracts.
static_assert(std::is_same_v<WhenAllResultT<void>, VoidResult>);
static_assert(std::is_same_v<WhenAllResultT<int>, int>);
static_assert(std::is_same_v<WhenAllResultT<int&>, std::reference_wrapper<int>>);
static_assert(std::is_same_v<WhenAllResultT<const int&>,
                             std::reference_wrapper<const int>>);
static_assert(std::is_same_v<decltype(WhenAll()), Task<std::tuple<>>>);
static_assert(
    std::is_same_v<decltype(WhenAll(std::declval<std::vector<Task<void>>>())),
                   Task<void>>);
static_assert(
    std::is_same_v<decltype(WhenAll(std::declval<std::vector<Task<int>>>())),
                   Task<std::vector<int>>>);
static_assert(
    std::is_same_v<decltype(WhenAll(std::declval<std::vector<Task<int&>>>())),
                   Task<std::vector<std::reference_wrapper<int>>>>);
static_assert(std::is_same_v<
              decltype(WhenAll(std::declval<Task<int>>(),
                               std::declval<Task<void>>(),
                               std::declval<Task<int&>>(),
                               std::declval<Task<const int&>>())),
              Task<std::tuple<int, VoidResult, std::reference_wrapper<int>,
                              std::reference_wrapper<const int>>>>);

using ChildFinalAwaiter =
    te::coro::detail::WhenAllChildTask::promise_type::FinalAwaiter;
static_assert(noexcept(std::declval<const ChildFinalAwaiter&>().await_ready()));
static_assert(noexcept(std::declval<const ChildFinalAwaiter&>().await_suspend(
    std::declval<std::coroutine_handle<
        te::coro::detail::WhenAllChildTask::promise_type>>())));
static_assert(noexcept(std::declval<const ChildFinalAwaiter&>().await_resume()));
static_assert(noexcept(
    std::declval<te::coro::detail::WhenAllChildTask::promise_type&>()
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

struct WhenAllTestError : std::runtime_error {
    int id;
    WhenAllTestError(int error_id, const std::string& msg)
        : std::runtime_error(msg), id(error_id) {}
};

struct NonDefaultValue {
    int value;
    explicit NonDefaultValue(int v) : value(v) {}
    NonDefaultValue(const NonDefaultValue&) = delete;
    NonDefaultValue& operator=(const NonDefaultValue&) = delete;
    NonDefaultValue(NonDefaultValue&&) noexcept = default;
    NonDefaultValue& operator=(NonDefaultValue&&) noexcept = default;
};

Task<int> ReturnInt(int x) { co_return x; }

Task<void> DoVoidWork(std::atomic<int>& counter) {
    counter.fetch_add(1, std::memory_order_relaxed);
    co_return;
}

Task<int&> ReturnRef(int& x) { co_return x; }

Task<const int&> ReturnConstRef(const int& x) { co_return x; }

Task<std::unique_ptr<int>> ReturnUniquePtr(int x) {
    co_return std::make_unique<int>(x);
}

Task<std::exception_ptr> ReturnExceptionPtr(std::string msg) {
    co_return std::make_exception_ptr(std::runtime_error(msg));
}

Task<std::monostate> ReturnMonostate() { co_return std::monostate{}; }

Task<NonDefaultValue> ReturnNonDefault(int x) {
    co_return NonDefaultValue{x};
}

Task<int> ReturnIntAsync(ThreadPoolExecutor& pool, int x) {
    co_await SwitchTo(pool);
    co_return x;
}

Task<void> VoidAsync(ThreadPoolExecutor& pool, std::atomic<int>& counter) {
    co_await SwitchTo(pool);
    counter.fetch_add(1, std::memory_order_relaxed);
}

Task<int> ThrowFast(int id, std::string msg) {
    throw WhenAllTestError(id, msg);
    co_return 0;
}

Task<void> ThrowVoidFast(int id, std::string msg) {
    throw WhenAllTestError(id, msg);
    co_return;
}

Task<int> SlowSuccess(ThreadPoolExecutor& pool, int sleep_ms, int value,
                      std::atomic<int>& completed) {
    co_await SwitchTo(pool);
    std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
    completed.fetch_add(1, std::memory_order_release);
    co_return value;
}

Task<int> SlowThrow(ThreadPoolExecutor& pool, int sleep_ms, int id,
                    std::atomic<int>& completed) {
    co_await SwitchTo(pool);
    std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
    completed.fetch_add(1, std::memory_order_release);
    throw WhenAllTestError(id, "slow error");
    co_return 0;
}

Task<int> MarkStartedAndReturn(std::atomic<bool>& started, int value) {
    started.store(true, std::memory_order_relaxed);
    co_return value;
}

bool TestZeroArg() {
    auto empty = SyncWait(WhenAll());
    static_assert(std::is_same_v<decltype(empty), std::tuple<>>);
    EXPECT_EQ(std::tuple_size_v<decltype(empty)>, 0U);
    return true;
}

bool TestHeterogeneousAllTypes() {
    std::atomic<int> void_ran{0};
    int target = 10;
    const int const_target = 99;

    auto combined = WhenAll(
        ReturnInt(42), DoVoidWork(void_ran), ReturnRef(target),
        ReturnConstRef(const_target), ReturnUniquePtr(77),
        ReturnExceptionPtr("payload-exception"), ReturnMonostate(),
        ReturnNonDefault(123));

    auto [i, v, ref, cref, ptr, ex_ptr, mono, nd] =
        SyncWait(std::move(combined));

    (void)v;
    (void)mono;
    EXPECT_EQ(i, 42);
    EXPECT_EQ(void_ran.load(std::memory_order_relaxed), 1);

    ref.get() = 55;
    EXPECT_EQ(target, 55);
    EXPECT_EQ(&cref.get(), &const_target);
    EXPECT_EQ(cref.get(), 99);

    EXPECT_TRUE(ptr != nullptr);
    EXPECT_EQ(*ptr, 77);

    // Returned std::exception_ptr must be stored as a value, not rethrown.
    EXPECT_TRUE(static_cast<bool>(ex_ptr));
    bool saw_payload = false;
    try {
        std::rethrow_exception(ex_ptr);
    } catch (const std::runtime_error& err) {
        saw_payload = (std::string(err.what()) == "payload-exception");
    }
    EXPECT_TRUE(saw_payload);

    EXPECT_EQ(nd.value, 123);
    return true;
}

bool TestNestedWhenAll() {
    auto outer = []() -> Task<int> {
        auto [left, right] = co_await WhenAll(
            WhenAll(ReturnInt(10), ReturnInt(20)),
            WhenAll(ReturnInt(30), ReturnInt(40)));
        co_return std::get<0>(left) + std::get<1>(left) +
            std::get<0>(right) + std::get<1>(right);
    };
    EXPECT_EQ(SyncWait(outer()), 100);
    return true;
}

bool TestHomogeneousVectors() {
    // Empty vector short-circuits.
    {
        auto res_int = SyncWait(WhenAll(std::vector<Task<int>>{}));
        EXPECT_TRUE(res_int.empty());

        SyncWait(WhenAll(std::vector<Task<void>>{}));

        auto res_ref = SyncWait(WhenAll(std::vector<Task<int&>>{}));
        EXPECT_TRUE(res_ref.empty());

        auto res_ptr =
            SyncWait(WhenAll(std::vector<Task<std::unique_ptr<int>>>{}));
        EXPECT_TRUE(res_ptr.empty());
    }

    // Values (int) preserve input order.
    {
        std::vector<Task<int>> tasks;
        for (int i = 0; i < 16; ++i) {
            tasks.push_back(ReturnInt(i * 3));
        }
        auto results = SyncWait(WhenAll(std::move(tasks)));
        EXPECT_EQ(results.size(), 16U);
        for (int i = 0; i < 16; ++i) {
            EXPECT_EQ(results[i], i * 3);
        }
    }

    // void specialization.
    {
        std::atomic<int> count{0};
        std::vector<Task<void>> tasks;
        for (int i = 0; i < 16; ++i) {
            tasks.push_back(DoVoidWork(count));
        }
        SyncWait(WhenAll(std::move(tasks)));
        EXPECT_EQ(count.load(std::memory_order_relaxed), 16);
    }

    // Reference specialization.
    {
        std::vector<int> backing = {1, 2, 3, 4};
        std::vector<Task<int&>> tasks;
        for (int& v : backing) {
            tasks.push_back(ReturnRef(v));
        }
        auto refs = SyncWait(WhenAll(std::move(tasks)));
        EXPECT_EQ(refs.size(), backing.size());
        for (std::size_t i = 0; i < refs.size(); ++i) {
            refs[i].get() *= 10;
            EXPECT_EQ(backing[i], static_cast<int>((i + 1) * 10));
        }
    }

    // Move-only unique_ptr.
    {
        std::vector<Task<std::unique_ptr<int>>> tasks;
        for (int i = 0; i < 8; ++i) {
            tasks.push_back(ReturnUniquePtr(i + 100));
        }
        auto ptrs = SyncWait(WhenAll(std::move(tasks)));
        EXPECT_EQ(ptrs.size(), 8U);
        for (int i = 0; i < 8; ++i) {
            EXPECT_TRUE(ptrs[i] != nullptr);
            EXPECT_EQ(*ptrs[i], i + 100);
        }
    }

    // std::exception_ptr and std::monostate and non-default types as values.
    {
        std::vector<Task<std::exception_ptr>> ex_tasks;
        ex_tasks.push_back(ReturnExceptionPtr("e0"));
        ex_tasks.push_back(ReturnExceptionPtr("e1"));
        auto ex_results = SyncWait(WhenAll(std::move(ex_tasks)));
        EXPECT_EQ(ex_results.size(), 2U);
        for (const auto& ep : ex_results) {
            EXPECT_TRUE(static_cast<bool>(ep));
        }

        std::vector<Task<std::monostate>> mono_tasks;
        mono_tasks.push_back(ReturnMonostate());
        mono_tasks.push_back(ReturnMonostate());
        auto mono_results = SyncWait(WhenAll(std::move(mono_tasks)));
        EXPECT_EQ(mono_results.size(), 2U);

        std::vector<Task<NonDefaultValue>> nd_tasks;
        nd_tasks.push_back(ReturnNonDefault(5));
        nd_tasks.push_back(ReturnNonDefault(6));
        auto nd_results = SyncWait(WhenAll(std::move(nd_tasks)));
        EXPECT_EQ(nd_results.size(), 2U);
        EXPECT_EQ(nd_results[0].value, 5);
        EXPECT_EQ(nd_results[1].value, 6);
    }

    return true;
}

bool TestLargeSyncAndAsyncConcurrency() {
    constexpr int kCount = 200;

    // 200 synchronous tasks inside a coroutine (exercises Trampoline kCapacity
    // overflow fallback when already inside Trampoline::Transfer).
    auto sync_batch = []() -> Task<std::vector<int>> {
        std::vector<Task<int>> tasks;
        tasks.reserve(kCount);
        for (int i = 0; i < kCount; ++i) {
            tasks.push_back(ReturnInt(i));
        }
        co_return co_await WhenAll(std::move(tasks));
    };
    auto sync_results = SyncWait(sync_batch());
    EXPECT_EQ(sync_results.size(), static_cast<std::size_t>(kCount));
    for (int i = 0; i < kCount; ++i) {
        EXPECT_EQ(sync_results[i], i);
    }

    // 200 truly concurrent async tasks on ThreadPoolExecutor.
    ThreadPoolExecutor pool(4);
    {
        std::vector<Task<int>> tasks;
        tasks.reserve(kCount);
        for (int i = 0; i < kCount; ++i) {
            tasks.push_back(ReturnIntAsync(pool, i * 2 + 1));
        }
        auto results = SyncWait(WhenAll(std::move(tasks)));
        EXPECT_EQ(results.size(), static_cast<std::size_t>(kCount));
        for (int i = 0; i < kCount; ++i) {
            EXPECT_EQ(results[i], i * 2 + 1);
        }
    }

    // 200 truly concurrent void tasks on ThreadPoolExecutor.
    {
        std::atomic<int> counter{0};
        std::vector<Task<void>> tasks;
        tasks.reserve(kCount);
        for (int i = 0; i < kCount; ++i) {
            tasks.push_back(VoidAsync(pool, counter));
        }
        SyncWait(WhenAll(std::move(tasks)));
        EXPECT_EQ(counter.load(std::memory_order_relaxed), kCount);
    }

    pool.Stop();
    return true;
}

bool TestConcurrentExceptionsWaitForAllChildren() {
    ThreadPoolExecutor pool(4);

    // Heterogeneous: fast throw + slow success + slow throw.
    // All slow children must complete before WhenAll rethrows, and the first
    // error in input order (id=10) must be rethrown.
    {
        std::atomic<int> completed{0};
        bool caught = false;
        int caught_id = -1;
        try {
            (void)SyncWait(WhenAll(SlowSuccess(pool, 20, 1, completed),
                                   SlowThrow(pool, 15, 10, completed),
                                   ThrowFast(20, "fast error"),
                                   SlowSuccess(pool, 25, 2, completed)));
        } catch (const WhenAllTestError& err) {
            caught = true;
            caught_id = err.id;
        }
        EXPECT_TRUE(caught);
        EXPECT_EQ(caught_id, 10);
        EXPECT_EQ(completed.load(std::memory_order_acquire), 3);
    }

    // Homogeneous: multiple concurrent throws + slow children.
    {
        std::atomic<int> completed{0};
        std::vector<Task<int>> tasks;
        tasks.push_back(SlowSuccess(pool, 20, 0, completed));
        tasks.push_back(SlowThrow(pool, 15, 101, completed));
        tasks.push_back(ThrowFast(102, "fast-1"));
        tasks.push_back(SlowThrow(pool, 10, 103, completed));
        tasks.push_back(SlowSuccess(pool, 25, 4, completed));

        bool caught = false;
        int caught_id = -1;
        try {
            (void)SyncWait(WhenAll(std::move(tasks)));
        } catch (const WhenAllTestError& err) {
            caught = true;
            caught_id = err.id;
        }
        EXPECT_TRUE(caught);
        EXPECT_EQ(caught_id, 101);
        EXPECT_EQ(completed.load(std::memory_order_acquire), 4);
    }

    // Homogeneous void with exception.
    {
        std::atomic<int> completed{0};
        std::vector<Task<void>> tasks;
        tasks.push_back(VoidAsync(pool, completed));
        tasks.push_back(ThrowVoidFast(201, "void-fail"));
        tasks.push_back(VoidAsync(pool, completed));

        bool caught = false;
        int caught_id = -1;
        try {
            SyncWait(WhenAll(std::move(tasks)));
        } catch (const WhenAllTestError& err) {
            caught = true;
            caught_id = err.id;
        }
        EXPECT_TRUE(caught);
        EXPECT_EQ(caught_id, 201);
        EXPECT_EQ(completed.load(std::memory_order_acquire), 2);
    }

    pool.Stop();
    return true;
}

bool TestMixedSyncAsyncStress() {
    ThreadPoolExecutor pool(4);
    for (int iter = 0; iter < 200; ++iter) {
        std::vector<Task<int>> tasks;
        tasks.reserve(32);
        for (int i = 0; i < 32; ++i) {
            if (i % 2 == 0) {
                tasks.push_back(ReturnInt(i));
            } else {
                tasks.push_back(ReturnIntAsync(pool, i));
            }
        }
        auto results = SyncWait(WhenAll(std::move(tasks)));
        EXPECT_EQ(results.size(), 32U);
        for (int i = 0; i < 32; ++i) {
            EXPECT_EQ(results[i], i);
        }
    }
    pool.Stop();
    return true;
}

bool TestInvalidTaskValidation() {
    // Heterogeneous: empty task prevents valid sibling from starting.
    {
        std::atomic<bool> started{false};
        Task<int> empty;
        bool caught = false;
        try {
            auto t = WhenAll(MarkStartedAndReturn(started, 1), std::move(empty));
            (void)t;
        } catch (const std::logic_error&) {
            caught = true;
        }
        EXPECT_TRUE(caught);
        EXPECT_TRUE(!started.load(std::memory_order_relaxed));
    }

    // Heterogeneous: moved-from task rejected.
    {
        std::atomic<bool> started{false};
        Task<int> original = ReturnInt(5);
        Task<int> moved = std::move(original);
        (void)moved;
        bool caught = false;
        try {
            auto t =
                WhenAll(std::move(original), MarkStartedAndReturn(started, 2));
            (void)t;
        } catch (const std::logic_error&) {
            caught = true;
        }
        EXPECT_TRUE(caught);
        EXPECT_TRUE(!started.load(std::memory_order_relaxed));
    }

    // Homogeneous: empty task inside vector prevents valid tasks from starting.
    {
        std::atomic<bool> started{false};
        std::vector<Task<int>> tasks;
        tasks.push_back(MarkStartedAndReturn(started, 10));
        tasks.emplace_back();
        bool caught = false;
        try {
            auto t = WhenAll(std::move(tasks));
            (void)t;
        } catch (const std::logic_error&) {
            caught = true;
        }
        EXPECT_TRUE(caught);
        EXPECT_TRUE(!started.load(std::memory_order_relaxed));
    }

    // Unawaited valid WhenAll task destroys cleanly without leaks.
    {
        std::atomic<bool> started{false};
        auto unused =
            WhenAll(MarkStartedAndReturn(started, 1), ReturnInt(2));
        (void)unused;
        EXPECT_TRUE(!started.load(std::memory_order_relaxed));
    }

    return true;
}

}  // namespace

int main() {
    struct TestCase {
        const char* name;
        bool (*fn)();
    };

    const TestCase tests[] = {
        {"ZeroArg", TestZeroArg},
        {"HeterogeneousAllTypes", TestHeterogeneousAllTypes},
        {"NestedWhenAll", TestNestedWhenAll},
        {"HomogeneousVectors", TestHomogeneousVectors},
        {"LargeSyncAndAsyncConcurrency", TestLargeSyncAndAsyncConcurrency},
        {"ConcurrentExceptionsWaitForAllChildren",
         TestConcurrentExceptionsWaitForAllChildren},
        {"MixedSyncAsyncStress", TestMixedSyncAsyncStress},
        {"InvalidTaskValidation", TestInvalidTaskValidation},
    };

    for (const auto& test : tests) {
        if (!test.fn()) {
            std::fprintf(stderr, "Test failed: %s\n", test.name);
            return 1;
        }
    }

    std::printf("All %zu when_all tests passed.\n",
                sizeof(tests) / sizeof(tests[0]));
    return 0;
}
