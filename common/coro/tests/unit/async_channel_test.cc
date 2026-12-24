#include "te/coro/async_channel.h"
#include "te/coro/async_scope.h"
#include "te/coro/sync_wait.h"
#include "te/coro/task.h"
#include "te/coro/thread_pool_executor.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using te::coro::AsyncChannel;
using te::coro::AsyncScope;
using te::coro::SwitchTo;
using te::coro::SyncWait;
using te::coro::Task;
using te::coro::ThreadPoolExecutor;

struct NonDefaultMoveOnly {
    int value;

    explicit NonDefaultMoveOnly(int v) noexcept : value(v) {}
    NonDefaultMoveOnly(const NonDefaultMoveOnly&) = delete;
    NonDefaultMoveOnly& operator=(const NonDefaultMoveOnly&) = delete;
    NonDefaultMoveOnly(NonDefaultMoveOnly&& other) noexcept
        : value(std::exchange(other.value, -1)) {}
    NonDefaultMoveOnly& operator=(NonDefaultMoveOnly&& other) noexcept {
        if (this != &other) {
            value = std::exchange(other.value, -1);
        }
        return *this;
    }
};

// Compile-time checks.
static_assert(!std::is_copy_constructible_v<AsyncChannel<int>>);
static_assert(!std::is_copy_assignable_v<AsyncChannel<int>>);
static_assert(!std::is_move_constructible_v<AsyncChannel<int>>);
static_assert(!std::is_move_assignable_v<AsyncChannel<int>>);

static_assert(!std::is_copy_constructible_v<AsyncChannel<int>::SendAwaiter>);
static_assert(!std::is_copy_assignable_v<AsyncChannel<int>::SendAwaiter>);
static_assert(!std::is_move_constructible_v<AsyncChannel<int>::SendAwaiter>);
static_assert(!std::is_move_assignable_v<AsyncChannel<int>::SendAwaiter>);

static_assert(!std::is_copy_constructible_v<AsyncChannel<int>::ReceiveAwaiter>);
static_assert(!std::is_copy_assignable_v<AsyncChannel<int>::ReceiveAwaiter>);
static_assert(!std::is_move_constructible_v<AsyncChannel<int>::ReceiveAwaiter>);
static_assert(!std::is_move_assignable_v<AsyncChannel<int>::ReceiveAwaiter>);

static_assert(noexcept(std::declval<AsyncChannel<int>&>().Close()));
static_assert(noexcept(std::declval<const AsyncChannel<int>&>().Capacity()));
static_assert(noexcept(std::declval<const AsyncChannel<int>&>().IsClosed()));
static_assert(noexcept(std::declval<const AsyncChannel<int>&>().Size()));
static_assert(noexcept(std::declval<AsyncChannel<int>&>().Receive()));
static_assert(
    noexcept(std::declval<AsyncChannel<std::unique_ptr<int>>&>().Send(
        std::declval<std::unique_ptr<int>>())));
static_assert(
    noexcept(std::declval<AsyncChannel<NonDefaultMoveOnly>&>().Send(
        std::declval<NonDefaultMoveOnly>())));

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

void TestZeroCapacityThrows() {
    bool caught = false;
    try {
        AsyncChannel<int> ch(0);
        (void)ch;
    } catch (const std::invalid_argument&) {
        caught = true;
    }
    EXPECT_TRUE(caught);
}

void TestBasicFifoAndAccessors() {
    AsyncChannel<int> ch(3);
    EXPECT_EQ(ch.Capacity(), 3u);
    EXPECT_EQ(ch.Size(), 0u);
    EXPECT_FALSE(ch.IsClosed());

    auto run = [&]() -> Task<void> {
        EXPECT_TRUE(co_await ch.Send(10));
        EXPECT_TRUE(co_await ch.Send(20));
        EXPECT_TRUE(co_await ch.Send(30));
        EXPECT_EQ(ch.Size(), 3u);

        auto v1 = co_await ch.Receive();
        auto v2 = co_await ch.Receive();
        auto v3 = co_await ch.Receive();
        EXPECT_TRUE(v1.has_value() && *v1 == 10);
        EXPECT_TRUE(v2.has_value() && *v2 == 20);
        EXPECT_TRUE(v3.has_value() && *v3 == 30);
        EXPECT_EQ(ch.Size(), 0u);
    };

    SyncWait(run());
}

