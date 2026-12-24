// F4.1 Benchmark suite for te::coro.
//
// Measures:
//   1. Task<std::int64_t> recursive chain co_await (symmetric transfer +
//      per-step frame allocation/destruction; trampoline fallback when
//      TE_CORO_USE_TRAMPOLINE=1).
//   2. Pure ping-pong symmetric transfer between two pre-allocated coroutines
//      (no heap allocation inside the timed loop).
//   3. AsyncMutex ScopedLock() throughput (uncontended single-thread and
//      multi-thread contended across ThreadPoolExecutor workers).
//   4. ThreadPoolExecutor batch Post() QPS (to Stop() drain) and coroutine
//      SwitchTo(pool) hop throughput.
//   5. Compile-time promise_type::operator new / operator delete(void*, size_t)
//      policy comparison: default global heap vs. thread_local free-list slab
//      allocator (self-contained in this file; does not modify task.h).
//      NOTE: Custom promise_type::operator new typically inhibits HALO (Heap
//      Allocation eLision Optimization), and GCC 13.3.0 already has limited
//      HALO support.
//   6. (Bonus) AsyncChannel<std::int64_t> bounded channel throughput (SPSC and
//      4P4C MPMC).

#include "te/coro/async_channel.h"
#include "te/coro/async_mutex.h"
#include "te/coro/async_scope.h"
#include "te/coro/sync_wait.h"
#include "te/coro/task.h"
#include "te/coro/thread_pool_executor.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <coroutine>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

using te::coro::AsyncChannel;
using te::coro::AsyncMutex;
using te::coro::AsyncScope;
using te::coro::SwitchTo;
using te::coro::SyncWait;
using te::coro::Task;
using te::coro::ThreadPoolExecutor;

// Prevent the compiler from optimizing away computed values without relying on
// non-standard inline assembly or extensions.
template <typename T>
inline void Sink(const T& value) noexcept {
    volatile T sink = value;
    (void)sink;
}

inline void Require(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "BENCH CHECK FAILED: %s\n", msg);
        std::exit(1);
    }
}

struct BenchConfig {
    bool smoke = false;

    std::size_t threads = 4;

    std::size_t chain_depth = 100000;
    std::size_t chain_rounds = 5;

    std::size_t pingpong_hops = 2000000;

    std::size_t mutex_uncontended_ops = 500000;
    std::size_t mutex_coros = 64;
    std::size_t mutex_iters_per_coro = 2000;

    std::size_t pool_post_tasks = 100000;
    std::size_t pool_switch_coros = 400;
    std::size_t pool_switch_iters = 200;

    std::size_t alloc_iters = 500000;

    std::size_t chan_spsc_items = 100000;
    std::size_t chan_spsc_cap = 1024;
    std::size_t chan_mpmc_producers = 4;
    std::size_t chan_mpmc_consumers = 4;
    std::size_t chan_mpmc_items_per_prod = 25000;
    std::size_t chan_mpmc_cap = 256;
};

BenchConfig MakeSmokeConfig() {
    BenchConfig cfg;
    cfg.smoke = true;
    cfg.threads = 4;
    cfg.chain_depth = 1000;
    cfg.chain_rounds = 2;
    cfg.pingpong_hops = 20000;
    cfg.mutex_uncontended_ops = 5000;
    cfg.mutex_coros = 16;
    cfg.mutex_iters_per_coro = 100;
    cfg.pool_post_tasks = 2000;
    cfg.pool_switch_coros = 32;
    cfg.pool_switch_iters = 25;
    cfg.alloc_iters = 10000;
    cfg.chan_spsc_items = 2000;
    cfg.chan_spsc_cap = 64;
    cfg.chan_mpmc_producers = 4;
    cfg.chan_mpmc_consumers = 4;
    cfg.chan_mpmc_items_per_prod = 500;
    cfg.chan_mpmc_cap = 32;
    return cfg;
}

double ElapsedNs(Clock::time_point start, Clock::time_point end) {
    return static_cast<double>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(end - start)
            .count());
}

