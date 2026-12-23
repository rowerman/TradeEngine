#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <thread>

#include <gtest/gtest.h>

#include "feedhub/bus/broadcast_ring_buffer.h"
#include "trading_common/channel_concepts.h"
#include "trading_common/inproc_channel_adapter.h"

namespace {

using Payload = std::array<std::byte, 13>;
using Uint64Ring = feedhub::BroadcastRingBuffer<std::uint64_t, 8>;
using Uint64Cursor = Uint64Ring::ConsumerCursor;
using RingAdapter = trading::InProcQueueAdapter<Uint64Ring>;
using CursorAdapter = trading::InProcQueueAdapter<Uint64Cursor>;

static_assert(trading::EventOutputChannel<RingAdapter, std::uint64_t>);
static_assert(trading::OrderInputChannel<CursorAdapter, std::uint64_t>);

Payload MakePayload(std::uint64_t sequence) {
  Payload payload{};
  const std::uint32_t checksum = static_cast<std::uint32_t>(
      sequence * 0x9E37U + 0x7F4AU);
  const std::uint8_t tag = static_cast<std::uint8_t>(sequence & 0xFFU);
  std::memcpy(payload.data(), &sequence, sizeof(sequence));
  std::memcpy(payload.data() + sizeof(sequence), &checksum,
              sizeof(checksum));
  payload[12] = static_cast<std::byte>(tag);
  return payload;
}

bool TryDecodePayload(const Payload& payload, std::uint64_t& sequence) {
  std::memcpy(&sequence, payload.data(), sizeof(sequence));
  return payload == MakePayload(sequence);
}

TEST(BroadcastRingBufferTest, EmptyBufferReturnsEmpty) {
  feedhub::BroadcastRingBuffer<std::uint64_t, 8> ring;
  feedhub::BroadcastRingBuffer<std::uint64_t, 8>::ConsumerCursor cursor{
      ring};
  std::uint64_t value = 0;

  EXPECT_EQ(cursor.TryRead(value),
            feedhub::BroadcastReadStatus::kEmpty);
  EXPECT_EQ(cursor.read_seq(), 0U);
  EXPECT_EQ(ring.write_seq(), 0U);
  EXPECT_EQ(ring.capacity(), 8U);
}

TEST(BroadcastRingBufferTest, ConsumersReadFifoIndependently) {
  feedhub::BroadcastRingBuffer<std::uint64_t, 8> ring;
  using Cursor = feedhub::BroadcastRingBuffer<std::uint64_t, 8>::
      ConsumerCursor;
  Cursor first_cursor{ring};
  Cursor second_cursor{ring};

  ring.Publish(10);
  ring.Publish(20);
  ring.Publish(30);

  for (const std::uint64_t expected : {10U, 20U, 30U}) {
    std::uint64_t first = 0;
    std::uint64_t second = 0;
    EXPECT_EQ(first_cursor.TryRead(first),
              feedhub::BroadcastReadStatus::kRead);
    EXPECT_EQ(second_cursor.TryRead(second),
              feedhub::BroadcastReadStatus::kRead);
    EXPECT_EQ(first, expected);
    EXPECT_EQ(second, expected);
  }
  EXPECT_EQ(first_cursor.read_seq(), 3U);
  EXPECT_EQ(second_cursor.read_seq(), 3U);
}

TEST(BroadcastRingBufferTest, AdaptsProducerAndConsumersToChannels) {
  Uint64Ring ring;
  Uint64Cursor cursor{ring};
  RingAdapter output{ring};
  CursorAdapter input{cursor};
  std::uint64_t value = 0;

  EXPECT_FALSE(input.TryPop(value));
  EXPECT_TRUE(output.TryPush(7));
  EXPECT_TRUE(input.TryPop(value));
  EXPECT_EQ(value, 7U);
}

TEST(BroadcastRingBufferTest, OverrunSkipsOverwrittenMessages) {
  feedhub::BroadcastRingBuffer<std::uint64_t, 4> ring;
  feedhub::BroadcastRingBuffer<std::uint64_t, 4>::ConsumerCursor cursor{
      ring};
  for (std::uint64_t value = 0; value < 5; ++value) {
    ring.Publish(value);
  }

  std::uint64_t value = 0;
  EXPECT_EQ(cursor.TryRead(value),
            feedhub::BroadcastReadStatus::kOverrun);
  EXPECT_EQ(cursor.read_seq(), 1U);
  for (std::uint64_t expected = 1; expected < 5; ++expected) {
    EXPECT_EQ(cursor.TryRead(value),
              feedhub::BroadcastReadStatus::kRead);
    EXPECT_EQ(value, expected);
  }
}

TEST(BroadcastRingBufferTest, PreservesPartialWordPayload) {
  feedhub::BroadcastRingBuffer<Payload, 4> ring;
  feedhub::BroadcastRingBuffer<Payload, 4>::ConsumerCursor cursor{ring};
  const Payload expected = MakePayload(0x123456789ULL);
  ring.Publish(expected);

  Payload actual{};
  EXPECT_EQ(cursor.TryRead(actual),
            feedhub::BroadcastReadStatus::kRead);
  EXPECT_EQ(actual, expected);
}

TEST(BroadcastRingBufferTest, ConcurrentBroadcastHasNoTornMessages) {
  constexpr std::uint64_t kMessageCount = 5'000'000;
  constexpr std::size_t kConsumerCount = 3;
  constexpr std::size_t kCapacity = 1024;
  feedhub::BroadcastRingBuffer<Payload, kCapacity> ring;

  std::atomic<bool> start{false};
  std::atomic<bool> done{false};
  std::atomic<std::size_t> ready_count{0};
  std::array<std::atomic<std::uint64_t>, kConsumerCount> read_counts{};
  std::array<std::atomic<std::uint64_t>, kConsumerCount> overrun_counts{};
  std::array<std::atomic<std::uint64_t>, kConsumerCount> torn_counts{};
  std::array<std::atomic<std::uint64_t>, kConsumerCount>
      ordering_errors{};
  std::array<std::jthread, kConsumerCount> consumers;

  for (std::size_t consumer_index = 0;
       consumer_index < kConsumerCount;
       ++consumer_index) {
    consumers[consumer_index] =
        std::jthread([&, consumer_index](std::stop_token stop) {
          feedhub::BroadcastRingBuffer<Payload, kCapacity>::ConsumerCursor
              cursor{ring};
          ready_count.fetch_add(1, std::memory_order_release);
          while (!start.load(std::memory_order_acquire)) {
            std::this_thread::yield();
          }

          bool has_previous = false;
          std::uint64_t previous = 0;
          bool delayed = false;
          while (!stop.stop_requested()) {
            if (consumer_index == kConsumerCount - 1 && !delayed) {
              while (ring.write_seq() < kCapacity * 2) {
                std::this_thread::yield();
              }
              delayed = true;
            }

            Payload payload{};
            const auto status = cursor.TryRead(payload);
            if (status == feedhub::BroadcastReadStatus::kRead) {
              std::uint64_t sequence = 0;
              if (!TryDecodePayload(payload, sequence)) {
                torn_counts[consumer_index].fetch_add(
                    1, std::memory_order_relaxed);
              }
              if (has_previous && sequence <= previous) {
                ordering_errors[consumer_index].fetch_add(
                    1, std::memory_order_relaxed);
              }
              previous = sequence;
              has_previous = true;
              read_counts[consumer_index].fetch_add(
                  1, std::memory_order_relaxed);
            } else if (status ==
                       feedhub::BroadcastReadStatus::kOverrun) {
              overrun_counts[consumer_index].fetch_add(
                  1, std::memory_order_relaxed);
            } else if (done.load(std::memory_order_acquire)) {
              break;
            } else {
              for (std::size_t spin = 0;
                   spin <= consumer_index * 8;
                   ++spin) {
                std::this_thread::yield();
              }
            }
          }
        });
  }

  while (ready_count.load(std::memory_order_acquire) < kConsumerCount) {
    std::this_thread::yield();
  }
  start.store(true, std::memory_order_release);
  for (std::uint64_t sequence = 0; sequence < kMessageCount; ++sequence) {
    ring.Publish(MakePayload(sequence));
  }
  done.store(true, std::memory_order_release);
  for (auto& consumer : consumers) {
    consumer.join();
  }

  std::uint64_t total_read = 0;
  for (std::size_t index = 0; index < kConsumerCount; ++index) {
    EXPECT_GT(read_counts[index].load(std::memory_order_relaxed), 0U);
    EXPECT_EQ(torn_counts[index].load(std::memory_order_relaxed), 0U);
    EXPECT_EQ(
        ordering_errors[index].load(std::memory_order_relaxed), 0U);
    total_read += read_counts[index].load(std::memory_order_relaxed);
  }
  EXPECT_GT(total_read, 0U);
  EXPECT_GT(overrun_counts[kConsumerCount - 1].load(
                std::memory_order_relaxed),
            0U);
  EXPECT_EQ(ring.write_seq(), kMessageCount);
}

}  // namespace