void TestDirectHandoffMoveOnly() {
    AsyncChannel<std::unique_ptr<int>> ch(2);
    AsyncScope scope;

    int* raw_ptr = nullptr;
    bool received = false;
    int received_val = 0;
    int* received_ptr = nullptr;

    auto consumer = [&]() -> Task<void> {
        auto item = co_await ch.Receive();
        EXPECT_TRUE(item.has_value());
        EXPECT_TRUE(*item != nullptr);
        received = true;
        received_ptr = item->get();
        received_val = **item;
    };

    // Receiver suspends on empty channel.
    scope.Spawn(consumer());
    EXPECT_FALSE(received);
    EXPECT_EQ(ch.Size(), 0u);

    auto producer = [&]() -> Task<void> {
        auto p = std::make_unique<int>(777);
        raw_ptr = p.get();
        EXPECT_TRUE(co_await ch.Send(std::move(p)));
        EXPECT_EQ(p.get(), nullptr);
    };

    // Producer hands off directly to suspended receiver without buffering.
    SyncWait(producer());
    EXPECT_TRUE(received);
    EXPECT_EQ(received_ptr, raw_ptr);
    EXPECT_EQ(received_val, 777);
    EXPECT_EQ(ch.Size(), 0u);

    SyncWait(scope.Join());
}

void TestNonDefaultMoveOnly() {
    AsyncChannel<NonDefaultMoveOnly> ch(1);
    AsyncScope scope;
    std::vector<int> out;

    auto producer = [&]() -> Task<void> {
        EXPECT_TRUE(co_await ch.Send(NonDefaultMoveOnly{1}));
        EXPECT_TRUE(co_await ch.Send(NonDefaultMoveOnly{2}));
        EXPECT_TRUE(co_await ch.Send(NonDefaultMoveOnly{3}));
        ch.Close();
    };

    auto consumer = [&]() -> Task<void> {
        while (auto item = co_await ch.Receive()) {
            out.push_back(item->value);
        }
    };

    scope.Spawn(consumer());
    scope.Spawn(producer());
    SyncWait(scope.Join());

    EXPECT_EQ(out.size(), 3u);
    EXPECT_EQ(out[0], 1);
    EXPECT_EQ(out[1], 2);
    EXPECT_EQ(out[2], 3);
}

void TestBackpressureAndSenderFifoWakeup() {
    AsyncChannel<int> ch(2);
    AsyncScope scope;

    std::vector<int> sent_order;
    std::vector<int> recv_order;

    auto sender = [&](int id) -> Task<void> {
        bool ok = co_await ch.Send(id);
        EXPECT_TRUE(ok);
        sent_order.push_back(id);
    };

    // Fill buffer synchronously (ids 0, 1).
    scope.Spawn(sender(0));
    scope.Spawn(sender(1));
    EXPECT_EQ(ch.Size(), 2u);
    EXPECT_EQ(sent_order.size(), 2u);

    // These senders block due to backpressure (ids 2, 3, 4, 5).
    for (int i = 2; i < 6; ++i) {
        scope.Spawn(sender(i));
    }
    EXPECT_EQ(ch.Size(), 2u);
    EXPECT_EQ(sent_order.size(), 2u);

    auto consumer = [&]() -> Task<void> {
        for (int i = 0; i < 6; ++i) {
            auto item = co_await ch.Receive();
            EXPECT_TRUE(item.has_value());
            recv_order.push_back(*item);
        }
    };

    SyncWait(consumer());
    SyncWait(scope.Join());

    EXPECT_EQ(recv_order.size(), 6u);
    EXPECT_EQ(sent_order.size(), 6u);
    for (int i = 0; i < 6; ++i) {
        EXPECT_EQ(recv_order[static_cast<std::size_t>(i)], i);
        EXPECT_EQ(sent_order[static_cast<std::size_t>(i)], i);
    }
    EXPECT_EQ(ch.Size(), 0u);
}