void PrintRow(const char* name, std::size_t ops, double total_ns,
              const char* unit_label) {
    const double ms = total_ns / 1e6;
    const double ns_per_op =
        ops > 0 ? total_ns / static_cast<double>(ops) : 0.0;
    const double ops_per_sec =
        total_ns > 0.0 ? (static_cast<double>(ops) * 1e9) / total_ns : 0.0;
    std::printf("%-44s %10zu %9.2f %10.2f %14.0f  %s\n", name, ops, ms,
                ns_per_op, ops_per_sec, unit_label);
}

// ---------------------------------------------------------------------------
// 1. Task recursive chain co_await benchmark
// ---------------------------------------------------------------------------
Task<std::int64_t> ChainStep(std::size_t depth) {
    if (depth == 0) {
        co_return 0;
    }
    co_return 1 + co_await ChainStep(depth - 1);
}

void BenchTaskChain(const BenchConfig& cfg) {
    // Warmup
    const std::int64_t warm = SyncWait(ChainStep(100));
    Require(warm == 100, "Task chain warmup checksum mismatch");

    std::int64_t total_steps = 0;
    const auto start = Clock::now();
    for (std::size_t r = 0; r < cfg.chain_rounds; ++r) {
        total_steps += SyncWait(ChainStep(cfg.chain_depth));
    }
    const auto end = Clock::now();

    const std::size_t expected = cfg.chain_depth * cfg.chain_rounds;
    Require(total_steps == static_cast<std::int64_t>(expected),
            "Task chain checksum mismatch");
    Sink(total_steps);

    const double ns = ElapsedNs(start, end);
    // Each step consists of 1 call-side symmetric transfer + 1 return-side
    // symmetric transfer (plus 1 Task frame allocation & destruction).
    PrintRow("Task chain co_await (per step)", expected, ns, "step/s");
    PrintRow("Task chain co_await (per transfer)", expected * 2, ns,
             "transfer/s");
}

// ---------------------------------------------------------------------------
// 2. Pure ping-pong symmetric transfer (no allocation inside loop)
// ---------------------------------------------------------------------------
struct PingPongCoro {
    struct promise_type {
        std::coroutine_handle<> peer{};
        std::size_t remaining = 0;
        std::int64_t count = 0;

        PingPongCoro get_return_object() noexcept {
            return PingPongCoro{
                std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() const noexcept { return {}; }
        std::suspend_always final_suspend() const noexcept { return {}; }
        void return_void() const noexcept {}
        void unhandled_exception() noexcept { std::terminate(); }
    };

    explicit PingPongCoro(std::coroutine_handle<promise_type> h) noexcept
        : handle(h) {}
    PingPongCoro(const PingPongCoro&) = delete;
    PingPongCoro& operator=(const PingPongCoro&) = delete;
    ~PingPongCoro() {
        if (handle) {
            handle.destroy();
        }
    }

    std::coroutine_handle<promise_type> handle;
};

struct TransferAwaiter {
    std::coroutine_handle<PingPongCoro::promise_type> self;

    bool await_ready() const noexcept { return false; }

    std::coroutine_handle<> await_suspend(
        std::coroutine_handle<>) const noexcept {
        return self.promise().peer;
    }

