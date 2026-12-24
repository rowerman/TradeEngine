#include "te/coro/async_event.h"
#include "te/coro/async_scope.h"
#include "te/coro/sync_wait.h"
#include "te/coro/task.h"
#include "te/coro/thread_pool_executor.h"

#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>
#include <type_traits>
#include <utility>

namespace {

using te::coro::AsyncEvent;
using te::coro::AsyncScope;
using te::coro::SwitchTo;
using te::coro::SyncWait;
using te::coro::Task;
using te::coro::ThreadPoolExecutor;

// Compile-time checks for AsyncEvent API and noexcept contracts.
static_assert(!std::is_copy_constructible_v<AsyncEvent>);
static_assert(!std::is_copy_assignable_v<AsyncEvent>);
static_assert(!std::is_move_constructible_v<AsyncEvent>);
static_assert(!std::is_move_assignable_v<AsyncEvent>);

static_assert(noexcept(AsyncEvent{}));
static_assert(noexcept(AsyncEvent{true}));
static_assert(noexcept(std::declval<const AsyncEvent&>().IsSet()));
static_assert(noexcept(std::declval<AsyncEvent&>().Set()));
static_assert(noexcept(std::declval<AsyncEvent&>().Reset()));
static_assert(noexcept(std::declval<const AsyncEvent&>().operator co_await()));

using EventAwaiter = AsyncEvent::Awaiter;
static_assert(!std::is_copy_constructible_v<EventAwaiter>);
static_assert(!std::is_copy_assignable_v<EventAwaiter>);
static_assert(!std::is_move_constructible_v<EventAwaiter>);
static_assert(!std::is_move_assignable_v<EventAwaiter>);
static_assert(noexcept(std::declval<const EventAwaiter&>().await_ready()));
static_assert(noexcept(std::declval<EventAwaiter&>().await_suspend(
    std::declval<std::coroutine_handle<>>())));
static_assert(noexcept(std::declval<const EventAwaiter&>().await_resume()));

#define EXPECT_TRUE(cond)                                                     \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::fprintf(stderr, "FAIL %s:%d: EXPECT_TRUE(%s)\n", __FILE__,   \
                         __LINE__, #cond);                                    \
            std::exit(1);                                                     \
        }                                                                     \
    } while (0)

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

Task<void> WaitForEvent(const AsyncEvent& ev, std::atomic<int>& counter) {
    co_await ev;
    counter.fetch_add(1, std::memory_order_acq_rel);
}

Task<void> PoolWaiter(ThreadPoolExecutor& pool, AsyncEvent& ev,
                      std::atomic<int>& entered, std::atomic<int>& woken) {
    co_await SwitchTo(pool);
    entered.fetch_add(1, std::memory_order_release);
    co_await ev;
    woken.fetch_add(1, std::memory_order_release);
}

Task<void> DestroyOnResumeSingle(std::unique_ptr<AsyncEvent>& ev,
                                 AsyncEvent* raw_ev, bool& destroyed) {
    co_await *raw_ev;
    ev.reset();  // Destroys AsyncEvent while Set() is still on the stack.
    destroyed = true;
}

Task<void> DestroyOnResumeLast(std::unique_ptr<AsyncEvent>& ev,
                               AsyncEvent* raw_ev, std::atomic<int>& remaining,
                               std::atomic<bool>& destroyed) {
    co_await *raw_ev;
    if (remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        ev.reset();
        destroyed.store(true, std::memory_order_release);
    }
}

Task<void> DestroyOnCrossThreadResume(std::unique_ptr<AsyncEvent>& ev,
                                      AsyncEvent* raw_ev,
                                      std::atomic<bool>& waiter_entered,
                                      std::atomic<bool>& done) {
    waiter_entered.store(true, std::memory_order_release);
    co_await *raw_ev;
    ev.reset();
    done.store(true, std::memory_order_release);
}

Task<void> PayloadVerifier(ThreadPoolExecutor& pool, AsyncEvent& ev,
                           int& payload, int expected,
                           std::atomic<int>& verified) {
    co_await SwitchTo(pool);
    co_await ev;
    if (payload == expected) {
        verified.fetch_add(1, std::memory_order_relaxed);
    }
}