void TestCloseDrainSemantics() {
    AsyncChannel<int> ch(4);

    auto run = [&]() -> Task<void> {
        EXPECT_TRUE(co_await ch.Send(11));
        EXPECT_TRUE(co_await ch.Send(22));
        EXPECT_TRUE(co_await ch.Send(33));
        EXPECT_EQ(ch.Size(), 3u);

        ch.Close();
        EXPECT_TRUE(ch.IsClosed());
        EXPECT_EQ(ch.Size(), 3u);

        // Sending after Close() fails immediately.
        EXPECT_FALSE(co_await ch.Send(44));
        EXPECT_EQ(ch.Size(), 3u);

        // Buffered items are drained in FIFO order before returning nullopt.
        auto r1 = co_await ch.Receive();
        auto r2 = co_await ch.Receive();
        auto r3 = co_await ch.Receive();
        auto r4 = co_await ch.Receive();
        auto r5 = co_await ch.Receive();

        EXPECT_TRUE(r1.has_value() && *r1 == 11);
        EXPECT_TRUE(r2.has_value() && *r2 == 22);
        EXPECT_TRUE(r3.has_value() && *r3 == 33);
        EXPECT_FALSE(r4.has_value());
        EXPECT_FALSE(r5.has_value());
        EXPECT_EQ(ch.Size(), 0u);
    };

    SyncWait(run());
}

void TestCloseWakesAllWaitingSenders() {
    AsyncChannel<int> ch(2);
    AsyncScope scope;

    constexpr int kBlockedSenders = 5;
    int woken_false = 0;

    auto fill = [&]() -> Task<void> {
        EXPECT_TRUE(co_await ch.Send(1));
        EXPECT_TRUE(co_await ch.Send(2));
    };
    SyncWait(fill());
    EXPECT_EQ(ch.Size(), 2u);

    auto blocked_sender = [&](int v) -> Task<void> {
        bool ok = co_await ch.Send(v);
        EXPECT_FALSE(ok);
        ++woken_false;
    };

    for (int i = 0; i < kBlockedSenders; ++i) {
        scope.Spawn(blocked_sender(100 + i));
    }
    EXPECT_EQ(woken_false, 0);

    ch.Close();
    EXPECT_TRUE(ch.IsClosed());
    EXPECT_EQ(woken_false, kBlockedSenders);

    // Buffered items remain readable after Close().
    auto drain = [&]() -> Task<void> {
        auto a = co_await ch.Receive();
        auto b = co_await ch.Receive();
        auto c = co_await ch.Receive();
        EXPECT_TRUE(a.has_value() && *a == 1);
        EXPECT_TRUE(b.has_value() && *b == 2);
        EXPECT_FALSE(c.has_value());
    };
    SyncWait(drain());
    SyncWait(scope.Join());
}

void TestCloseWakesAllWaitingReceivers() {
    AsyncChannel<int> ch(2);
    AsyncScope scope;

    constexpr int kBlockedReceivers = 5;
    int woken_nullopt = 0;

    auto blocked_receiver = [&]() -> Task<void> {
        auto v = co_await ch.Receive();
        EXPECT_FALSE(v.has_value());
        ++woken_nullopt;
    };

    for (int i = 0; i < kBlockedReceivers; ++i) {
        scope.Spawn(blocked_receiver());
    }
    EXPECT_EQ(woken_nullopt, 0);

    ch.Close();
    EXPECT_TRUE(ch.IsClosed());
    EXPECT_EQ(woken_nullopt, kBlockedReceivers);

    SyncWait(scope.Join());
}

void TestCloseIdempotent() {
    AsyncChannel<int> ch(2);
    EXPECT_FALSE(ch.IsClosed());
    ch.Close();
    EXPECT_TRUE(ch.IsClosed());
    ch.Close();
    ch.Close();
    EXPECT_TRUE(ch.IsClosed());

    auto run = [&]() -> Task<void> {
        EXPECT_FALSE(co_await ch.Send(1));
        EXPECT_FALSE((co_await ch.Receive()).has_value());
    };
    SyncWait(run());
}