    void await_resume() const noexcept {}
};

PingPongCoro MakePingPongWorker(std::coroutine_handle<> done_target,
                                bool is_driver) {
    struct SelfHandleAwaiter {
        std::coroutine_handle<PingPongCoro::promise_type> self{};
        bool await_ready() const noexcept { return false; }
        bool await_suspend(
            std::coroutine_handle<PingPongCoro::promise_type> h) noexcept {
            self = h;
            return false;
        }
        std::coroutine_handle<PingPongCoro::promise_type>
        await_resume() const noexcept {
            return self;
        }
    };

    auto self = co_await SelfHandleAwaiter{};
    auto& p = self.promise();

    while (true) {
        if (is_driver) {
            if (p.remaining == 0) {
                if (done_target) {
                    done_target.resume();
                }
                co_return;
            }
            --p.remaining;
        }
        ++p.count;
        co_await TransferAwaiter{self};
    }
}

void BenchPingPongSymmetricTransfer(const BenchConfig& cfg) {
    PingPongCoro a = MakePingPongWorker({}, true);
    PingPongCoro b = MakePingPongWorker({}, false);

    // Note: in Debug/ASan/TSan (-O0 or sanitizers), GCC may not tail-call
    // optimize raw symmetric transfer; skip deep raw loop there if trampoline
    // mode is active to avoid stack overflow.
#if TE_CORO_USE_TRAMPOLINE
    const std::size_t hops = cfg.smoke ? 2000 : 2000;
#else
    const std::size_t hops = cfg.pingpong_hops;
#endif
    (void)cfg;

    a.handle.promise().peer = b.handle;
    b.handle.promise().peer = a.handle;
    a.handle.promise().remaining = hops;

    const auto start = Clock::now();
    a.handle.resume();
    const auto end = Clock::now();

    // Driver increments once before each hop to peer; peer increments once per
    // hop received and hops back.
    Require(a.handle.promise().count == static_cast<std::int64_t>(hops),
            "PingPong A count mismatch");
    Require(b.handle.promise().count == static_cast<std::int64_t>(hops),
            "PingPong B count mismatch");
    Sink(a.handle.promise().count + b.handle.promise().count);

    const double ns = ElapsedNs(start, end);
    // 2 symmetric transfers per ping-pong round trip (A->B and B->A).
    PrintRow("Raw symmetric transfer (no-alloc)", hops * 2, ns, "transfer/s");
}

// ---------------------------------------------------------------------------
// 3. AsyncMutex throughput benchmarks
// ---------------------------------------------------------------------------
Task<std::int64_t> MutexUncontendedTask(AsyncMutex& mu, std::size_t ops) {
    std::int64_t sum = 0;
    for (std::size_t i = 0; i < ops; ++i) {
        auto guard = co_await mu.ScopedLock();
        ++sum;
    }
    co_return sum;
}

Task<void> MutexContendedWorker(ThreadPoolExecutor& pool, AsyncMutex& mu,
                                std::int64_t& counter, std::size_t iters) {
    co_await SwitchTo(pool);
    for (std::size_t i = 0; i < iters; ++i) {
        auto guard = co_await mu.ScopedLock();
        ++counter;
    }
}

void BenchAsyncMutex(const BenchConfig& cfg) {
    {
        AsyncMutex mu;
        const auto start = Clock::now();
        const std::int64_t got =
            SyncWait(MutexUncontendedTask(mu, cfg.mutex_uncontended_ops));
        const auto end = Clock::now();

        Require(got == static_cast<std::int64_t>(cfg.mutex_uncontended_ops),
                "AsyncMutex uncontended count mismatch");
        Sink(got);
        PrintRow("AsyncMutex ScopedLock (uncontended 1t)",
                 cfg.mutex_uncontended_ops, ElapsedNs(start, end), "ops/s");
    }

    {
        ThreadPoolExecutor pool(cfg.threads);
        AsyncMutex mu;
        AsyncScope scope;
        std::int64_t counter = 0;

        const auto start = Clock::now();
        for (std::size_t c = 0; c < cfg.mutex_coros; ++c) {
            scope.Spawn(MutexContendedWorker(pool, mu, counter,
                                             cfg.mutex_iters_per_coro));
        }
        SyncWait(scope.Join());
        const auto end = Clock::now();
        pool.Stop();

        const std::size_t total_ops =
            cfg.mutex_coros * cfg.mutex_iters_per_coro;
        Require(counter == static_cast<std::int64_t>(total_ops),
                "AsyncMutex contended counter mismatch");
        Sink(counter);
        char label[64];
        std::snprintf(label, sizeof(label),
                      "AsyncMutex ScopedLock (%zut/%zuc)", cfg.threads,
                      cfg.mutex_coros);
        PrintRow(label, total_ops, ElapsedNs(start, end), "ops/s");
    }
}

// ---------------------------------------------------------------------------
// 4. ThreadPoolExecutor QPS & SwitchTo hop throughput
// ---------------------------------------------------------------------------
Task<void> SwitchToWorker(ThreadPoolExecutor& pool, std::size_t iters,
                          std::atomic<std::int64_t>& hops) {
    std::int64_t local = 0;
    for (std::size_t i = 0; i < iters; ++i) {
        co_await SwitchTo(pool);
        ++local;
    }
    hops.fetch_add(local, std::memory_order_relaxed);
}

void BenchThreadPoolExecutor(const BenchConfig& cfg) {
    {
        ThreadPoolExecutor pool(cfg.threads);
        std::atomic<std::int64_t> completed{0};

        const auto start = Clock::now();
        for (std::size_t i = 0; i < cfg.pool_post_tasks; ++i) {
            pool.Post([&completed] {
                completed.fetch_add(1, std::memory_order_relaxed);
            });
        }
        pool.Stop();
        const auto end = Clock::now();

        Require(completed.load(std::memory_order_relaxed) ==
                    static_cast<std::int64_t>(cfg.pool_post_tasks),
                "ThreadPoolExecutor Post drain mismatch");
        Sink(completed.load(std::memory_order_relaxed));
        char label[64];
        std::snprintf(label, sizeof(label),
                      "ThreadPoolExecutor Post->Stop (%zut)", cfg.threads);
        PrintRow(label, cfg.pool_post_tasks, ElapsedNs(start, end), "task/s");
    }

    {
        ThreadPoolExecutor pool(cfg.threads);
        AsyncScope scope;
        std::atomic<std::int64_t> hops{0};

        const auto start = Clock::now();
        for (std::size_t c = 0; c < cfg.pool_switch_coros; ++c) {
            scope.Spawn(SwitchToWorker(pool, cfg.pool_switch_iters, hops));
        }
        SyncWait(scope.Join());
        const auto end = Clock::now();
        pool.Stop();

        const std::size_t total_hops =
            cfg.pool_switch_coros * cfg.pool_switch_iters;
        Require(hops.load(std::memory_order_relaxed) ==
                    static_cast<std::int64_t>(total_hops),
                "ThreadPoolExecutor SwitchTo hop mismatch");
        Sink(hops.load(std::memory_order_relaxed));
        char label[64];
        std::snprintf(label, sizeof(label),
                      "ThreadPoolExecutor SwitchTo (%zut/%zuc)", cfg.threads,
                      cfg.pool_switch_coros);
        PrintRow(label, total_hops, ElapsedNs(start, end), "switch/s");
    }
}

// ---------------------------------------------------------------------------
// 5. Compile-time frame allocator policy comparison
//
// NOTE: Defining custom `promise_type::operator new` typically inhibits HALO
// (Heap Allocation eLision Optimization). GCC 13.3.0 also has limited HALO
// support. To ensure an apples-to-apples allocation benchmark, coroutine
// factories are called through a volatile function pointer so both policies
// allocate and free every frame.
// ---------------------------------------------------------------------------
struct DefaultHeapPolicy {
    static void* Allocate(std::size_t size) { return ::operator new(size); }
    static void Deallocate(void* ptr, std::size_t size) noexcept {
        ::operator delete(ptr, size);
    }
};

// Minimal thread_local fixed-size intrusive free-list slab pool.
// Assumes same-thread allocation and deallocation (enforced by the benchmark).
// Requests with size == 0 or size > kSlotSize fall back to global operator new
// / sized operator delete. All backing chunks are freed on thread exit.
class ThreadLocalSlabPool {
public:
    static constexpr std::size_t kSlotSize = 256;
    static constexpr std::size_t kSlotsPerChunk = 256;

