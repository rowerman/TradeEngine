#include "te/coro/async_event.h"
#include "te/coro/async_mutex.h"
#include "te/coro/async_scope.h"
#include "te/coro/sync_wait.h"
#include "te/coro/task.h"
#include "te/coro/thread_pool_executor.h"

#include <atomic>
#include <cstdint>
#include <coroutine>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using te::coro::AsyncEvent;
using te::coro::AsyncMutex;
using te::coro::AsyncScope;
using te::coro::SwitchTo;
using te::coro::SyncWait;
using te::coro::Task;
using te::coro::ThreadPoolExecutor;

using LockGuard = AsyncMutex::AsyncLockGuard;
using LockAwaiter = AsyncMutex::LockAwaiter;
using ScopedLockAwaiter = AsyncMutex::ScopedLockAwaiter;

// Compile-time checks for AsyncMutex, LockAwaiter, ScopedLockAwaiter, and guard.
static_assert(!std::is_copy_constructible_v<AsyncMutex>);
static_assert(!std::is_copy_assignable_v<AsyncMutex>);
static_assert(!std::is_move_constructible_v<AsyncMutex>);
static_assert(!std::is_move_assignable_v<AsyncMutex>);

static_assert(noexcept(AsyncMutex{}));
static_assert(noexcept(std::declval<AsyncMutex&>().TryLock()));
static_assert(noexcept(std::declval<AsyncMutex&>().Unlock()));
static_assert(noexcept(std::declval<AsyncMutex&>().ScopedLock()));
static_assert(noexcept(std::declval<AsyncMutex&>().LockAsync()));

static_assert(!std::is_copy_constructible_v<LockGuard>);
static_assert(!std::is_copy_assignable_v<LockGuard>);
static_assert(std::is_move_constructible_v<LockGuard>);
static_assert(std::is_move_assignable_v<LockGuard>);
static_assert(std::is_nothrow_move_constructible_v<LockGuard>);
static_assert(std::is_nothrow_move_assignable_v<LockGuard>);
static_assert(noexcept(std::declval<LockGuard&>().Unlock()));
static_assert(noexcept(std::declval<const LockGuard&>().OwnsLock()));

static_assert(!std::is_copy_constructible_v<LockAwaiter>);
static_assert(!std::is_copy_assignable_v<LockAwaiter>);
static_assert(!std::is_move_constructible_v<LockAwaiter>);
static_assert(!std::is_move_assignable_v<LockAwaiter>);
static_assert(noexcept(std::declval<const LockAwaiter&>().await_ready()));
static_assert(noexcept(std::declval<LockAwaiter&>().await_suspend(
    std::declval<std::coroutine_handle<>>())));
static_assert(noexcept(std::declval<const LockAwaiter&>().await_resume()));

static_assert(!std::is_copy_constructible_v<ScopedLockAwaiter>);
static_assert(!std::is_copy_assignable_v<ScopedLockAwaiter>);
static_assert(!std::is_move_constructible_v<ScopedLockAwaiter>);
static_assert(!std::is_move_assignable_v<ScopedLockAwaiter>);
static_assert(noexcept(std::declval<const ScopedLockAwaiter&>().await_ready()));
static_assert(noexcept(std::declval<ScopedLockAwaiter&>().await_suspend(
    std::declval<std::coroutine_handle<>>())));
static_assert(noexcept(std::declval<const ScopedLockAwaiter&>().await_resume()));
static_assert(std::is_same_v<
              decltype(std::declval<const ScopedLockAwaiter&>().await_resume()),
              LockGuard>);

#define EXPECT_TRUE(cond)                                                     \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::fprintf(stderr, "FAIL %s:%d: EXPECT_TRUE(%s)\n", __FILE__,   \
                         __LINE__, #cond);                                    \
            std::exit(1);                                                     \
        }                                                                     \
    } while (0)

#define EXPECT_FALSE(cond) EXPECT_TRUE(!(cond))