void TestDestroyChannelImmediatelyAfterResume() {
    // Variant A: Receiver wakes via Send() direct handoff and destroys channel.
    {
        auto ch = std::make_unique<AsyncChannel<std::unique_ptr<int>>>(1);
        AsyncChannel<std::unique_ptr<int>>* raw = ch.get();
        AsyncScope scope;
        bool destroyed = false;

        auto receiver = [&]() -> Task<void> {
            auto item = co_await raw->Receive();
            EXPECT_TRUE(item.has_value() && **item == 42);
            ch.reset();
            destroyed = true;
        };
        scope.Spawn(receiver());

        auto sender = [&]() -> Task<void> {
            EXPECT_TRUE(co_await raw->Send(std::make_unique<int>(42)));
        };
        SyncWait(sender());
        EXPECT_TRUE(destroyed);
        EXPECT_EQ(ch.get(), nullptr);

        SyncWait(scope.Join());
    }

    // Variant B: Multiple receivers suspended; first woken by Close() destroys
    // the channel while Close() continues waking the remaining receivers.
    {
        auto ch = std::make_unique<AsyncChannel<int>>(1);
        AsyncChannel<int>* raw = ch.get();
        AsyncScope scope;
        int woken = 0;

        auto receiver = [&](bool destroy) -> Task<void> {
            auto item = co_await raw->Receive();
            EXPECT_FALSE(item.has_value());
            if (destroy) {
                ch.reset();
            }
            ++woken;
        };
        scope.Spawn(receiver(true));
        scope.Spawn(receiver(false));
        scope.Spawn(receiver(false));

        raw->Close();
        EXPECT_EQ(woken, 3);
        EXPECT_EQ(ch.get(), nullptr);

        SyncWait(scope.Join());
    }

    // Variant C: Sender wakes via Receive() unblocking buffer and destroys
    // the channel immediately.
    {
        auto ch = std::make_unique<AsyncChannel<int>>(1);
        AsyncChannel<int>* raw = ch.get();
        AsyncScope scope;
        bool destroyed = false;

        auto fill = [&]() -> Task<void> {
            EXPECT_TRUE(co_await raw->Send(1));
        };
        SyncWait(fill());

        auto sender = [&]() -> Task<void> {
            EXPECT_TRUE(co_await raw->Send(2));
            ch.reset();
            destroyed = true;
        };
        scope.Spawn(sender());
        EXPECT_FALSE(destroyed);

        auto receiver = [&]() -> Task<void> {
            auto item = co_await raw->Receive();
            EXPECT_TRUE(item.has_value() && *item == 1);
        };
        SyncWait(receiver());
        EXPECT_TRUE(destroyed);
        EXPECT_EQ(ch.get(), nullptr);

        SyncWait(scope.Join());
    }

    // Variant D: Multiple senders suspended; first woken by Close() destroys
    // the channel while Close() continues waking the remaining senders.
    {
        auto ch = std::make_unique<AsyncChannel<int>>(1);
        AsyncChannel<int>* raw = ch.get();
        AsyncScope scope;
        int woken = 0;

        auto fill = [&]() -> Task<void> {
            EXPECT_TRUE(co_await raw->Send(1));
        };
        SyncWait(fill());

        auto sender = [&](bool destroy) -> Task<void> {
            bool ok = co_await raw->Send(2);
            EXPECT_FALSE(ok);
            if (destroy) {
                ch.reset();
            }
            ++woken;
        };
        scope.Spawn(sender(true));
        scope.Spawn(sender(false));
        scope.Spawn(sender(false));

        raw->Close();
        EXPECT_EQ(woken, 3);
        EXPECT_EQ(ch.get(), nullptr);

        SyncWait(scope.Join());
    }
}

void TestMultiProducerMultiConsumerStress() {
    constexpr int kNumThreads = 8;
    constexpr int kNumProducers = 4;
    constexpr int kNumConsumers = 4;
    constexpr int kItemsPerProducer = 2000;
    constexpr std::int64_t kTotalItems = kNumProducers * kItemsPerProducer;
    constexpr std::int64_t kExpectedSum =
        kTotalItems * (kTotalItems - 1) / 2;

    ThreadPoolExecutor pool(kNumThreads);
    AsyncChannel<std::int64_t> ch(64);
    AsyncScope scope;

    std::atomic<int> remaining_producers{kNumProducers};
    std::atomic<std::int64_t> received_count{0};
    std::atomic<std::int64_t> received_sum{0};
    std::vector<std::atomic<int>> seen(static_cast<std::size_t>(kTotalItems));
    for (auto& slot : seen) {
        slot.store(0, std::memory_order_relaxed);
    }

    auto producer = [&](int producer_id) -> Task<void> {
        co_await SwitchTo(pool);
        const std::int64_t base =
            static_cast<std::int64_t>(producer_id) * kItemsPerProducer;
        for (int i = 0; i < kItemsPerProducer; ++i) {
            bool ok = co_await ch.Send(base + i);
            EXPECT_TRUE(ok);
        }
        if (remaining_producers.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            ch.Close();
        }
    };

    auto consumer = [&]() -> Task<void> {
        co_await SwitchTo(pool);
        std::int64_t local_count = 0;
        std::int64_t local_sum = 0;
        while (auto item = co_await ch.Receive()) {
            const std::int64_t val = *item;
            EXPECT_TRUE(val >= 0 && val < kTotalItems);
            const int prev =
                seen[static_cast<std::size_t>(val)].fetch_add(
                    1, std::memory_order_relaxed);
            EXPECT_EQ(prev, 0);
            ++local_count;
            local_sum += val;
        }
        received_count.fetch_add(local_count, std::memory_order_relaxed);
        received_sum.fetch_add(local_sum, std::memory_order_relaxed);
    };

    for (int i = 0; i < kNumProducers; ++i) {
        scope.Spawn(producer(i));
    }
    for (int i = 0; i < kNumConsumers; ++i) {
        scope.Spawn(consumer());
    }

    SyncWait(scope.Join());
    pool.Stop();

    EXPECT_EQ(received_count.load(std::memory_order_relaxed), kTotalItems);
    EXPECT_EQ(received_sum.load(std::memory_order_relaxed), kExpectedSum);
    for (std::int64_t i = 0; i < kTotalItems; ++i) {
        EXPECT_EQ(seen[static_cast<std::size_t>(i)].load(
                      std::memory_order_relaxed),
                  1);
    }
    EXPECT_TRUE(ch.IsClosed());
    EXPECT_EQ(ch.Size(), 0u);
}

