#include "te/coro/thread_pool_executor.h"

#include "te/coro/sync_wait.h"
#include "te/coro/task.h"

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>

namespace {

using te::coro::SwitchTo;
using te::coro::SyncWait;
using te::coro::Task;
using te::coro::ThreadPoolExecutor;

#define EXPECT_TRUE(cond)                                                \
    do {                                                                 \
        if (!(cond)) {                                                   \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, \
                         #cond);                                         \
            return false;                                                \
        }                                                                \
    } while (0)

#define EXPECT_EQ(lhs, rhs) EXPECT_TRUE((lhs) == (rhs))

// Self-destroying driver coroutine for launching independent Task<void> work
// onto a ThreadPoolExecutor while tracking completion via a shared latch.
struct LaunchHandle {
    struct promise_type {
        LaunchHandle get_return_object() noexcept { return {}; }
        std::suspend_never initial_suspend() const noexcept { return {}; }
        std::suspend_never final_suspend() const noexcept { return {}; }
        void return_void() const noexcept {}
        void unhandled_exception() noexcept { std::terminate(); }
    };
};

class CompletionLatch {
public:
    explicit CompletionLatch(int count) noexcept : remaining_(count) {}

    void CountDown() noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        if (--remaining_ == 0) {
            cv_.notify_all();
        }
    }

