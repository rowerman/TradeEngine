#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>

#include <gtest/gtest.h>

#include "matchcore/common/spsc_queue.h"
#include "trading_common/channel_concepts.h"
#include "trading_common/inproc_channel_adapter.h"

namespace {

using Queue = matchcore::SpscRingBuffer<int, 4>;
using QueueAdapter = trading::InProcQueueAdapter<Queue>;

static_assert(trading::OrderInputChannel<QueueAdapter, int>);
static_assert(trading::EventOutputChannel<QueueAdapter, int>);

TEST(SpscRingBufferTest, RejectsWhenFullAndPreservesFifo) {
  matchcore::SpscRingBuffer<int, 4> queue;
  static_assert(matchcore::SpscRingBuffer<int, 4>::capacity() == 4);
  static_assert(matchcore::SpscRingBuffer<int, 4>::usable_capacity() == 3);

  int value = -1;
  EXPECT_FALSE(queue.TryPop(value));
  EXPECT_TRUE(queue.TryPush(1));
  EXPECT_TRUE(queue.TryPush(2));
  EXPECT_TRUE(queue.TryPush(3));
  EXPECT_FALSE(queue.TryPush(4));

  EXPECT_TRUE(queue.TryPop(value));
  EXPECT_EQ(value, 1);
  EXPECT_TRUE(queue.TryPush(4));

  EXPECT_TRUE(queue.TryPop(value));
  EXPECT_EQ(value, 2);
  EXPECT_TRUE(queue.TryPop(value));
  EXPECT_EQ(value, 3);
  EXPECT_TRUE(queue.TryPop(value));
  EXPECT_EQ(value, 4);
  EXPECT_FALSE(queue.TryPop(value));
}

TEST(SpscRingBufferTest, SupportsMoveOnlyValues) {
  matchcore::SpscRingBuffer<std::unique_ptr<int>, 2> queue;

  EXPECT_TRUE(queue.TryPush(std::make_unique<int>(7)));

  std::unique_ptr<int> value;
  EXPECT_TRUE(queue.TryPop(value));
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(*value, 7);
}

TEST(SpscRingBufferTest, ReusesSlotsAcrossManyWraps) {
  matchcore::SpscRingBuffer<std::uint32_t, 8> queue;

  for (std::uint32_t index = 0; index < 100'000; ++index) {
    ASSERT_TRUE(queue.TryPush(index));
    std::uint32_t value = 0;
    ASSERT_TRUE(queue.TryPop(value));
    ASSERT_EQ(value, index);
  }
}

TEST(SpscRingBufferTest, TransfersTenMillionMessagesWithoutLoss) {
  constexpr std::uint64_t kMessageCount = 10'000'000;
  matchcore::SpscRingBuffer<std::uint64_t, 1024> queue;
  std::uint64_t checksum = 0;
  std::uint64_t received = 0;
  bool in_order = true;

  std::jthread consumer([&] {
    while (received < kMessageCount) {
      std::uint64_t value = 0;
      if (queue.TryPop(value)) {
        in_order = in_order && value == received;
        checksum += value;
        ++received;
      } else {
        std::this_thread::yield();
      }
    }
  });

  std::jthread producer([&] {
    for (std::uint64_t value = 0; value < kMessageCount; ++value) {
      while (!queue.TryPush(value)) {
        std::this_thread::yield();
      }
    }
  });

  producer.join();
  consumer.join();

  constexpr std::uint64_t kExpectedChecksum =
      (kMessageCount - 1) * kMessageCount / 2;
  EXPECT_EQ(received, kMessageCount);
  EXPECT_TRUE(in_order);
  EXPECT_EQ(checksum, kExpectedChecksum);
}

}  // namespace
