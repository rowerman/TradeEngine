#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>

#include "riskgate/common/double_buffer.h"
#include "riskgate/common/risk_config.h"

namespace {

using RiskConfig = riskgate::RiskConfig;
using SymbolLimitConfig = riskgate::SymbolLimitConfig;

RiskConfig MakeConfig(std::uint64_t version) {
  RiskConfig config;
  config.version = version;
  config.max_order_qty = 1'000'000;
  config.max_order_notional = 10'000'000;
  config.max_cancel_ratio_bps =
      8000 + static_cast<std::uint32_t>(version);
  config.symbol_limits.emplace(
      7, SymbolLimitConfig{
             .prev_close_price =
                 90'000 + static_cast<trading::Price>(version * 10),
             .upper_limit_price =
                 100'000 + static_cast<trading::Price>(version * 10),
             .lower_limit_price =
                 80'000 + static_cast<trading::Price>(version * 10),
             .tick_size = trading::kPriceTick,
         });
  return config;
}

TEST(DoubleBufferTest, ExistingGuardKeepsOriginalSnapshot) {
  riskgate::DoubleBuffer<RiskConfig> buffer(MakeConfig(1));
  const auto old_guard = buffer.AcquireRead();

  buffer.Update(MakeConfig(2));

  EXPECT_EQ(old_guard->version, 1U);
  EXPECT_EQ(old_guard->symbol_limits.at(7).upper_limit_price, 100'010);
  const auto current_guard = buffer.AcquireRead();
  EXPECT_EQ(current_guard->version, 2U);
  EXPECT_EQ(current_guard->symbol_limits.at(7).upper_limit_price, 100'020);
}

TEST(DoubleBufferTest, MovedGuardKeepsSnapshotUntilFinalDestruction) {
  riskgate::DoubleBuffer<RiskConfig> buffer(MakeConfig(1));
  auto guard = buffer.AcquireRead();
  const auto moved_guard = std::move(guard);

  buffer.Update(MakeConfig(2));

  EXPECT_EQ(moved_guard->version, 1U);
  const auto current_guard = buffer.AcquireRead();
  EXPECT_EQ(current_guard->version, 2U);
}

TEST(DoubleBufferTest, ConcurrentReadersObserveCoherentConfig) {
  riskgate::DoubleBuffer<RiskConfig> buffer(MakeConfig(0));
  std::atomic<bool> stop{false};
  std::atomic<int> failures{0};
  std::atomic<std::uint64_t> read_count{0};
  std::array<std::jthread, 4> readers;

  for (auto& reader : readers) {
    reader = std::jthread([&] {
      while (!stop.load(std::memory_order_acquire)) {
        const auto guard = buffer.AcquireRead();
        read_count.fetch_add(1, std::memory_order_relaxed);

        const auto expected_delta =
            static_cast<trading::Price>(guard->version * 10);
        const auto limit = guard->symbol_limits.find(7);
        if (limit == guard->symbol_limits.end() ||
            limit->second.prev_close_price != 90'000 + expected_delta ||
            limit->second.upper_limit_price != 100'000 + expected_delta ||
            limit->second.lower_limit_price != 80'000 + expected_delta ||
            guard->max_cancel_ratio_bps !=
                8000 + static_cast<std::uint32_t>(guard->version)) {
          failures.fetch_add(1, std::memory_order_relaxed);
        }
      }
    });
  }

  for (std::uint64_t version = 1; version <= 50; ++version) {
    buffer.Update(MakeConfig(version));
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  stop.store(true, std::memory_order_release);
  for (auto& reader : readers) {
    reader.join();
  }

  EXPECT_EQ(failures.load(std::memory_order_relaxed), 0);
  EXPECT_GT(read_count.load(std::memory_order_relaxed), 0U);
}

}  // namespace