#define EXPECT_EQ(a, b)                                                       \
    do {                                                                      \
        auto _a = (a);                                                        \
        auto _b = (b);                                                        \
        if (!(_a == _b)) {                                                    \
            std::fprintf(stderr, "FAIL %s:%d: EXPECT_EQ(%s, %s)\n", __FILE__, \
                         __LINE__, #a, #b);                                   \
            std::exit(1);                                                     \
        }                                                                     \
    } while (0)

void TestTryLockAndUnlock() {
    AsyncMutex mutex;

    EXPECT_TRUE(mutex.TryLock());
    EXPECT_FALSE(mutex.TryLock());
    mutex.Unlock();

    EXPECT_TRUE(mutex.TryLock());
    EXPECT_FALSE(mutex.TryLock());
    mutex.Unlock();

    // Verify TryLock interacts correctly with ScopedLock.
    AsyncScope scope;
    AsyncEvent release;
    bool acquired = false;

    auto holder = [&]() -> Task<void> {
        auto guard = co_await mutex.ScopedLock();
        EXPECT_TRUE(guard.OwnsLock());
        acquired = true;
        co_await release;
    };

    scope.Spawn(holder());
    EXPECT_TRUE(acquired);
    EXPECT_FALSE(mutex.TryLock());

    release.Set();
    EXPECT_TRUE(mutex.TryLock());
    mutex.Unlock();

    SyncWait(scope.Join());
}

void TestUncontendedScopedLockDoesNotSuspend() {
    AsyncMutex mutex;
    AsyncEvent gate;
    AsyncScope scope;
    int stage = 0;

    auto coro = [&]() -> Task<void> {
        stage = 1;
        auto guard = co_await mutex.ScopedLock();
        EXPECT_TRUE(guard.OwnsLock());
        stage = 2;
        co_await gate;
        stage = 3;
    };

    scope.Spawn(coro());
    // Must have passed `co_await mutex.ScopedLock()` synchronously without
    // suspending on the uncontended fast path.
    EXPECT_EQ(stage, 2);
    EXPECT_FALSE(mutex.TryLock());

    gate.Set();
    EXPECT_EQ(stage, 3);
    EXPECT_TRUE(mutex.TryLock());
    mutex.Unlock();

    SyncWait(scope.Join());
}

void TestFifoOrdering() {
    AsyncMutex mutex;
    AsyncScope scope;
    AsyncEvent release_initial;
    AsyncEvent release_zero;
    std::vector<int> order;

    auto initial_holder = [&]() -> Task<void> {
        auto guard = co_await mutex.ScopedLock();
        co_await release_initial;
    };

    auto waiter = [&](int id, AsyncEvent* pause_event) -> Task<void> {
        auto guard = co_await mutex.ScopedLock();
        order.push_back(id);
        if (pause_event != nullptr) {
            co_await *pause_event;
        }
    };

    scope.Spawn(initial_holder());
    EXPECT_FALSE(mutex.TryLock());

    // Batch 1: queued into `state_` LIFO stack while initial_holder owns lock.
    scope.Spawn(waiter(0, &release_zero));
    for (int i = 1; i < 10; ++i) {
        scope.Spawn(waiter(i, nullptr));
    }
    EXPECT_TRUE(order.empty());

    // Releasing initial_holder reverses batch 1 into FIFO list `waiters_`,
    // wakes waiter 0, and leaves waiters 1..9 in `waiters_`.
    release_initial.Set();
    EXPECT_EQ(order.size(), 1u);
    EXPECT_EQ(order[0], 0);

    // Batch 2: enqueue while batch 1 (1..9) is still pending in `waiters_`.
    // Waiters 10..14 must wait behind 1..9 and then run in arrival order.
    for (int i = 10; i < 15; ++i) {
        scope.Spawn(waiter(i, nullptr));
    }
    EXPECT_EQ(order.size(), 1u);

    release_zero.Set();
    EXPECT_EQ(order.size(), 15u);
    for (int i = 0; i < 15; ++i) {
        EXPECT_EQ(order[static_cast<std::size_t>(i)], i);
    }

    EXPECT_TRUE(mutex.TryLock());
    mutex.Unlock();
    SyncWait(scope.Join());
}

void TestScopedLockGuardRAII() {
    AsyncMutex mutex;

    // 1. Default-constructed guard does not own a lock.
    {
        LockGuard empty;
        EXPECT_FALSE(empty.OwnsLock());
        empty.Unlock();
        EXPECT_FALSE(empty.OwnsLock());
    }

    // 2. Scope exit automatically unlocks.
    auto scope_exit_test = [&]() -> Task<void> {
        {
            auto guard = co_await mutex.ScopedLock();
            EXPECT_TRUE(guard.OwnsLock());
            EXPECT_FALSE(mutex.TryLock());
        }
        EXPECT_TRUE(mutex.TryLock());
        mutex.Unlock();
    };
    SyncWait(scope_exit_test());

    // 3. Exception unwinding automatically unlocks.
    auto throwing_coro = [&]() -> Task<void> {
        auto guard = co_await mutex.ScopedLock();
        EXPECT_TRUE(guard.OwnsLock());
        throw std::runtime_error("boom");
    };
    bool caught = false;
    try {
        SyncWait(throwing_coro());
    } catch (const std::runtime_error&) {
        caught = true;
    }
    EXPECT_TRUE(caught);
    EXPECT_TRUE(mutex.TryLock());
    mutex.Unlock();

    // 4. Move construction transfers ownership.
    auto move_ctor_test = [&]() -> Task<void> {
        LockGuard g1 = co_await mutex.ScopedLock();
        EXPECT_TRUE(g1.OwnsLock());

        LockGuard g2(std::move(g1));
        EXPECT_FALSE(g1.OwnsLock());
        EXPECT_TRUE(g2.OwnsLock());
        EXPECT_FALSE(mutex.TryLock());

        g1.Unlock();  // No-op.
        EXPECT_FALSE(mutex.TryLock());
    };
    SyncWait(move_ctor_test());
    EXPECT_TRUE(mutex.TryLock());
    mutex.Unlock();

    // 5. Move assignment releases previously held lock before transferring.
    AsyncMutex mutex_a;
    AsyncMutex mutex_b;
    auto move_assign_test = [&]() -> Task<void> {
        LockGuard ga = co_await mutex_a.ScopedLock();
        LockGuard gb = co_await mutex_b.ScopedLock();
        EXPECT_FALSE(mutex_a.TryLock());
        EXPECT_FALSE(mutex_b.TryLock());

        ga = std::move(gb);
        EXPECT_FALSE(gb.OwnsLock());
        EXPECT_TRUE(ga.OwnsLock());
        EXPECT_TRUE(mutex_a.TryLock());
        mutex_a.Unlock();
        EXPECT_FALSE(mutex_b.TryLock());

        // Self-move assignment must preserve ownership safely.
        LockGuard& self_ref = ga;
        ga = std::move(self_ref);
        EXPECT_TRUE(ga.OwnsLock());
        EXPECT_FALSE(mutex_b.TryLock());
    };
    SyncWait(move_assign_test());
    EXPECT_TRUE(mutex_a.TryLock());
    mutex_a.Unlock();
    EXPECT_TRUE(mutex_b.TryLock());
    mutex_b.Unlock();

    // 6. Early manual Unlock() on guard.
    auto early_unlock_test = [&]() -> Task<void> {
        auto guard = co_await mutex.ScopedLock();
        EXPECT_TRUE(guard.OwnsLock());
        EXPECT_FALSE(mutex.TryLock());

        guard.Unlock();
        EXPECT_FALSE(guard.OwnsLock());
        EXPECT_TRUE(mutex.TryLock());
        mutex.Unlock();

        // Double Unlock() is a safe no-op.
        guard.Unlock();
        EXPECT_FALSE(guard.OwnsLock());
    };
    SyncWait(early_unlock_test());
    EXPECT_TRUE(mutex.TryLock());
    mutex.Unlock();
}

void TestLockAsyncManualUnlock() {
    AsyncMutex mutex;
    AsyncScope scope;
    int value = 0;

    auto worker = [&]() -> Task<void> {
        for (int i = 0; i < 10; ++i) {
            co_await mutex.LockAsync();
            ++value;
            mutex.Unlock();
        }
    };

    for (int i = 0; i < 5; ++i) {
        scope.Spawn(worker());
    }
    SyncWait(scope.Join());
    EXPECT_EQ(value, 50);
    EXPECT_TRUE(mutex.TryLock());
    mutex.Unlock();
}

void TestDestroyMutexImmediatelyAfterUnlockResume() {
    // Variant A: ScopedLock waiter wakes up, releases guard, and destroys mutex
    // while the previous holder's Unlock() is still on the call stack.
    {
        auto mutex = std::make_unique<AsyncMutex>();
        AsyncMutex* raw = mutex.get();
        AsyncScope scope;
        bool destroyed = false;

        EXPECT_TRUE(raw->TryLock());

        auto waiter1 = [&]() -> Task<void> {
            auto guard = co_await raw->ScopedLock();
            // Exit immediately -> unlocks and transfers lock to waiter2.
        };
        auto waiter2 = [&]() -> Task<void> {
            auto guard = co_await raw->ScopedLock();
            guard.Unlock();
            mutex.reset();
            destroyed = true;
        };

        scope.Spawn(waiter1());
        scope.Spawn(waiter2());

        raw->Unlock();
        EXPECT_TRUE(destroyed);
        EXPECT_EQ(mutex.get(), nullptr);

        SyncWait(scope.Join());
    }

    // Variant B: LockAsync waiter destroys mutex directly upon resume without
    // touching it again, verifying Unlock() never accesses `this` after
    // continuation.resume().
    {
        auto mutex = std::make_unique<AsyncMutex>();
        AsyncMutex* raw = mutex.get();
        AsyncScope scope;
        bool destroyed = false;

        EXPECT_TRUE(raw->TryLock());

        auto waiter = [&]() -> Task<void> {
            co_await raw->LockAsync();
            mutex.reset();
            destroyed = true;
        };

        scope.Spawn(waiter());
        raw->Unlock();
        EXPECT_TRUE(destroyed);
        EXPECT_EQ(mutex.get(), nullptr);

        SyncWait(scope.Join());
    }
}

void TestMultiThreadedStress() {
    constexpr int kNumThreads = 8;
    constexpr int kNumCoroutines = 200;
    constexpr int kIterations = 1000;
    constexpr std::int64_t kExpected =
        static_cast<std::int64_t>(kNumCoroutines) * kIterations;

    ThreadPoolExecutor pool(kNumThreads);
    AsyncMutex mutex;
    AsyncScope scope;
    // Deliberately non-atomic so TSan catches any missing synchronization.
    std::int64_t counter = 0;

    auto worker = [&]() -> Task<void> {
        for (int i = 0; i < kIterations; ++i) {
            co_await SwitchTo(pool);
            auto guard = co_await mutex.ScopedLock();
            ++counter;
        }
    };

    for (int i = 0; i < kNumCoroutines; ++i) {
        scope.Spawn(worker());
    }

    SyncWait(scope.Join());
    pool.Stop();

    EXPECT_EQ(counter, kExpected);
    EXPECT_TRUE(mutex.TryLock());
    mutex.Unlock();
}

void TestTryLockContentionMultiThreaded() {
    constexpr int kNumThreads = 4;
    constexpr int kNumCoroutines = 64;
    constexpr int kIterations = 500;

    ThreadPoolExecutor pool(kNumThreads);
    AsyncMutex mutex;
    AsyncScope scope;
    std::int64_t counter = 0;
    std::atomic<std::int64_t> try_lock_wins{0};

    auto worker = [&]() -> Task<void> {
        for (int i = 0; i < kIterations; ++i) {
            co_await SwitchTo(pool);
            if (mutex.TryLock()) {
                ++counter;
                try_lock_wins.fetch_add(1, std::memory_order_relaxed);
                mutex.Unlock();
            } else {
                auto guard = co_await mutex.ScopedLock();
                ++counter;
            }
        }
    };

    for (int i = 0; i < kNumCoroutines; ++i) {
        scope.Spawn(worker());
    }

    SyncWait(scope.Join());
    pool.Stop();

    EXPECT_EQ(counter, static_cast<std::int64_t>(kNumCoroutines) * kIterations);
    EXPECT_TRUE(try_lock_wins.load(std::memory_order_relaxed) > 0);
}

void TestCrossThreadUnlockMigration() {
    constexpr int kNumThreads = 4;
    constexpr int kNumCoroutines = 32;
    constexpr int kIterations = 200;

    ThreadPoolExecutor pool(kNumThreads);
    AsyncMutex mutex;
    AsyncScope scope;
    // Deliberately non-atomic so TSan catches missing synchronization when
    // Unlock() runs on a different thread than the one that acquired the lock.
    std::int64_t counter = 0;

    auto worker = [&]() -> Task<void> {
        for (int i = 0; i < kIterations; ++i) {
            auto guard = co_await mutex.ScopedLock();
            ++counter;
            co_await SwitchTo(pool);
            ++counter;
            guard.Unlock();
        }
    };

    for (int i = 0; i < kNumCoroutines; ++i) {
        scope.Spawn(worker());
    }

    SyncWait(scope.Join());
    pool.Stop();

    EXPECT_EQ(counter,
              static_cast<std::int64_t>(kNumCoroutines) * kIterations * 2);
    EXPECT_TRUE(mutex.TryLock());
    mutex.Unlock();
}

}  // namespace

int main() {
    TestTryLockAndUnlock();
    TestUncontendedScopedLockDoesNotSuspend();
    TestFifoOrdering();
    TestScopedLockGuardRAII();
    TestLockAsyncManualUnlock();
    TestDestroyMutexImmediatelyAfterUnlockResume();
    TestMultiThreadedStress();
    TestTryLockContentionMultiThreaded();
    TestCrossThreadUnlockMigration();
    std::printf("PASS: te_coro_async_mutex_test\n");
    return 0;
}