    void Wait() noexcept {
        std::unique_lock<std::mutex> lock(mu_);
        cv_.wait(lock, [this]() { return remaining_ == 0; });
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    int remaining_;
};

LaunchHandle SpawnTracked(Task<void> task, CompletionLatch* latch) {
    co_await std::move(task);
    latch->CountDown();
}

bool TestDefaultThreadCountAndPoolIdentity() {
    EXPECT_TRUE(!ThreadPoolExecutor::IsCurrentThreadInPool());

    ThreadPoolExecutor pool(0);
    EXPECT_TRUE(pool.ThreadCount() >= 1u);

    std::atomic<bool> observed_in_pool{false};
    std::atomic<bool> task_ran{false};
    CompletionLatch latch(1);

    pool.Post([&]() {
        observed_in_pool.store(ThreadPoolExecutor::IsCurrentThreadInPool(),
                               std::memory_order_relaxed);
        task_ran.store(true, std::memory_order_relaxed);
        latch.CountDown();
    });
    latch.Wait();

    EXPECT_TRUE(task_ran.load(std::memory_order_relaxed));
    EXPECT_TRUE(observed_in_pool.load(std::memory_order_relaxed));
    EXPECT_TRUE(!ThreadPoolExecutor::IsCurrentThreadInPool());
    return true;
}

bool TestPostEmptyIgnored() {
    ThreadPoolExecutor pool(2);
    pool.Post({});
    pool.Post(std::function<void()>{});

    std::atomic<int> count{0};
    pool.Post([&]() { count.fetch_add(1, std::memory_order_relaxed); });
    pool.Stop();

    EXPECT_EQ(count.load(std::memory_order_relaxed), 1);
    // Empty Post on a stopped pool is also ignored as a no-op.
    pool.Post({});
    return true;
}

bool TestThousandCoroutinesAcrossFourThreads() {
    constexpr int kCoroutines = 1000;
    constexpr std::size_t kThreads = 4;

    std::mutex dist_mu;
    std::map<std::thread::id, int> thread_counts;
    std::atomic<int> completed{0};
    std::atomic<bool> all_in_pool{true};
    std::atomic<bool> any_on_main{false};
    const auto main_tid = std::this_thread::get_id();
    CompletionLatch latch(kCoroutines);

    {
        ThreadPoolExecutor pool(kThreads);
        EXPECT_EQ(pool.ThreadCount(), kThreads);

        auto make_coro = [&](int idx) -> Task<void> {
            co_await SwitchTo(pool);
            if (!ThreadPoolExecutor::IsCurrentThreadInPool()) {
                all_in_pool.store(false, std::memory_order_relaxed);
            }
            const auto tid1 = std::this_thread::get_id();
            if (tid1 == main_tid) {
                any_on_main.store(true, std::memory_order_relaxed);
            }
            // Perform a small switch hop to encourage cross-thread distribution.
            co_await SwitchTo(pool);
            const auto tid2 = std::this_thread::get_id();
            if (tid2 == main_tid) {
                any_on_main.store(true, std::memory_order_relaxed);
            }
            {
                std::lock_guard<std::mutex> lock(dist_mu);
                ++thread_counts[tid1];
                ++thread_counts[tid2];
            }
            (void)idx;
            completed.fetch_add(1, std::memory_order_relaxed);
            co_return;
        };

        for (int i = 0; i < kCoroutines; ++i) {
            SpawnTracked(make_coro(i), &latch);
        }

        latch.Wait();
        pool.Stop();
    }

    EXPECT_EQ(completed.load(std::memory_order_relaxed), kCoroutines);
    EXPECT_TRUE(all_in_pool.load(std::memory_order_relaxed));
    EXPECT_TRUE(!any_on_main.load(std::memory_order_relaxed));
    EXPECT_TRUE(thread_counts.size() >= 2u);
    EXPECT_TRUE(thread_counts.size() <= kThreads);

    std::printf("  [thread_dist] %d coroutines (2 hops each) across %zu/%zu threads:",
                kCoroutines, thread_counts.size(), kThreads);
    int total_hops = 0;
    for (const auto& [tid, count] : thread_counts) {
        (void)tid;
        total_hops += count;
        std::printf(" %d", count);
    }
    std::printf("\n");
    EXPECT_EQ(total_hops, kCoroutines * 2);
    return true;
}

bool TestStopDrainsAndIsIdempotent() {
    constexpr int kTasks = 5000;
    std::atomic<int> executed{0};
    std::atomic<bool> gate_open{false};

    ThreadPoolExecutor pool(4);

    // Enqueue a short pause on one worker so subsequent tasks queue up before
    // Stop() is called.
    pool.Post([&]() {
        while (!gate_open.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
    });

    for (int i = 0; i < kTasks; ++i) {
        pool.Post([&]() {
            executed.fetch_add(1, std::memory_order_relaxed);
        });
    }

    gate_open.store(true, std::memory_order_release);
    pool.Stop();

    EXPECT_EQ(executed.load(std::memory_order_relaxed), kTasks);

    // Posting after Stop() throws std::runtime_error (strong guarantee).
    bool threw = false;
    try {
        pool.Post([&]() { executed.fetch_add(1, std::memory_order_relaxed); });
    } catch (const std::runtime_error& ex) {
        threw = (std::string(ex.what()) == "ThreadPoolExecutor is stopped");
    }
    EXPECT_TRUE(threw);
    EXPECT_EQ(executed.load(std::memory_order_relaxed), kTasks);

    // Repeated Stop() calls must be safe no-ops.
    pool.Stop();
    pool.Stop();
    EXPECT_EQ(executed.load(std::memory_order_relaxed), kTasks);
    return true;
}

bool TestStopFromWorkerThreadNoSelfJoinDeadlock() {
    constexpr int kExtraTasks = 200;
    std::atomic<int> executed{0};
    std::atomic<bool> stop_returned{false};
    CompletionLatch stop_called(1);

    {
        ThreadPoolExecutor pool(4);

        pool.Post([&]() {
            pool.Stop();
            stop_returned.store(true, std::memory_order_release);
            stop_called.CountDown();
        });

        for (int i = 0; i < kExtraTasks; ++i) {
            try {
                pool.Post([&]() {
                    executed.fetch_add(1, std::memory_order_relaxed);
                });
            } catch (const std::runtime_error&) {
                // Allowed if the worker called Stop() before this Post ran.
                break;
            }
        }

        stop_called.Wait();
        EXPECT_TRUE(stop_returned.load(std::memory_order_acquire));
        // Destructor calls Stop() externally and waits until detached worker
        // finishes draining remaining queued tasks and exits.
    }

    // Re-check with deterministic ordering: enqueue all tasks before posting
    // the task that calls Stop() from inside a worker thread.
    std::atomic<int> det_executed{0};
    std::atomic<bool> det_stop_returned{false};
    std::atomic<int> det_accepted{0};
    CompletionLatch det_ready(1);
    {
        ThreadPoolExecutor pool(3);
        for (int i = 0; i < kExtraTasks; ++i) {
            pool.Post([&]() {
                det_executed.fetch_add(1, std::memory_order_relaxed);
            });
            det_accepted.fetch_add(1, std::memory_order_relaxed);
        }
        pool.Post([&]() {
            pool.Stop();
            det_stop_returned.store(true, std::memory_order_release);
            det_ready.CountDown();
        });
        det_ready.Wait();
        EXPECT_TRUE(det_stop_returned.load(std::memory_order_acquire));
    }
    EXPECT_EQ(det_executed.load(std::memory_order_relaxed),
              det_accepted.load(std::memory_order_relaxed));
    return true;
}

bool TestDestructorDrainsQueuedTasks() {
    constexpr int kTasks = 1000;
    std::atomic<int> executed{0};

    {
        ThreadPoolExecutor pool(4);
        for (int i = 0; i < kTasks; ++i) {
            pool.Post([&]() {
                executed.fetch_add(1, std::memory_order_relaxed);
            });
        }
        // No explicit Stop(); destructor must drain all tasks before returning.
    }

    EXPECT_EQ(executed.load(std::memory_order_relaxed), kTasks);
    return true;
}

bool TestConcurrentStopStress() {
    // 1. Multiple worker threads and external threads call Stop() concurrently.
    for (int round = 0; round < 30; ++round) {
        ThreadPoolExecutor pool(4);
        std::atomic<int> executed{0};
        std::atomic<int> stop_done{0};
        std::atomic<bool> start_stop{false};

        for (int i = 0; i < 64; ++i) {
            pool.Post([&]() {
                executed.fetch_add(1, std::memory_order_relaxed);
            });
        }
        for (int i = 0; i < 4; ++i) {
            pool.Post([&]() {
                while (!start_stop.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                pool.Stop();
                stop_done.fetch_add(1, std::memory_order_release);
            });
        }

        start_stop.store(true, std::memory_order_release);
        std::thread ext1([&]() { pool.Stop(); });
        std::thread ext2([&]() { pool.Stop(); });
        pool.Stop();
        ext1.join();
        ext2.join();

        EXPECT_EQ(executed.load(std::memory_order_relaxed), 64);
        EXPECT_TRUE(stop_done.load(std::memory_order_acquire) <= 4);
    }

    // 2. Single-worker ThreadPoolExecutor(1) self-detach stress.
    for (int round = 0; round < 50; ++round) {
        std::atomic<int> executed{0};
        std::atomic<bool> self_stop_returned{false};
        CompletionLatch done(1);
        {
            ThreadPoolExecutor pool(1);
            for (int i = 0; i < 16; ++i) {
                pool.Post([&]() {
                    executed.fetch_add(1, std::memory_order_relaxed);
                });
            }
            pool.Post([&]() {
                pool.Stop();
                self_stop_returned.store(true, std::memory_order_release);
                done.CountDown();
            });
            done.Wait();
            EXPECT_TRUE(self_stop_returned.load(std::memory_order_acquire));
        }
        EXPECT_EQ(executed.load(std::memory_order_relaxed), 16);
    }
    return true;
}

bool TestSyncWaitRoundTripWithSwitchTo() {
    ThreadPoolExecutor pool(4);
    const auto main_tid = std::this_thread::get_id();

    // Task<int>
    std::thread::id int_worker_tid{};
    bool int_initially_in_pool = true;
    bool int_in_pool = false;
    auto int_coro = [&]() -> Task<int> {
        int_initially_in_pool = ThreadPoolExecutor::IsCurrentThreadInPool();
        co_await SwitchTo(pool);
        int_in_pool = ThreadPoolExecutor::IsCurrentThreadInPool();
        int_worker_tid = std::this_thread::get_id();
        co_return 12345;
    };
    const int value = SyncWait(int_coro());
    EXPECT_EQ(value, 12345);
    EXPECT_TRUE(!int_initially_in_pool);
    EXPECT_TRUE(int_in_pool);
    EXPECT_TRUE(int_worker_tid != main_tid);
    EXPECT_TRUE(!ThreadPoolExecutor::IsCurrentThreadInPool());

    // Task<void>
    std::atomic<bool> void_ran{false};
    std::thread::id void_worker_tid{};
    bool void_in_pool = false;
    auto void_coro = [&]() -> Task<void> {
        co_await SwitchTo(pool);
        void_in_pool = ThreadPoolExecutor::IsCurrentThreadInPool();
        void_worker_tid = std::this_thread::get_id();
        void_ran.store(true, std::memory_order_relaxed);
        co_return;
    };
    SyncWait(void_coro());
    EXPECT_TRUE(void_ran.load(std::memory_order_relaxed));
    EXPECT_TRUE(void_in_pool);
    EXPECT_TRUE(void_worker_tid != main_tid);
    return true;
}

}  // namespace

int main() {
    struct TestCase {
        const char* name;
        bool (*fn)();
    };

    const TestCase tests[] = {
        {"DefaultThreadCountAndPoolIdentity",
         TestDefaultThreadCountAndPoolIdentity},
        {"PostEmptyIgnored", TestPostEmptyIgnored},
        {"ThousandCoroutinesAcrossFourThreads",
         TestThousandCoroutinesAcrossFourThreads},
        {"StopDrainsAndIsIdempotent", TestStopDrainsAndIsIdempotent},
        {"StopFromWorkerThreadNoSelfJoinDeadlock",
         TestStopFromWorkerThreadNoSelfJoinDeadlock},
        {"DestructorDrainsQueuedTasks", TestDestructorDrainsQueuedTasks},
        {"ConcurrentStopStress", TestConcurrentStopStress},
        {"SyncWaitRoundTripWithSwitchTo", TestSyncWaitRoundTripWithSwitchTo},
    };

    int failed = 0;
    for (const auto& test : tests) {
        if (!test.fn()) {
            std::fprintf(stderr, "FAILED: %s\n", test.name);
            ++failed;
        }
    }
    if (failed != 0) {
        std::fprintf(stderr, "%d test(s) failed\n", failed);
        return 1;
    }
    std::printf("All %zu thread_pool_executor tests passed.\n",
                sizeof(tests) / sizeof(tests[0]));
    return 0;
}
