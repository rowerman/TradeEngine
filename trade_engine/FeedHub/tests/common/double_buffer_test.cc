#include <atomic>
#include <chrono>
#include <optional>
#include <thread>

#include <gtest/gtest.h>

#include "feedhub/common/double_buffer.h"

namespace {

TEST(DoubleBufferTest, ReadersObserveWholeSlotsAcrossUpdates) {
  feedhub::DoubleBuffer<int> buffer{1};
  std::optional<feedhub::DoubleBuffer<int>::ReadGuard> old_reader;
  old_reader.emplace(buffer.AcquireRead());

  std::atomic<bool> update_finished{false};
  std::jthread writer([&] {
    buffer.Update(2);
    buffer.Update(3);
    update_finished.store(true, std::memory_order_release);
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  EXPECT_FALSE(update_finished.load(std::memory_order_acquire));
  EXPECT_EQ(**old_reader, 1);

  old_reader.reset();
  writer.join();
  EXPECT_TRUE(update_finished.load(std::memory_order_acquire));

  const auto current = buffer.AcquireRead();
  EXPECT_EQ(*current, 3);
}

TEST(DoubleBufferTest, ConcurrentReadersNeverObservePartialUpdates) {
  constexpr int kUpdates = 100'000;
  feedhub::DoubleBuffer<int> buffer{0};
  std::atomic<bool> done{false};
  std::atomic<int> errors{0};
  std::jthread reader([&] {
    while (!done.load(std::memory_order_acquire)) {
      const auto value = buffer.AcquireRead();
      if (*value < 0 || *value > kUpdates) {
        errors.fetch_add(1, std::memory_order_relaxed);
      }
    }
  });

  for (int value = 1; value <= kUpdates; ++value) {
    buffer.Update(value);
  }
  done.store(true, std::memory_order_release);
  reader.join();
  EXPECT_EQ(errors.load(std::memory_order_relaxed), 0);
  EXPECT_EQ(*buffer.AcquireRead(), kUpdates);
}

}  // namespace