void TestMultiProducerMultiConsumerCapacityOne() {
    constexpr int kNumThreads = 8;
    constexpr int kNumProducers = 4;
    constexpr int kNumConsumers = 4;
    constexpr int kItemsPerProducer = 2000;
    constexpr std::int64_t kTotalItems = kNumProducers * kItemsPerProducer;
    constexpr std::int64_t kExpectedSum =
        kTotalItems * (kTotalItems - 1) / 2;

    ThreadPoolExecutor pool(kNumThreads);
    AsyncChannel<std::int64_t> ch(1);
    AsyncScope scope;

    std::atomic<int> remaining_producers{kNumProducers};
    std::atomic<std::int64_t> received_count{0};
    std::atomic<std::int64_t> received_sum{0};
    std::vector<std::atomic<int>> seen(static_cast<std::size_t>(kTotalItems));
    for (auto& slot : seen) {
        slot.store(0, std::memory_order_relaxed);
    }

    auto producer = [&](int producer_id) -> Task<void> {
        co_await SwitchTo(pool);
        const std::int64_t base =
            static_cast<std::int64_t>(producer_id) * kItemsPerProducer;
        for (int i = 0; i < kItemsPerProducer; ++i) {
            bool ok = co_await ch.Send(base + i);
            EXPECT_TRUE(ok);
        }
        if (remaining_producers.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            ch.Close();
        }
    };

    auto consumer = [&]() -> Task<void> {
        co_await SwitchTo(pool);
        std::int64_t local_count = 0;
        std::int64_t local_sum = 0;
        while (auto item = co_await ch.Receive()) {
            const std::int64_t val = *item;
            EXPECT_TRUE(val >= 0 && val < kTotalItems);
            const int prev =
                seen[static_cast<std::size_t>(val)].fetch_add(
                    1, std::memory_order_relaxed);
            EXPECT_EQ(prev, 0);
            ++local_count;
            local_sum += val;
        }
        received_count.fetch_add(local_count, std::memory_order_relaxed);
        received_sum.fetch_add(local_sum, std::memory_order_relaxed);
    };

    for (int i = 0; i < kNumProducers; ++i) {
        scope.Spawn(producer(i));
    }
    for (int i = 0; i < kNumConsumers; ++i) {
        scope.Spawn(consumer());
    }

    SyncWait(scope.Join());
    pool.Stop();

    EXPECT_EQ(received_count.load(std::memory_order_relaxed), kTotalItems);
    EXPECT_EQ(received_sum.load(std::memory_order_relaxed), kExpectedSum);
    for (std::int64_t i = 0; i < kTotalItems; ++i) {
        EXPECT_EQ(seen[static_cast<std::size_t>(i)].load(
                      std::memory_order_relaxed),
                  1);
    }
    EXPECT_TRUE(ch.IsClosed());
    EXPECT_EQ(ch.Size(), 0u);
}

