#include "telemetry/clock.h"
#include "telemetry/latency_tracker.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace {

constexpr std::size_t kIterations = 100'000;
constexpr std::size_t kSamples = 9;

TEST(LatencyTrackerPerformanceTest, RecordStageStaysBelowTwentyFiveNanoseconds) {
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
  GTEST_SKIP() << "Sanitizer 插桩会显著放大时间戳开销";
#endif
  const auto calibration =
      telemetry::CalibrateTsc(std::chrono::milliseconds{2});
  if (!calibration) {
    GTEST_SKIP() << "当前平台不支持可校准的 TSC";
  }

  const telemetry::LatencyTracker tracker{*calibration};
  trading::TraceAndOrderMeta meta{};
  const auto measure = [&meta](auto record) {
    double best_ns_per_stage = std::numeric_limits<double>::max();
    for (std::size_t sample = 0; sample < kSamples; ++sample) {
      const std::uint64_t started_ns = telemetry::NowNs();
      for (std::size_t i = 0; i < kIterations; ++i) {
        record(static_cast<telemetry::Stage>(i & 3U));
      }
      const std::uint64_t elapsed_ns =
          telemetry::NowNs() - started_ns;
      best_ns_per_stage = std::min(
          best_ns_per_stage,
          static_cast<double>(elapsed_ns) /
              static_cast<double>(kIterations));
    }
    return best_ns_per_stage;
  };

  const double calibrated_ns = measure([&tracker, &meta](
                                           telemetry::Stage stage) {
    tracker.RecordStage(meta, stage);
  });
  EXPECT_LE(calibrated_ns, 25.0);

  if constexpr (telemetry::kDefaultUseRdtsc) {
    const double default_ns = measure([&meta](telemetry::Stage stage) {
      telemetry::RecordStage(meta, stage);
    });
    EXPECT_LE(default_ns, 25.0);
  }
}

}  // namespace
