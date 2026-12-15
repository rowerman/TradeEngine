#include "telemetry/clock.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>

namespace {

TEST(ClockTest, MonotonicRawClockNeverRegresses) {
  std::uint64_t previous = telemetry::NowNs();
  ASSERT_GT(previous, 0U);

  bool monotonic = true;
  for (int i = 0; i < 100'000; ++i) {
    const std::uint64_t current = telemetry::NowNs();
    monotonic = monotonic && current >= previous;
    previous = current;
  }

  EXPECT_TRUE(monotonic);
}

TEST(ClockTest, RejectsZeroCalibrationWindow) {
  EXPECT_FALSE(telemetry::CalibrateTsc(std::chrono::microseconds{0}));
}

TEST(ClockTest, CalibratedTscProducesMonotonicNanoseconds) {
  const auto calibration =
      telemetry::CalibrateTsc(std::chrono::milliseconds{2});
  if (!calibration) {
    GTEST_SKIP() << "当前平台不支持可校准的 TSC";
  }

  const std::uint64_t first = telemetry::NowNs(*calibration);
  ASSERT_GT(first, 0U);
  EXPECT_GE(calibration->cycles_per_second, 100'000'000U);
  EXPECT_LE(calibration->cycles_per_second, 10'000'000'000U);
  EXPECT_NE(calibration->nanoseconds_per_cycle_q32, 0U);

  std::uint64_t previous = first;
  bool monotonic = true;
  for (int i = 0; i < 10'000; ++i) {
    const std::uint64_t current = telemetry::NowNs(*calibration);
    monotonic = monotonic && current >= previous;
    previous = current;
  }
  EXPECT_TRUE(monotonic);

  const std::uint64_t raw_started_ns = telemetry::NowNs();
  const std::uint64_t tsc_started_ns = telemetry::NowNs(*calibration);
  std::uint64_t raw_finished_ns = raw_started_ns;
  while (raw_finished_ns - raw_started_ns < 1'000'000) {
    raw_finished_ns = telemetry::NowNs();
  }
  const std::uint64_t tsc_finished_ns = telemetry::NowNs(*calibration);

  const std::uint64_t raw_elapsed_ns =
      raw_finished_ns - raw_started_ns;
  const std::uint64_t tsc_elapsed_ns =
      tsc_finished_ns - tsc_started_ns;
  const std::uint64_t difference_ns =
      raw_elapsed_ns > tsc_elapsed_ns
          ? raw_elapsed_ns - tsc_elapsed_ns
          : tsc_elapsed_ns - raw_elapsed_ns;
  EXPECT_LE(difference_ns, raw_elapsed_ns / 20);
}

TEST(ClockTest, InvalidCalibrationFallsBackToMonotonicRawClock) {
  const std::uint64_t first =
      telemetry::NowNs(telemetry::TscCalibration{});
  const std::uint64_t second =
      telemetry::NowNs(telemetry::TscCalibration{});

  EXPECT_GT(first, 0U);
  EXPECT_GE(second, first);
}

}  // namespace