    static_assert(kSlotSize >= sizeof(void*));
    static_assert(kSlotSize % alignof(std::max_align_t) == 0);

    ~ThreadLocalSlabPool() = default;

    ThreadLocalSlabPool() = default;
    ThreadLocalSlabPool(const ThreadLocalSlabPool&) = delete;
    ThreadLocalSlabPool& operator=(const ThreadLocalSlabPool&) = delete;

    void* Allocate(std::size_t size) {
        last_alloc_size_ = size;
        if (size == 0 || size > kSlotSize) {
            ++fallback_allocs_;
            return ::operator new(size);
        }
        if (free_list_ == nullptr) {
            Refill();
        }
        FreeNode* node = free_list_;
        free_list_ = node->next;
        node->~FreeNode();
        ++slab_allocs_;
        return static_cast<void*>(node);
    }

    void Deallocate(void* ptr, std::size_t size) noexcept {
        if (ptr == nullptr) {
            return;
        }
        if (size == 0 || size > kSlotSize) {
            ++fallback_frees_;
            ::operator delete(ptr, size);
            return;
        }
        FreeNode* node = ::new (ptr) FreeNode{free_list_};
        free_list_ = node;
        ++slab_frees_;
    }

    [[nodiscard]] std::size_t last_alloc_size() const noexcept {
        return last_alloc_size_;
    }
    [[nodiscard]] std::size_t slab_allocs() const noexcept {
        return slab_allocs_;
    }
    [[nodiscard]] std::size_t slab_frees() const noexcept {
        return slab_frees_;
    }
    [[nodiscard]] std::size_t fallback_allocs() const noexcept {
        return fallback_allocs_;
    }
    [[nodiscard]] std::size_t fallback_frees() const noexcept {
        return fallback_frees_;
    }
    void ResetCounters() noexcept {
        slab_allocs_ = 0;
        slab_frees_ = 0;
        fallback_allocs_ = 0;
        fallback_frees_ = 0;
    }

private:
    struct FreeNode {
        FreeNode* next;
    };

