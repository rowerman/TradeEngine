#include "te/coro/async_scope.h"
#include "te/coro/callback_awaiter.h"
#include "te/coro/sync_wait.h"
#include "te/coro/thread_pool_executor.h"

#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using te::coro::AsyncScope;
using te::coro::Callback;
using te::coro::FromCallback;
using te::coro::SwitchTo;
using te::coro::SyncWait;
using te::coro::Task;
using te::coro::ThreadPoolExecutor;

// Compile-time checks for AsyncScope API and ScopedTask noexcept contract.
static_assert(!std::is_copy_constructible_v<AsyncScope>);
static_assert(!std::is_copy_assignable_v<AsyncScope>);
static_assert(!std::is_move_constructible_v<AsyncScope>);
static_assert(!std::is_move_assignable_v<AsyncScope>);
static_assert(std::is_same_v<decltype(std::declval<AsyncScope&>().Join()),
                             Task<void>>);

using ScopedFinalAwaiter = te::coro::detail::ScopedTask::promise_type::FinalAwaiter;
static_assert(noexcept(std::declval<const ScopedFinalAwaiter&>().await_ready()));
static_assert(noexcept(std::declval<const ScopedFinalAwaiter&>().await_suspend(
    std::declval<
        std::coroutine_handle<te::coro::detail::ScopedTask::promise_type>>())));