Task<void> StressConsumer(ThreadPoolExecutor& pool, AsyncEvent& ev, int rounds,
                          std::atomic<int>& completed_awaits,
                          std::atomic<int>& done_consumers) {
    co_await SwitchTo(pool);
    for (int r = 0; r < rounds; ++r) {
        co_await ev;
        completed_awaits.fetch_add(1, std::memory_order_relaxed);
        // Hop back to pool so waiters interleave across threads with
        // concurrent Set()/Reset() calls.
        co_await SwitchTo(pool);
    }
    done_consumers.fetch_add(1, std::memory_order_release);
}

Task<void> RaceWaiter(ThreadPoolExecutor& pool, AsyncEvent& ev,
                      std::atomic<int>& woken) {
    co_await SwitchTo(pool);
    co_await ev;
    woken.fetch_add(1, std::memory_order_relaxed);
}

void TestInitialStateAndIdempotency() {
    // Initially unset.
    AsyncEvent unset_ev;
    EXPECT_TRUE(!unset_ev.IsSet());
    unset_ev.Reset();
    EXPECT_TRUE(!unset_ev.IsSet());

    // Initially set.
    AsyncEvent set_ev(true);
    EXPECT_TRUE(set_ev.IsSet());

    auto aw = set_ev.operator co_await();
    EXPECT_TRUE(aw.await_ready());

    // Set/Reset idempotency.
    set_ev.Set();
    EXPECT_TRUE(set_ev.IsSet());
    set_ev.Reset();
    EXPECT_TRUE(!set_ev.IsSet());
    set_ev.Reset();
    EXPECT_TRUE(!set_ev.IsSet());
    set_ev.Set();
    EXPECT_TRUE(set_ev.IsSet());

    // Awaiting an initially-set const event proceeds immediately without Set().
    const AsyncEvent const_set_ev(true);
    std::atomic<int> count{0};
    SyncWait(WaitForEvent(const_set_ev, count));
    EXPECT_EQ(count.load(), 1);
}

void TestManualResetSemantics() {
    AsyncEvent ev;
    AsyncScope scope;
    std::atomic<int> count{0};

    // Waiter suspends because event is initially unset.
    scope.Spawn(WaitForEvent(ev, count));
    EXPECT_EQ(count.load(), 0);
    EXPECT_TRUE(!ev.IsSet());

    // Set wakes waiter and stays set.
    ev.Set();
    EXPECT_TRUE(ev.IsSet());
    EXPECT_EQ(count.load(), 1);

    // Subsequent await proceeds immediately while still set.
    scope.Spawn(WaitForEvent(ev, count));
    EXPECT_EQ(count.load(), 2);
    EXPECT_TRUE(ev.IsSet());

    // After Reset, new waiters suspend again until the next Set.
    ev.Reset();
    EXPECT_TRUE(!ev.IsSet());
    scope.Spawn(WaitForEvent(ev, count));
    EXPECT_EQ(count.load(), 2);

    ev.Set();
    EXPECT_TRUE(ev.IsSet());
    EXPECT_EQ(count.load(), 3);

    SyncWait(scope.Join());
}

void TestResetDoesNotDropWaiters() {
    AsyncEvent ev;
    AsyncScope scope;
    std::atomic<int> count{0};

    constexpr int kWaiters = 16;
    for (int i = 0; i < kWaiters; ++i) {
        scope.Spawn(WaitForEvent(ev, count));
    }

    EXPECT_EQ(count.load(), 0);
    EXPECT_TRUE(!ev.IsSet());

    // Repeated Reset() calls while waiters are queued must NOT drop them.
    for (int i = 0; i < 5; ++i) {
        ev.Reset();
        EXPECT_TRUE(!ev.IsSet());
        EXPECT_EQ(count.load(), 0);
    }

    ev.Set();
    EXPECT_TRUE(ev.IsSet());
    EXPECT_EQ(count.load(), kWaiters);

    SyncWait(scope.Join());
}

void TestManyWaitersOnThreadPool() {
    ThreadPoolExecutor pool(4);
    AsyncEvent ev;
    AsyncScope scope;

    constexpr int kWaiters = 200;
    std::atomic<int> entered{0};
    std::atomic<int> woken{0};

    for (int i = 0; i < kWaiters; ++i) {
        scope.Spawn(PoolWaiter(pool, ev, entered, woken));
    }

    // Wait until all waiters have reached the event (or wait briefly after).
    while (entered.load(std::memory_order_acquire) < kWaiters) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));

    EXPECT_EQ(woken.load(std::memory_order_acquire), 0);
    EXPECT_TRUE(!ev.IsSet());

    ev.Set();
    SyncWait(scope.Join());

    EXPECT_EQ(woken.load(std::memory_order_acquire), kWaiters);
    EXPECT_TRUE(ev.IsSet());

    pool.Stop();
}