    struct alignas(std::max_align_t) Slot {
        std::byte bytes[kSlotSize];
    };

    struct Chunk {
        std::array<Slot, kSlotsPerChunk> slots;
    };

    void Refill() {
        auto chunk = std::make_unique<Chunk>();
        Chunk* raw = chunk.get();
        chunks_.push_back(std::move(chunk));
        for (std::size_t i = 0; i < kSlotsPerChunk; ++i) {
            FreeNode* node = ::new (&raw->slots[i]) FreeNode{free_list_};
            free_list_ = node;
        }
    }

    std::vector<std::unique_ptr<Chunk>> chunks_;
    FreeNode* free_list_ = nullptr;
    std::size_t last_alloc_size_ = 0;
    std::size_t slab_allocs_ = 0;
    std::size_t slab_frees_ = 0;
    std::size_t fallback_allocs_ = 0;
    std::size_t fallback_frees_ = 0;
};

struct SlabPoolPolicy {
    static ThreadLocalSlabPool& Pool() noexcept {
        thread_local ThreadLocalSlabPool pool;
        return pool;
    }
    static void* Allocate(std::size_t size) { return Pool().Allocate(size); }
    static void Deallocate(void* ptr, std::size_t size) noexcept {
        Pool().Deallocate(ptr, size);
    }
};

template <typename AllocPolicy>
class PolicyTask {
public:
    struct promise_type {
        std::int64_t value = 0;

        static void* operator new(std::size_t size) {
            return AllocPolicy::Allocate(size);
        }

        // C++20 sized coroutine frame deallocation (strictly paired with
        // operator new(std::size_t)).
        static void operator delete(void* ptr, std::size_t size) noexcept {
            AllocPolicy::Deallocate(ptr, size);
        }

        PolicyTask get_return_object() noexcept {
            return PolicyTask{
                std::coroutine_handle<promise_type>::from_promise(*this)};
        }

        std::suspend_always initial_suspend() const noexcept { return {}; }
        std::suspend_always final_suspend() const noexcept { return {}; }
        void return_value(std::int64_t v) noexcept { value = v; }
        void unhandled_exception() noexcept { std::terminate(); }
    };