static_assert(noexcept(std::declval<const ScopedFinalAwaiter&>().await_resume()));
static_assert(noexcept(
    std::declval<te::coro::detail::ScopedTask::promise_type&>()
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

struct CustomScopeError : std::runtime_error {
    int id;
    CustomScopeError(const std::string& msg, int error_id)
        : std::runtime_error(msg), id(error_id) {}
};

Task<void> IncrementSync(std::atomic<int>& counter) {
    counter.fetch_add(1, std::memory_order_relaxed);
    co_return;
}

Task<void> NestedChain(int depth, std::atomic<int>& counter) {
    if (depth == 0) {
        counter.fetch_add(1, std::memory_order_relaxed);
        co_return;
    }
    // Keep locals alive across co_await to exercise frame lifetime under ASan.
    int before = depth;
    co_await NestedChain(depth - 1, counter);
    if (before != depth) {
        throw std::runtime_error("Corrupted coroutine frame");
    }
}

Task<void> InnerSelfDestroyTask(std::atomic<int>& counter) {
    std::string payload = "frame-lifetime-check-payload";
    co_await NestedChain(5, counter);
    if (payload.size() != 28) {
        throw std::runtime_error("Corrupted string in coroutine frame");
    }
}

Task<void> AsyncIncrement(ThreadPoolExecutor& pool,
                          std::atomic<int>& counter) {
    co_await SwitchTo(pool);
    counter.fetch_add(1, std::memory_order_relaxed);
    co_await SwitchTo(pool);
    counter.fetch_add(1, std::memory_order_relaxed);
}

Task<void> ThrowError(int id, std::string msg) {
    throw CustomScopeError(std::move(msg), id);
    co_return;
}

Task<void> ThrowErrorAsync(ThreadPoolExecutor& pool, int id, std::string msg) {
    co_await SwitchTo(pool);
    throw CustomScopeError(std::move(msg), id);
}

bool TestEmptyScopeJoin() {
    AsyncScope scope;
    EXPECT_EQ(scope.ActiveCount(), 0U);
    SyncWait(scope.Join());
    EXPECT_EQ(scope.ActiveCount(), 0U);

    auto join_coro = [&]() -> Task<void> {
        co_await scope.Join();
    };
    SyncWait(join_coro());
    EXPECT_EQ(scope.ActiveCount(), 0U);
    return true;
}

bool TestSpawnInvalidTaskThrows() {
    AsyncScope scope;

    // Empty default-constructed Task<void>.
    bool caught_empty = false;
    try {
        Task<void> empty;
        scope.Spawn(std::move(empty));
    } catch (const std::logic_error&) {
        caught_empty = true;
    }
    EXPECT_TRUE(caught_empty);
    EXPECT_EQ(scope.ActiveCount(), 0U);

    // Moved-from Task<void>.
    bool caught_moved = false;
    std::atomic<int> counter{0};
    try {
        Task<void> t = IncrementSync(counter);
        Task<void> moved = std::move(t);
        scope.Spawn(std::move(t));
        // Consume `moved` cleanly so it isn't destroyed unused (fine either way).
        scope.Spawn(std::move(moved));
    } catch (const std::logic_error&) {
        caught_moved = true;
    }
    EXPECT_TRUE(caught_moved);
    EXPECT_EQ(counter.load(), 0);
    EXPECT_EQ(scope.ActiveCount(), 0U);

    // Scope remains completely usable after invalid Spawn attempts.
    scope.Spawn(IncrementSync(counter));
    SyncWait(scope.Join());
    EXPECT_EQ(counter.load(), 1);
    EXPECT_EQ(scope.ActiveCount(), 0U);
    return true;
}

bool TestSync1000Tasks() {
    AsyncScope scope;
    std::atomic<int> counter{0};

    constexpr int kCount = 1000;
    for (int i = 0; i < kCount; ++i) {
        scope.Spawn(IncrementSync(counter));
    }

    EXPECT_EQ(scope.ActiveCount(), 0U);
    EXPECT_EQ(counter.load(), kCount);
    SyncWait(scope.Join());
    EXPECT_EQ(scope.ActiveCount(), 0U);
    return true;
}

bool TestNestedCoAwaitSelfDestroy() {
    // Specifically verifies no ASan UAF at -O0 when a spawned coroutine
    // co_awaits nested child tasks and destroys itself in final_suspend().
    std::atomic<int> counter{0};

    // Case 1: spawned tasks directly run nested chains.
    {
        AsyncScope scope;
        for (int i = 0; i < 100; ++i) {
            scope.Spawn(InnerSelfDestroyTask(counter));
        }
        SyncWait(scope.Join());
        EXPECT_EQ(counter.load(), 100);
        EXPECT_EQ(scope.ActiveCount(), 0U);
    }

    // Case 2: parent coroutine co_awaits an inner AsyncScope that spawns
    // nested tasks and is destroyed immediately after Join() returns.
    auto outer = [&]() -> Task<void> {
        for (int round = 0; round < 50; ++round) {
            AsyncScope inner;
            inner.Spawn(NestedChain(10, counter));
            inner.Spawn(InnerSelfDestroyTask(counter));
            co_await inner.Join();
        }
    };
    SyncWait(outer());
    EXPECT_EQ(counter.load(), 100 + 50 * 2);

    // Case 3: deeper chain inside a single spawned task.
    {
        AsyncScope scope;
        std::atomic<int> deep_counter{0};
        scope.Spawn(NestedChain(200, deep_counter));
        SyncWait(scope.Join());
        EXPECT_EQ(deep_counter.load(), 1);
        EXPECT_EQ(scope.ActiveCount(), 0U);
    }
    return true;
}

bool TestNestedSpawnFromCoroutine() {
    // Exceeds Trampoline's 64-slot ring buffer so both the queued path and the
    // overflow fallback path execute cleanly inside an active Trampoline loop.
    constexpr int kCount = 200;
    std::atomic<int> counter{0};
    AsyncScope scope;

    auto spawner = [&]() -> Task<void> {
        for (int i = 0; i < kCount; ++i) {
            scope.Spawn(InnerSelfDestroyTask(counter));
        }
        co_await scope.Join();
    };
    SyncWait(spawner());
    EXPECT_EQ(counter.load(), kCount);
    EXPECT_EQ(scope.ActiveCount(), 0U);

    // Fan-out spawning from inside tasks running on ThreadPoolExecutor.
    ThreadPoolExecutor pool(4);
    std::atomic<int> fanout_count{0};
    constexpr int kParents = 40;
    constexpr int kChildrenPerParent = 10;

    auto fanout_child = [](ThreadPoolExecutor& p,
                           std::atomic<int>& count) -> Task<void> {
        co_await SwitchTo(p);
        count.fetch_add(1, std::memory_order_relaxed);
    };

    auto parent = [&](int /*idx*/) -> Task<void> {
        co_await SwitchTo(pool);
        for (int j = 0; j < kChildrenPerParent; ++j) {
            scope.Spawn(fanout_child(pool, fanout_count));
        }
        fanout_count.fetch_add(1, std::memory_order_relaxed);
    };

    for (int i = 0; i < kParents; ++i) {
        scope.Spawn(parent(i));
    }
    SyncWait(scope.Join());
    EXPECT_EQ(fanout_count.load(), kParents * (1 + kChildrenPerParent));
    EXPECT_EQ(scope.ActiveCount(), 0U);
    return true;
}

bool TestAsync1000TasksThreadPool() {
    ThreadPoolExecutor pool(4);
    AsyncScope scope;
    std::atomic<int> counter{0};

    constexpr int kCount = 1000;
    for (int i = 0; i < kCount; ++i) {
        scope.Spawn(AsyncIncrement(pool, counter));
    }

    SyncWait(scope.Join());
    EXPECT_EQ(counter.load(), kCount * 2);
    EXPECT_EQ(scope.ActiveCount(), 0U);
    return true;
}

bool TestJoinBeforeVsAfterCompletion() {
    // Order 1: task completes synchronously before Join() is called.
    {
        AsyncScope scope;
        std::atomic<int> done{0};
        auto sync_cb_task = [](std::atomic<int>& flag) -> Task<void> {
            co_await FromCallback<int>([](Callback<int> cb) { cb(42); });
            flag.store(1, std::memory_order_release);
        };
        scope.Spawn(sync_cb_task(done));
        EXPECT_EQ(done.load(std::memory_order_acquire), 1);
        EXPECT_EQ(scope.ActiveCount(), 0U);
        SyncWait(scope.Join());
        EXPECT_EQ(scope.ActiveCount(), 0U);
    }

    // Order 2: Join() suspends BEFORE the task finishes, then wakes when the
    // external callback fires on another thread.
    {
        AsyncScope scope;
        std::mutex cb_mu;
        Callback<void> stored_cb;
        std::atomic<bool> cb_ready{false};
        std::atomic<bool> task_finished{false};

        auto wait_cb_task = [](std::mutex& mu, Callback<void>& slot,
                               std::atomic<bool>& ready,
                               std::atomic<bool>& finished) -> Task<void> {
            co_await FromCallback<void>([&](Callback<void> cb) {
                {
                    std::lock_guard<std::mutex> lock(mu);
                    slot = std::move(cb);
                }
                ready.store(true, std::memory_order_release);
            });
            finished.store(true, std::memory_order_release);
        };
        scope.Spawn(wait_cb_task(cb_mu, stored_cb, cb_ready, task_finished));

        EXPECT_EQ(scope.ActiveCount(), 1U);

        std::atomic<bool> join_entered{false};
        std::atomic<bool> join_done{false};
        std::thread joiner([&]() {
            join_entered.store(true, std::memory_order_release);
            SyncWait(scope.Join());
            join_done.store(true, std::memory_order_release);
        });

        while (!cb_ready.load(std::memory_order_acquire) ||
               !join_entered.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        EXPECT_TRUE(!join_done.load(std::memory_order_acquire));

        Callback<void> cb_to_fire;
        {
            std::lock_guard<std::mutex> lock(cb_mu);
            cb_to_fire = std::move(stored_cb);
        }
        cb_to_fire();

        joiner.join();
        EXPECT_TRUE(join_done.load(std::memory_order_acquire));
        EXPECT_TRUE(task_finished.load(std::memory_order_acquire));
        EXPECT_EQ(scope.ActiveCount(), 0U);
    }

    // Tight race stress between OnTaskComplete() and JoinAwaiter::await_suspend().
    {
        ThreadPoolExecutor pool(4);
        AsyncScope scope;
        auto inc_on_pool = [](ThreadPoolExecutor& p,
                              std::atomic<int>& c) -> Task<void> {
            co_await SwitchTo(p);
            c.fetch_add(1, std::memory_order_relaxed);
        };
        for (int iter = 0; iter < 500; ++iter) {
            std::atomic<int> count{0};
            scope.Spawn(inc_on_pool(pool, count));
            SyncWait(scope.Join());
            EXPECT_EQ(count.load(), 1);
            EXPECT_EQ(scope.ActiveCount(), 0U);
        }
    }
    return true;
}

bool TestSingleAndMultipleExceptions() {
    // Single synchronous exception.
    {
        AsyncScope scope;
        scope.Spawn(ThrowError(7, "sync boom"));
        EXPECT_EQ(scope.ActiveCount(), 0U);

        bool caught = false;
        try {
            SyncWait(scope.Join());
        } catch (const CustomScopeError& e) {
            caught = (e.id == 7 && std::string(e.what()) == "sync boom");
        }
        EXPECT_TRUE(caught);
        EXPECT_EQ(scope.ActiveCount(), 0U);
    }

    // Single async exception on ThreadPoolExecutor.
    {
        ThreadPoolExecutor pool(4);
        AsyncScope scope;
        scope.Spawn(ThrowErrorAsync(pool, 99, "async boom"));

        bool caught = false;
        try {
            SyncWait(scope.Join());
        } catch (const CustomScopeError& e) {
            caught = (e.id == 99 && std::string(e.what()) == "async boom");
        }
        EXPECT_TRUE(caught);
        EXPECT_EQ(scope.ActiveCount(), 0U);
    }

    // Multiple concurrent throwing tasks + slow non-throwing tasks:
    // Join() must wait for ALL tasks to complete before rethrowing the first
    // captured exception, and must not call std::terminate().
    {
        ThreadPoolExecutor pool(4);
        AsyncScope scope;
        constexpr int kThrowers = 50;
        constexpr int kSlowOk = 50;
        std::atomic<int> throwers_ran{0};
        std::atomic<int> slow_ok_done{0};

        std::mutex gate_mu;
        std::vector<Callback<void>> gates;
        gates.reserve(kSlowOk);
        std::atomic<int> gates_registered{0};

        auto slow_task = [](std::mutex& mu, std::vector<Callback<void>>& g,
                            std::atomic<int>& reg, ThreadPoolExecutor& p,
                            std::atomic<int>& ok_done) -> Task<void> {
            co_await FromCallback<void>([&](Callback<void> cb) {
                {
                    std::lock_guard<std::mutex> lock(mu);
                    g.push_back(std::move(cb));
                }
                reg.fetch_add(1, std::memory_order_release);
            });
            co_await SwitchTo(p);
            ok_done.fetch_add(1, std::memory_order_relaxed);
        };
        for (int i = 0; i < kSlowOk; ++i) {
            scope.Spawn(
                slow_task(gate_mu, gates, gates_registered, pool, slow_ok_done));
        }

        while (gates_registered.load(std::memory_order_acquire) < kSlowOk) {
            std::this_thread::yield();
        }

        auto throwing_task = [](ThreadPoolExecutor& p,
                                std::atomic<int>& ran, int id) -> Task<void> {
            co_await SwitchTo(p);
            ran.fetch_add(1, std::memory_order_relaxed);
            throw CustomScopeError("multi-" + std::to_string(id), id);
        };
        for (int i = 0; i < kThrowers; ++i) {
            scope.Spawn(throwing_task(pool, throwers_ran, i));
        }

        std::atomic<bool> join_done{false};
        std::atomic<bool> caught_expected{false};
        std::thread joiner([&]() {
            try {
                SyncWait(scope.Join());
            } catch (const CustomScopeError& e) {
                if (e.id >= 0 && e.id < kThrowers) {
                    caught_expected.store(true, std::memory_order_release);
                }
            }
            join_done.store(true, std::memory_order_release);
        });

        // Wait until every throwing task has executed and thrown.
        while (throwers_ran.load(std::memory_order_acquire) < kThrowers) {
            std::this_thread::yield();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        // Join() must still be waiting for the kSlowOk tasks.
        EXPECT_TRUE(!join_done.load(std::memory_order_acquire));

        std::vector<Callback<void>> to_fire;
        {
            std::lock_guard<std::mutex> lock(gate_mu);
            to_fire.swap(gates);
        }
        for (auto& cb : to_fire) {
            cb();
        }

        joiner.join();
        EXPECT_TRUE(join_done.load(std::memory_order_acquire));
        EXPECT_TRUE(caught_expected.load(std::memory_order_acquire));
        EXPECT_EQ(slow_ok_done.load(std::memory_order_acquire), kSlowOk);
        EXPECT_EQ(scope.ActiveCount(), 0U);
    }
    return true;
}

bool TestScopeReuse() {
    ThreadPoolExecutor pool(4);
    AsyncScope scope;

    // Batch 1: normal async tasks.
    std::atomic<int> counter{0};
    for (int i = 0; i < 100; ++i) {
        scope.Spawn(AsyncIncrement(pool, counter));
    }
    SyncWait(scope.Join());
    EXPECT_EQ(counter.load(), 200);
    EXPECT_EQ(scope.ActiveCount(), 0U);

    // Batch 2: failing task.
    scope.Spawn(ThrowErrorAsync(pool, 123, "batch2 fail"));
    bool caught = false;
    try {
        SyncWait(scope.Join());
    } catch (const CustomScopeError& e) {
        caught = (e.id == 123);
    }
    EXPECT_TRUE(caught);
    EXPECT_EQ(scope.ActiveCount(), 0U);

    // Batch 3: exception must have been cleared; subsequent Join() succeeds.
    for (int i = 0; i < 50; ++i) {
        scope.Spawn(AsyncIncrement(pool, counter));
    }
    SyncWait(scope.Join());
    EXPECT_EQ(counter.load(), 300);
    EXPECT_EQ(scope.ActiveCount(), 0U);

    // Batch 4: empty Join().
    SyncWait(scope.Join());
    EXPECT_EQ(scope.ActiveCount(), 0U);
    return true;
}

bool TestDestroyImmediatelyAfterJoinWakes() {
    // Allocate AsyncScope on the heap so ASan catches any UAF if
    // ScopedTask::FinalAwaiter accesses AsyncScope or its own destroyed frame
    // after waking Join().
    ThreadPoolExecutor pool(4);
    for (int i = 0; i < 200; ++i) {
        auto scope = std::make_unique<AsyncScope>();
        std::atomic<int> done{0};
        auto inc_on_pool = [](ThreadPoolExecutor& p,
                              std::atomic<int>& c) -> Task<void> {
            co_await SwitchTo(p);
            c.fetch_add(1, std::memory_order_relaxed);
        };
        for (int j = 0; j < 8; ++j) {
            scope->Spawn(inc_on_pool(pool, done));
        }
        SyncWait(scope->Join());
        EXPECT_EQ(done.load(), 8);
        scope.reset();
    }
    return true;
}

}  // namespace

int main() {
    struct TestCase {
        const char* name;
        bool (*fn)();
    };

    const TestCase cases[] = {
        {"EmptyScopeJoin", TestEmptyScopeJoin},
        {"SpawnInvalidTaskThrows", TestSpawnInvalidTaskThrows},
        {"Sync1000Tasks", TestSync1000Tasks},
        {"NestedCoAwaitSelfDestroy", TestNestedCoAwaitSelfDestroy},
        {"NestedSpawnFromCoroutine", TestNestedSpawnFromCoroutine},
        {"Async1000TasksThreadPool", TestAsync1000TasksThreadPool},
        {"JoinBeforeVsAfterCompletion", TestJoinBeforeVsAfterCompletion},
        {"SingleAndMultipleExceptions", TestSingleAndMultipleExceptions},
        {"ScopeReuse", TestScopeReuse},
        {"DestroyImmediatelyAfterJoinWakes",
         TestDestroyImmediatelyAfterJoinWakes},
    };

    int failed = 0;
    for (const auto& tc : cases) {
        if (tc.fn()) {
            std::printf("[PASS] %s\n", tc.name);
        } else {
            std::fprintf(stderr, "[FAIL] %s\n", tc.name);
            ++failed;
        }
    }

    if (failed != 0) {
        std::fprintf(stderr, "%d test(s) failed\n", failed);
        return 1;
    }
    std::printf("All %zu AsyncScope tests passed\n",
                sizeof(cases) / sizeof(cases[0]));
    return 0;
}