void TestDestroyEventImmediatelyAfterSet() {
    // Single waiter destroys AsyncEvent immediately inside Set()'s resume().
    for (int iter = 0; iter < 50; ++iter) {
        auto ev = std::make_unique<AsyncEvent>();
        AsyncEvent* raw_ev = ev.get();
        AsyncScope scope;
        bool destroyed = false;

        scope.Spawn(DestroyOnResumeSingle(ev, raw_ev, destroyed));

        EXPECT_TRUE(!destroyed);
        raw_ev->Set();
        EXPECT_TRUE(destroyed);
        EXPECT_TRUE(ev == nullptr);

        SyncWait(scope.Join());
    }

    // Multiple waiters: the last resumed waiter destroys AsyncEvent inside
    // Set()'s resume loop.
    for (int iter = 0; iter < 50; ++iter) {
        constexpr int kWaiters = 8;
        auto ev = std::make_unique<AsyncEvent>();
        AsyncEvent* raw_ev = ev.get();
        AsyncScope scope;
        std::atomic<int> remaining{kWaiters};
        std::atomic<bool> destroyed{false};

        for (int i = 0; i < kWaiters; ++i) {
            scope.Spawn(DestroyOnResumeLast(ev, raw_ev, remaining, destroyed));
        }

        EXPECT_TRUE(!destroyed.load(std::memory_order_acquire));
        raw_ev->Set();
        EXPECT_TRUE(destroyed.load(std::memory_order_acquire));
        EXPECT_TRUE(ev == nullptr);

        SyncWait(scope.Join());
    }

    // Multiple waiters: the FIRST resumed waiter destroys AsyncEvent inside
    // Set()'s resume loop, proving subsequent loop iterations never touch this.
    for (int iter = 0; iter < 50; ++iter) {
        constexpr int kWaiters = 8;
        auto ev = std::make_unique<AsyncEvent>();
        AsyncEvent* raw_ev = ev.get();
        AsyncScope scope;
        std::atomic<bool> destroyed{false};
        std::atomic<int> woken{0};

        auto destroy_first = [&](std::unique_ptr<AsyncEvent>& owner,
                                 AsyncEvent* ptr) -> Task<void> {
            co_await *ptr;
            if (!destroyed.exchange(true, std::memory_order_acq_rel)) {
                owner.reset();
            }
            woken.fetch_add(1, std::memory_order_relaxed);
        };

        for (int i = 0; i < kWaiters; ++i) {
            scope.Spawn(destroy_first(ev, raw_ev));
        }

        EXPECT_TRUE(!destroyed.load(std::memory_order_acquire));
        raw_ev->Set();
        EXPECT_TRUE(destroyed.load(std::memory_order_acquire));
        EXPECT_TRUE(ev == nullptr);
        EXPECT_EQ(woken.load(std::memory_order_acquire), kWaiters);

        SyncWait(scope.Join());
    }
}

void TestDestroyEventFromCrossThreadWakeup() {
    ThreadPoolExecutor pool(2);
    for (int iter = 0; iter < 50; ++iter) {
        auto ev = std::make_unique<AsyncEvent>();
        AsyncEvent* raw_ev = ev.get();
        std::atomic<bool> waiter_entered{false};
        std::atomic<bool> done{false};

        AsyncScope scope;
        scope.Spawn(
            DestroyOnCrossThreadResume(ev, raw_ev, waiter_entered, done));

        EXPECT_TRUE(waiter_entered.load(std::memory_order_acquire));
        EXPECT_TRUE(!done.load(std::memory_order_acquire));

        pool.Post([raw_ev]() { raw_ev->Set(); });

        SyncWait(scope.Join());
        EXPECT_TRUE(done.load(std::memory_order_acquire));
        EXPECT_TRUE(ev == nullptr);
    }
    pool.Stop();
}