    explicit PolicyTask(std::coroutine_handle<promise_type> h) noexcept
        : handle_(h) {}
    PolicyTask(const PolicyTask&) = delete;
    PolicyTask& operator=(const PolicyTask&) = delete;
    PolicyTask(PolicyTask&& other) noexcept
        : handle_(std::exchange(other.handle_, {})) {}
    PolicyTask& operator=(PolicyTask&& other) noexcept {
        if (this != &other) {
            if (handle_) {
                handle_.destroy();
            }
            handle_ = std::exchange(other.handle_, {});
        }
        return *this;
    }
    ~PolicyTask() {
        if (handle_) {
            handle_.destroy();
        }
    }

    std::int64_t RunAndDestroy() {
        handle_.resume();
        const std::int64_t v = handle_.promise().value;
        handle_.destroy();
        handle_ = {};
        return v;
    }

private:
    std::coroutine_handle<promise_type> handle_{};
};

template <typename AllocPolicy>
PolicyTask<AllocPolicy> MakePolicyWork(std::int64_t x) {
    co_return x * 3 + 1;
}

template <typename AllocPolicy>
PolicyTask<AllocPolicy> MakeLargePolicyWork(std::int64_t x) {
    // Force coroutine frame size above ThreadLocalSlabPool::kSlotSize (256B)
    // to exercise the global ::operator new / sized ::operator delete fallback.
    struct OneShotSuspend {
        bool await_ready() const noexcept { return false; }
        bool await_suspend(std::coroutine_handle<>) const noexcept {
            return false;
        }
        void await_resume() const noexcept {}
    };
    std::array<std::byte, 512> scratch{};
    scratch[0] = static_cast<std::byte>(x & 0xFF);
    scratch[511] = static_cast<std::byte>((x + 1) & 0xFF);
    volatile std::byte* sink = scratch.data();
    co_await OneShotSuspend{};
    co_return x + static_cast<std::int64_t>(sink[0]) +
        static_cast<std::int64_t>(sink[511]) -
        static_cast<std::int64_t>(sink[511]);
}

template <typename AllocPolicy>
double RunAllocBench(std::size_t iters) {
    using FactoryFn = PolicyTask<AllocPolicy> (*)(std::int64_t);
    volatile FactoryFn factory = &MakePolicyWork<AllocPolicy>;

    // Warmup
    std::int64_t warm = 0;
    for (std::size_t i = 0; i < 64; ++i) {
        warm += factory(static_cast<std::int64_t>(i)).RunAndDestroy();
    }
    Sink(warm);

    std::int64_t checksum = 0;
    const auto start = Clock::now();
    for (std::size_t i = 0; i < iters; ++i) {
        checksum += factory(static_cast<std::int64_t>(i)).RunAndDestroy();
    }
    const auto end = Clock::now();

    const std::int64_t n = static_cast<std::int64_t>(iters);
    const std::int64_t expected = 3 * (n * (n - 1) / 2) + n;
    Require(checksum == expected, "Alloc policy checksum mismatch");
    Sink(checksum);

    return ElapsedNs(start, end);
}

void BenchFrameAllocPolicies(const BenchConfig& cfg) {
    const double default_ns = RunAllocBench<DefaultHeapPolicy>(cfg.alloc_iters);
    PrintRow("Frame alloc: default ::operator new/del", cfg.alloc_iters,
             default_ns, "frame/s");

    auto& pool = SlabPoolPolicy::Pool();
    pool.ResetCounters();
    const double slab_ns = RunAllocBench<SlabPoolPolicy>(cfg.alloc_iters);
    const std::size_t frame_size = pool.last_alloc_size();
    Require(pool.slab_allocs() == pool.slab_frees(),
            "Slab allocator alloc/free count mismatch");
    Require(pool.fallback_allocs() == pool.fallback_frees(),
            "Slab fallback alloc/free count mismatch");
    Require(pool.slab_allocs() > 0, "Expected slab path to be exercised");
    PrintRow("Frame alloc: thread_local slab free-list", cfg.alloc_iters,
             slab_ns, "frame/s");

    // Verify oversized fallback path works with zero leak / exact pair match.
    pool.ResetCounters();
    using LargeFn = PolicyTask<SlabPoolPolicy> (*)(std::int64_t);
    volatile LargeFn large_factory = &MakeLargePolicyWork<SlabPoolPolicy>;
    const std::int64_t large_res = large_factory(42).RunAndDestroy();
    Require(large_res == 42 + 42, "Large fallback frame checksum mismatch");
    Require(pool.fallback_allocs() == 1 && pool.fallback_frees() == 1,
            "Expected oversized frame to use paired global fallback");
    const std::size_t large_frame_size = pool.last_alloc_size();

    const double speedup = slab_ns > 0.0 ? default_ns / slab_ns : 0.0;
    std::printf(
        "  [alloc note] small_frame=%zuB (slab slot=%zuB), large_frame=%zuB "
        "(fallback ok), slab speedup=%.2fx\n",
        frame_size, ThreadLocalSlabPool::kSlotSize, large_frame_size, speedup);
    std::printf(
        "  [HALO note] custom promise_type::operator new typically inhibits "
        "HALO; GCC 13.3.0 has limited HALO support.\n");
}

// ---------------------------------------------------------------------------
// 6. Bonus: AsyncChannel<std::int64_t> throughput (SPSC and 4P4C MPMC)
// ---------------------------------------------------------------------------
Task<void> ChannelProducer(AsyncChannel<std::int64_t>& ch, std::int64_t start,
                           std::size_t count) {
    for (std::size_t i = 0; i < count; ++i) {
        const bool ok = co_await ch.Send(start + static_cast<std::int64_t>(i));
        Require(ok, "AsyncChannel Send unexpectedly failed");
    }
}

Task<void> ChannelConsumer(AsyncChannel<std::int64_t>& ch,
                           std::atomic<std::int64_t>& sum,
                           std::atomic<std::size_t>& received) {
    std::int64_t local_sum = 0;
    std::size_t local_count = 0;
    while (auto item = co_await ch.Receive()) {
        local_sum += *item;
        ++local_count;
    }
    sum.fetch_add(local_sum, std::memory_order_relaxed);
    received.fetch_add(local_count, std::memory_order_relaxed);
}

Task<void> ChannelProducerOnPool(ThreadPoolExecutor& pool,
                                 AsyncChannel<std::int64_t>& ch,
                                 std::int64_t start, std::size_t count) {
    co_await SwitchTo(pool);
    co_await ChannelProducer(ch, start, count);
}

Task<void> ChannelConsumerOnPool(ThreadPoolExecutor& pool,
                                 AsyncChannel<std::int64_t>& ch,
                                 std::atomic<std::int64_t>& sum,
                                 std::atomic<std::size_t>& received) {
    co_await SwitchTo(pool);
    co_await ChannelConsumer(ch, sum, received);
}

Task<void> ChannelSpscDriver(AsyncChannel<std::int64_t>& ch, std::size_t items,
                             std::atomic<std::int64_t>& sum,
                             std::atomic<std::size_t>& received) {
    AsyncScope prod_scope;
    AsyncScope cons_scope;
    cons_scope.Spawn(ChannelConsumer(ch, sum, received));
    prod_scope.Spawn(ChannelProducer(ch, 1, items));
    co_await prod_scope.Join();
    ch.Close();
    co_await cons_scope.Join();
}

void BenchAsyncChannel(const BenchConfig& cfg) {
    {
        AsyncChannel<std::int64_t> ch(cfg.chan_spsc_cap);
        std::atomic<std::int64_t> sum{0};
        std::atomic<std::size_t> received{0};

        const auto start = Clock::now();
        SyncWait(ChannelSpscDriver(ch, cfg.chan_spsc_items, sum, received));
        const auto end = Clock::now();

        const std::int64_t n = static_cast<std::int64_t>(cfg.chan_spsc_items);
        Require(received.load() == cfg.chan_spsc_items,
                "AsyncChannel SPSC count mismatch");
        Require(sum.load() == n * (n + 1) / 2,
                "AsyncChannel SPSC sum mismatch");
        Sink(sum.load());
        char label[64];
        std::snprintf(label, sizeof(label),
                      "AsyncChannel SPSC (1t coro, cap=%zu)",
                      cfg.chan_spsc_cap);
        PrintRow(label, cfg.chan_spsc_items, ElapsedNs(start, end), "msg/s");
    }

    {
        ThreadPoolExecutor pool(cfg.threads);
        AsyncChannel<std::int64_t> ch(cfg.chan_mpmc_cap);
        AsyncScope prod_scope;
        AsyncScope cons_scope;
        std::atomic<std::int64_t> sum{0};
        std::atomic<std::size_t> received{0};

        const std::size_t total_items =
            cfg.chan_mpmc_producers * cfg.chan_mpmc_items_per_prod;
        const auto start = Clock::now();
        for (std::size_t c = 0; c < cfg.chan_mpmc_consumers; ++c) {
            cons_scope.Spawn(ChannelConsumerOnPool(pool, ch, sum, received));
        }
        for (std::size_t p = 0; p < cfg.chan_mpmc_producers; ++p) {
            const std::int64_t base =
                static_cast<std::int64_t>(p * cfg.chan_mpmc_items_per_prod + 1);
            prod_scope.Spawn(ChannelProducerOnPool(pool, ch, base,
                                                   cfg.chan_mpmc_items_per_prod));
        }
        SyncWait(prod_scope.Join());
        ch.Close();
        SyncWait(cons_scope.Join());
        const auto end = Clock::now();
        pool.Stop();

        const std::int64_t n = static_cast<std::int64_t>(total_items);
        Require(received.load() == total_items,
                "AsyncChannel MPMC count mismatch");
        Require(sum.load() == n * (n + 1) / 2,
                "AsyncChannel MPMC sum mismatch");
        Sink(sum.load());
        char label[64];
        std::snprintf(label, sizeof(label),
                      "AsyncChannel MPMC (%zut %zuP%zuC, cap=%zu)", cfg.threads,
                      cfg.chan_mpmc_producers, cfg.chan_mpmc_consumers,
                      cfg.chan_mpmc_cap);
        PrintRow(label, total_items, ElapsedNs(start, end), "msg/s");
    }
}

void PrintUsage(const char* argv0) {
    std::printf("Usage: %s [--smoke] [--help]\n", argv0);
}

}  // namespace

int main(int argc, char** argv) {
    BenchConfig cfg;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg{argv[i]};
        if (arg == "--smoke") {
            cfg = MakeSmokeConfig();
        } else if (arg == "--help" || arg == "-h") {
            PrintUsage(argv[0]);
            return 0;
        } else {
            std::fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            PrintUsage(argv[0]);
            return 2;
        }
    }

