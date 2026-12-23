#include <array>
#include <cstdint>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "matchcore/common/mpsc_queue.h"
#include "trading_common/channel_concepts.h"
#include "trading_common/inproc_channel_adapter.h"

namespace {

using Queue = matchcore::MpscQueue<int, 4>;
using QueueAdapter = trading::InProcQueueAdapter<Queue>;

static_assert(trading::OrderInputChannel<QueueAdapter, int>);
static_assert(trading::EventOutputChannel<QueueAdapter, int>);

TEST(MpscQueueTest, PopsSingleMessagesThroughChannelAdapter) {
  Queue queue;
  QueueAdapter adapter{queue};
  std::vector<int> output;
  int value = 0;

  EXPECT_FALSE(adapter.TryPop(value));
  EXPECT_TRUE(adapter.TryPush(1));
  EXPECT_TRUE(adapter.TryPush(2));
  EXPECT_TRUE(adapter.TryPop(value));
  EXPECT_EQ(value, 1);
  EXPECT_EQ(queue.PopBatch(output, 4), 1U);
  EXPECT_EQ(output, (std::vector<int>{2}));

  EXPECT_TRUE(queue.Push(3));
  EXPECT_TRUE(adapter.TryPop(value));
  EXPECT_EQ(value, 3);
  EXPECT_FALSE(adapter.TryPop(value));
}

TEST(MpscQueueTest, RejectsWhenFullAndPopsBatchesInFifoOrder) {
  matchcore::MpscQueue<int, 4> queue;
  static_assert(matchcore::MpscQueue<int, 4>::capacity() == 4);
  static_assert(matchcore::MpscQueue<int, 4>::usable_capacity() == 4);

  std::vector<int> output{99};
  EXPECT_EQ(queue.PopBatch(output, 4), 0U);
  EXPECT_TRUE(output.empty());

  EXPECT_TRUE(queue.Push(1));
  EXPECT_TRUE(queue.Push(2));
  EXPECT_TRUE(queue.Push(3));
  EXPECT_TRUE(queue.Push(4));
  EXPECT_FALSE(queue.Push(5));

  EXPECT_EQ(queue.PopBatch(output, 2), 2U);
  EXPECT_EQ(output, (std::vector<int>{1, 2}));

  EXPECT_TRUE(queue.Push(5));
  EXPECT_EQ(queue.PopBatch(output, 4), 3U);
  EXPECT_EQ(output, (std::vector<int>{3, 4, 5}));
  EXPECT_EQ(queue.PopBatch(output, 1), 0U);
}

TEST(MpscQueueTest, ReusesSlotsAcrossManyWraps) {
  matchcore::MpscQueue<std::uint32_t, 8> queue;
  std::vector<std::uint32_t> output;
  output.reserve(1);

  for (std::uint32_t index = 0; index < 100'000; ++index) {
    ASSERT_TRUE(queue.Push(index));
    ASSERT_EQ(queue.PopBatch(output, 1), 1U);
    ASSERT_EQ(output.front(), index);
  }
}

TEST(MpscQueueTest, TransfersTenMillionMessagesWithoutLoss) {
  constexpr std::size_t kProducerCount = 4;
  constexpr std::uint64_t kMessagesPerProducer = 2'500'000;
  constexpr std::uint64_t kTotalMessages =
      kProducerCount * kMessagesPerProducer;
  constexpr std::size_t kBatchSize = 256;

  matchcore::MpscQueue<std::uint64_t, 1024> queue;
  std::vector<std::uint64_t> output;
  output.reserve(kBatchSize);
  std::uint64_t checksum = 0;
  std::uint64_t received = 0;

  std::jthread consumer([&] {
    while (received < kTotalMessages) {
      const auto count = queue.PopBatch(output, kBatchSize);
      if (count == 0) {
        std::this_thread::yield();
        continue;
      }
      for (const auto value : output) {
        checksum += value;
        ++received;
      }
    }
  });

  std::array<std::jthread, kProducerCount> producers;
  for (std::size_t producer_id = 0; producer_id < kProducerCount;
       ++producer_id) {
    producers[producer_id] = std::jthread([&, producer_id] {
      for (std::uint64_t index = 0; index < kMessagesPerProducer; ++index) {
        const auto value = (producer_id << 32) | index;
        while (!queue.Push(value)) {
          std::this_thread::yield();
        }
      }
    });
  }

  for (auto& producer : producers) {
    producer.join();
  }
  consumer.join();

  std::uint64_t expected_checksum = 0;
  constexpr std::uint64_t kIndexChecksum =
      (kMessagesPerProducer - 1) * kMessagesPerProducer / 2;
  for (std::uint64_t producer_id = 0; producer_id < kProducerCount;
       ++producer_id) {
    expected_checksum +=
        (producer_id << 32) * kMessagesPerProducer + kIndexChecksum;
  }

  EXPECT_EQ(received, kTotalMessages);
  EXPECT_EQ(checksum, expected_checksum);
}

}  // namespace