void TestMultipleRounds() {
    AsyncEvent ev;
    constexpr int kRounds = 50;
    constexpr int kWaitersPerRound = 12;

    for (int round = 0; round < kRounds; ++round) {
        ev.Reset();
        EXPECT_TRUE(!ev.IsSet());

        AsyncScope scope;
        std::atomic<int> count{0};
        for (int i = 0; i < kWaitersPerRound; ++i) {
            scope.Spawn(WaitForEvent(ev, count));
        }
        EXPECT_EQ(count.load(), 0);

        ev.Set();
        EXPECT_TRUE(ev.IsSet());
        EXPECT_EQ(count.load(), kWaitersPerRound);

        // One extra waiter sees the event already set and proceeds immediately.
        scope.Spawn(WaitForEvent(ev, count));
        EXPECT_EQ(count.load(), kWaitersPerRound + 1);

        SyncWait(scope.Join());
    }
}

void TestHappensBeforePayloadVisibility() {
    ThreadPoolExecutor pool(4);
    constexpr int kRounds = 50;
    constexpr int kWaiters = 16;

    for (int round = 0; round < kRounds; ++round) {
        AsyncEvent ev;
        int payload = 0;  // Non-atomic: synchronized solely by AsyncEvent.
        std::atomic<int> verified{0};
        AsyncScope scope;

        for (int i = 0; i < kWaiters; ++i) {
            scope.Spawn(
                PayloadVerifier(pool, ev, payload, round + 1, verified));
        }

        payload = round + 1;
        ev.Set();

        SyncWait(scope.Join());
        EXPECT_EQ(verified.load(), kWaiters);
    }

    pool.Stop();
}

void TestConcurrentSetResetAwaitStress() {
    ThreadPoolExecutor pool(4);
    AsyncEvent ev;
    AsyncScope scope;

    constexpr int kConsumers = 80;
    constexpr int kRoundsPerConsumer = 20;
    std::atomic<bool> stop_signallers{false};
    std::atomic<int> completed_awaits{0};
    std::atomic<int> done_consumers{0};

    for (int i = 0; i < kConsumers; ++i) {
        scope.Spawn(StressConsumer(pool, ev, kRoundsPerConsumer,
                                   completed_awaits, done_consumers));
    }

    auto signaller_fn = [&]() {
        while (!stop_signallers.load(std::memory_order_acquire)) {
            ev.Set();
            std::this_thread::yield();
            ev.Reset();
            std::this_thread::yield();
        }
    };

    std::thread sig1(signaller_fn);
    std::thread sig2(signaller_fn);

    // Wait briefly to guarantee heavy concurrent Set/Reset/co_await overlap,
    // then stop the signallers and issue a final Set() so no waiter can be
    // left suspended after the last Reset().
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    stop_signallers.store(true, std::memory_order_release);
    sig1.join();
    sig2.join();

    ev.Set();
    SyncWait(scope.Join());

    EXPECT_EQ(done_consumers.load(), kConsumers);
    EXPECT_EQ(completed_awaits.load(), kConsumers * kRoundsPerConsumer);
    EXPECT_TRUE(ev.IsSet());

    pool.Stop();
}

void TestConcurrentSetOnceManyWaitersRace() {
    ThreadPoolExecutor pool(4);
    constexpr int kIters = 50;
    constexpr int kWaiters = 32;

    for (int iter = 0; iter < kIters; ++iter) {
        AsyncEvent ev;
        AsyncScope scope;
        std::atomic<int> woken{0};

        for (int i = 0; i < kWaiters; ++i) {
            scope.Spawn(RaceWaiter(pool, ev, woken));
        }

        // Fire Set() concurrently while waiters are racing through
        // await_ready() / await_suspend() CAS loops.
        ev.Set();

        SyncWait(scope.Join());
        EXPECT_EQ(woken.load(), kWaiters);
        EXPECT_TRUE(ev.IsSet());
    }

    pool.Stop();
}

}  // namespace

int main() {
    TestInitialStateAndIdempotency();
    TestManualResetSemantics();
    TestResetDoesNotDropWaiters();
    TestManyWaitersOnThreadPool();
    TestDestroyEventImmediatelyAfterSet();
    TestDestroyEventFromCrossThreadWakeup();
    TestMultipleRounds();
    TestHappensBeforePayloadVisibility();
    TestConcurrentSetResetAwaitStress();
    TestConcurrentSetOnceManyWaitersRace();
    std::printf("PASS te_coro_async_event_test\n");
    return 0;
}