void TestMultiProducerMultiConsumerMoveOnly() {
    constexpr int kNumThreads = 8;
    constexpr int kNumProducers = 4;
    constexpr int kNumConsumers = 4;
    constexpr int kItemsPerProducer = 1000;
    constexpr std::int64_t kTotalItems = kNumProducers * kItemsPerProducer;
    constexpr std::int64_t kExpectedSum =
        kTotalItems * (kTotalItems - 1) / 2;

    ThreadPoolExecutor pool(kNumThreads);
    AsyncChannel<std::unique_ptr<int>> ch(32);
    AsyncScope scope;

    std::atomic<int> remaining_producers{kNumProducers};
    std::atomic<std::int64_t> received_count{0};
    std::atomic<std::int64_t> received_sum{0};

    auto producer = [&](int producer_id) -> Task<void> {
        co_await SwitchTo(pool);
        const int base = producer_id * kItemsPerProducer;
        for (int i = 0; i < kItemsPerProducer; ++i) {
            auto ptr = std::make_unique<int>(base + i);
            bool ok = co_await ch.Send(std::move(ptr));
            EXPECT_TRUE(ok);
        }
        if (remaining_producers.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            ch.Close();
        }
    };

    auto consumer = [&]() -> Task<void> {
        co_await SwitchTo(pool);
        std::int64_t local_count = 0;
        std::int64_t local_sum = 0;
        while (auto item = co_await ch.Receive()) {
            EXPECT_TRUE(*item != nullptr);
            ++local_count;
            local_sum += **item;
        }
        received_count.fetch_add(local_count, std::memory_order_relaxed);
        received_sum.fetch_add(local_sum, std::memory_order_relaxed);
    };

    for (int i = 0; i < kNumProducers; ++i) {
        scope.Spawn(producer(i));
    }
    for (int i = 0; i < kNumConsumers; ++i) {
        scope.Spawn(consumer());
    }

    SyncWait(scope.Join());
    pool.Stop();

    EXPECT_EQ(received_count.load(std::memory_order_relaxed), kTotalItems);
    EXPECT_EQ(received_sum.load(std::memory_order_relaxed), kExpectedSum);
    EXPECT_TRUE(ch.IsClosed());
    EXPECT_EQ(ch.Size(), 0u);
}

void TestConcurrentCloseStress() {
    for (int round = 0; round < 50; ++round) {
        ThreadPoolExecutor pool(6);
        AsyncChannel<int> ch(4);
        AsyncScope scope;

        std::atomic<std::int64_t> sent_ok{0};
        std::atomic<std::int64_t> received{0};

        auto producer = [&]() -> Task<void> {
            co_await SwitchTo(pool);
            for (int i = 0; i < 200; ++i) {
                if (co_await ch.Send(i)) {
                    sent_ok.fetch_add(1, std::memory_order_relaxed);
                } else {
                    co_return;
                }
            }
        };

        auto consumer = [&]() -> Task<void> {
            co_await SwitchTo(pool);
            while (auto item = co_await ch.Receive()) {
                (void)item;
                received.fetch_add(1, std::memory_order_relaxed);
            }
        };

        auto closer = [&]() -> Task<void> {
            co_await SwitchTo(pool);
            ch.Close();
        };

        for (int i = 0; i < 4; ++i) {
            scope.Spawn(producer());
            scope.Spawn(consumer());
        }
        // Multiple concurrent Close() callers from different threads.
        for (int i = 0; i < 4; ++i) {
            scope.Spawn(closer());
        }

        SyncWait(scope.Join());
        pool.Stop();

        EXPECT_EQ(received.load(std::memory_order_relaxed),
                  sent_ok.load(std::memory_order_relaxed));
        EXPECT_TRUE(ch.IsClosed());
        EXPECT_EQ(ch.Size(), 0u);
    }
}

}  // namespace

int main() {
    TestZeroCapacityThrows();
    TestBasicFifoAndAccessors();
    TestDirectHandoffMoveOnly();
    TestNonDefaultMoveOnly();
    TestBackpressureAndSenderFifoWakeup();
    TestCloseDrainSemantics();
    TestCloseWakesAllWaitingSenders();
    TestCloseWakesAllWaitingReceivers();
    TestCloseIdempotent();
    TestDestroyChannelImmediatelyAfterResume();
    TestMultiProducerMultiConsumerStress();
    TestMultiProducerMultiConsumerCapacityOne();
    TestMultiProducerMultiConsumerMoveOnly();
    TestConcurrentCloseStress();
    std::printf("PASS: te_coro_async_channel_test\n");
    return 0;
}