    std::printf("te::coro F4.1 Benchmark (%s, TE_CORO_USE_TRAMPOLINE=%d)\n",
                cfg.smoke ? "smoke" : "full", TE_CORO_USE_TRAMPOLINE);
#if defined(__OPTIMIZE__)
    std::printf("Build: optimized (NDEBUG=%d), threads=%zu\n",
#if defined(NDEBUG)
                1,
#else
                0,
#endif
                cfg.threads);
#else
    std::printf("Build: unoptimized (-O0), threads=%zu\n", cfg.threads);
#endif
    std::printf(
        "---------------------------------------------------------------------"
        "-----------------------------\n");
    std::printf("%-44s %10s %9s %10s %14s  %s\n", "Benchmark", "Ops",
                "Time(ms)", "ns/op", "Throughput", "Unit");
    std::printf(
        "---------------------------------------------------------------------"
        "-----------------------------\n");

    BenchTaskChain(cfg);
    BenchPingPongSymmetricTransfer(cfg);
    BenchAsyncMutex(cfg);
    BenchThreadPoolExecutor(cfg);
    BenchFrameAllocPolicies(cfg);
    BenchAsyncChannel(cfg);

    std::printf(
        "---------------------------------------------------------------------"
        "-----------------------------\n");
    return 0;
}
