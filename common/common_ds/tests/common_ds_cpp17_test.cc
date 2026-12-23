#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "common_ds/blocking_mpsc_queue.h"
#include "common_ds/broadcast_ring_buffer.h"
#include "common_ds/double_buffer.h"
#include "common_ds/fixed_object_pool.h"
#include "common_ds/lock_free_mpsc_queue.h"
#include "common_ds/lru_cache.h"
#include "common_ds/sliding_window_counter.h"
#include "common_ds/spin_wait.h"
#include "common_ds/spsc_ring_buffer.h"
#include "common_ds/token_bucket_rate_limiter.h"

namespace {

TEST(CommonDsCpp17Test, SpinWaitTieredAndPinned) {
  common_ds::SpinWait tiered(common_ds::SpinWaitPolicy::kTiered, 2);
  EXPECT_FALSE(tiered.Wait());
  EXPECT_FALSE(tiered.Wait());
  EXPECT_TRUE(tiered.Wait());
  tiered.Reset();
  EXPECT_FALSE(tiered.Wait());

  common_ds::SpinWait pinned(common_ds::SpinWaitPolicy::kPinnedBusyWait, 1);
  EXPECT_FALSE(pinned.Wait());
  EXPECT_FALSE(pinned.Wait());
}

TEST(CommonDsCpp17Test, SpscRingBufferBasicAndFull) {
  common_ds::SpscRingBuffer<int, 4> queue;
  EXPECT_TRUE(queue.TryPush(1));
  EXPECT_TRUE(queue.TryPush(2));
  EXPECT_TRUE(queue.TryPush(3));
  EXPECT_FALSE(queue.TryPush(4));
  EXPECT_EQ(queue.ApproxSize(), 3u);

  int out = 0;
  EXPECT_TRUE(queue.TryPop(out));
  EXPECT_EQ(out, 1);
  EXPECT_TRUE(queue.TryPop(out));
  EXPECT_EQ(out, 2);
  EXPECT_TRUE(queue.TryPop(out));
  EXPECT_EQ(out, 3);
  EXPECT_FALSE(queue.TryPop(out));
}

TEST(CommonDsCpp17Test, LockFreeMpscQueueMultiProducer) {
  common_ds::LockFreeMpscQueue<int, 64> queue;
  constexpr int kProducers = 4;
  constexpr int kPerProducer = 100;
  std::vector<std::thread> threads;
  for (int p = 0; p < kProducers; ++p) {
    threads.emplace_back([&, p] {
      for (int i = 0; i < kPerProducer; ++i) {
        while (!queue.Push(p * 1000 + i)) {
          common_ds::CpuRelax();
        }
      }
    });
  }

  int popped = 0;
  std::vector<int> batch;
  while (popped < kProducers * kPerProducer) {
    popped += static_cast<int>(queue.PopBatch(batch, 16));
  }
  for (auto& t : threads) {
    t.join();
  }
  EXPECT_EQ(popped, kProducers * kPerProducer);
}

TEST(CommonDsCpp17Test, BlockingMpscQueuePushPopAndTimeout) {
  common_ds::BlockingMpscQueue<int> queue;
  std::vector<int> out;
  EXPECT_FALSE(queue.PopBatch(out, 5));

  queue.Push(10);
  queue.Push(20);
  EXPECT_TRUE(queue.PopBatch(out, 100));
  ASSERT_EQ(out.size(), 2u);
  EXPECT_EQ(out[0], 10);
  EXPECT_EQ(out[1], 20);
}

TEST(CommonDsCpp17Test, BroadcastRingBufferMultiCursor) {
  common_ds::BroadcastRingBuffer<int, 4> ring;
  common_ds::BroadcastRingBuffer<int, 4>::ConsumerCursor c1(ring);
  common_ds::BroadcastRingBuffer<int, 4>::ConsumerCursor c2(ring);

  ring.Publish(7);
  ring.Publish(8);

  int v1 = 0;
  int v2 = 0;
  EXPECT_EQ(c1.TryRead(v1), common_ds::BroadcastReadStatus::kRead);
  EXPECT_EQ(v1, 7);
  EXPECT_TRUE(c2.TryPop(v2));
  EXPECT_EQ(v2, 7);
  EXPECT_EQ(c1.TryRead(v1), common_ds::BroadcastReadStatus::kRead);
  EXPECT_EQ(v1, 8);
  EXPECT_EQ(c1.TryRead(v1), common_ds::BroadcastReadStatus::kEmpty);
}

TEST(CommonDsCpp17Test, DoubleBufferReadUpdate) {
  common_ds::DoubleBuffer<int> db(42);
  {
    auto guard = db.AcquireRead();
    EXPECT_EQ(*guard, 42);
  }
  db.Update(99);
  auto guard = db.AcquireRead();
  EXPECT_EQ(*guard, 99);
}

TEST(CommonDsCpp17Test, FixedObjectPoolAcquireRelease) {
  struct Node {
    std::uint64_t a;
    std::uint64_t b;
  };
  common_ds::FixedObjectPool<Node, 2> pool;
  Node* n1 = pool.Acquire(Node{1, 2});
  Node* n2 = pool.Acquire(Node{3, 4});
  EXPECT_NE(n1, nullptr);
  EXPECT_NE(n2, nullptr);
  EXPECT_EQ(pool.Acquire(Node{5, 6}), nullptr);
  pool.Release(n1);
  EXPECT_EQ(pool.available(), 1u);
  Node* n3 = pool.Acquire(Node{7, 8});
  EXPECT_NE(n3, nullptr);
  pool.Release(n2);
  pool.Release(n3);
  EXPECT_EQ(pool.available(), 2u);
}

TEST(CommonDsCpp17Test, SlidingWindowCounter) {
  common_ds::SlidingWindowCounter counter(std::chrono::milliseconds(100));
  const auto t0 = common_ds::SlidingWindowCounter::Clock::time_point{};
  counter.Record(t0);
  counter.Record(t0 + std::chrono::milliseconds(50));
  EXPECT_EQ(counter.Count(t0 + std::chrono::milliseconds(60)), 2u);
  EXPECT_EQ(counter.Count(t0 + std::chrono::milliseconds(120)), 1u);
  EXPECT_EQ(counter.Count(t0 + std::chrono::milliseconds(200)), 0u);
}

TEST(CommonDsCpp17Test, TokenBuckets) {
  auto now = common_ds::ThreadSafeTokenBucket::Clock::time_point{};
  common_ds::ThreadSafeTokenBucket ts_bucket(2, 1.0, [&] { return now; });
  EXPECT_TRUE(ts_bucket.Allow());
  EXPECT_TRUE(ts_bucket.Allow());
  EXPECT_FALSE(ts_bucket.Allow());
  now += std::chrono::seconds(1);
  EXPECT_TRUE(ts_bucket.Allow());

  common_ds::NanotokenBucket nano_bucket({2, 1});
  EXPECT_TRUE(nano_bucket.TryConsume(0));
  EXPECT_TRUE(nano_bucket.TryConsume(0));
  EXPECT_FALSE(nano_bucket.TryConsume(0));
  EXPECT_TRUE(nano_bucket.TryConsume(1'000'000'000ULL));
}

TEST(CommonDsCpp17Test, ByteWeightedLRUCache) {
  const auto v1 = std::make_shared<const std::string>("aaa");
  const auto v2 = std::make_shared<const std::string>("bbb");
  const std::size_t entry_charge =
      common_ds::ByteWeightedLRUCache::EntryCharge("k1", v1);
  common_ds::ByteWeightedLRUCache cache(entry_charge * 2);

  EXPECT_FALSE(cache.Insert("null", nullptr));
  EXPECT_TRUE(cache.Insert("k1", v1));
  EXPECT_TRUE(cache.Insert("k2", v2));
  EXPECT_EQ(cache.Size(), 2u);
  ASSERT_NE(cache.Lookup("k1"), nullptr);
  EXPECT_EQ(*cache.Lookup("k1"), "aaa");

  // Inserting k3 should evict k2 (since k1 was just touched).
  EXPECT_TRUE(cache.Insert("k3", v1));
  EXPECT_EQ(cache.Lookup("k2"), nullptr);
  EXPECT_NE(cache.Lookup("k1"), nullptr);
  EXPECT_NE(cache.Lookup("k3"), nullptr);
}

}  // namespace
