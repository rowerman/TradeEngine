#include <atomic>
#include <cstdint>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "telemetry/metrics_registry.h"

namespace {

constexpr std::uint64_t kSecondNs = 1'000'000'000ULL;

TEST(MetricsRegistryTest,
     ExportsModuleCountersQueueRiskAndLatencyMetrics) {
  telemetry::MetricsRegistry registry;
  registry.RecordEvent(
      telemetry::MetricsModule::kOms, 3);
  registry.RecordEvent(
      telemetry::MetricsModule::kRiskGate, 2);
  registry.SetQueueDepth(
      telemetry::MetricsModule::kMatchCore, 17);
  registry.RecordBackpressure(
      telemetry::MetricsModule::kFeedHub, 4);
  registry.RecordRiskDecision(true);
  registry.RecordRiskDecision(true);
  registry.RecordRiskDecision(true);
  registry.RecordRiskDecision(false);

  constexpr std::uint64_t kNow = 20 * kSecondNs;
  registry.RecordLatencyAt(
      telemetry::MetricsLatency::kRisk, 100, kNow);
  registry.RecordLatencyAt(
      telemetry::MetricsLatency::kRisk, 200, kNow);
  registry.RecordLatencyAt(
      telemetry::MetricsLatency::kRisk, 300, kNow);
  registry.RecordLatencyAt(
      telemetry::MetricsLatency::kMatch, 42, kNow);

  const std::string output = registry.ExportPrometheus();
  EXPECT_NE(
      output.find(
          "tradeengine_module_events_total{module=\"oms\"} 3\n"),
      std::string::npos);
  EXPECT_NE(
      output.find(
          "tradeengine_module_events_total{"
          "module=\"riskgate\"} 2\n"),
      std::string::npos);
  EXPECT_NE(
      output.find(
          "tradeengine_queue_depth{"
          "module=\"matchcore\"} 17\n"),
      std::string::npos);
  EXPECT_NE(
      output.find(
          "tradeengine_queue_backpressure_total{"
          "module=\"feedhub\"} 4\n"),
      std::string::npos);
  EXPECT_NE(
      output.find(
          "tradeengine_risk_decisions_total 4\n"),
      std::string::npos);
  EXPECT_NE(
      output.find(
          "tradeengine_risk_rejections_total 1\n"),
      std::string::npos);
  EXPECT_NE(
      output.find(
          "tradeengine_risk_rejection_ratio "
          "0.250000000\n"),
      std::string::npos);
  EXPECT_EQ(
      registry.LatencyP99At(
          telemetry::MetricsLatency::kRisk, kNow),
      300U);
  EXPECT_EQ(
      registry.LatencyP99At(
          telemetry::MetricsLatency::kMatch, kNow),
      42U);
}

TEST(MetricsRegistryTest,
     SlidingWindowExpiresOldSamplesAndAcceptsNewOnes) {
  telemetry::MetricsRegistry registry;
  constexpr std::uint64_t kFirstWindow = 20 * kSecondNs;
  for (std::uint64_t value = 1; value <= 100; ++value) {
    registry.RecordLatencyAt(
        telemetry::MetricsLatency::kRisk, value,
        kFirstWindow);
  }

  EXPECT_EQ(
      registry.LatencySampleCountAt(
          telemetry::MetricsLatency::kRisk, kFirstWindow),
      100U);
  EXPECT_EQ(
      registry.LatencyP99At(
          telemetry::MetricsLatency::kRisk, kFirstWindow),
      99U);

  constexpr std::uint64_t kExpiredWindow =
      30 * kSecondNs;
  EXPECT_EQ(
      registry.LatencySampleCountAt(
          telemetry::MetricsLatency::kRisk,
          kExpiredWindow),
      0U);
  EXPECT_EQ(
      registry.LatencyP99At(
          telemetry::MetricsLatency::kRisk,
          kExpiredWindow),
      0U);

  registry.RecordLatencyAt(
      telemetry::MetricsLatency::kRisk, 7,
      kExpiredWindow);
  EXPECT_EQ(
      registry.LatencySampleCountAt(
          telemetry::MetricsLatency::kRisk,
          kExpiredWindow),
      1U);
  EXPECT_EQ(
      registry.LatencyP99At(
          telemetry::MetricsLatency::kRisk,
          kExpiredWindow),
      7U);
}

TEST(MetricsRegistryTest,
     HandlesMaximumLatencyAndInvalidEnumValues) {
  telemetry::MetricsRegistry registry;
  registry.RecordLatencyAt(
      telemetry::MetricsLatency::kEndToEnd,
      std::numeric_limits<std::uint64_t>::max(),
      40 * kSecondNs);
  EXPECT_GT(
      registry.LatencyP99At(
          telemetry::MetricsLatency::kEndToEnd,
          40 * kSecondNs),
      0U);

  registry.RecordEvent(
      static_cast<telemetry::MetricsModule>(255), 1);
  registry.SetQueueDepth(
      static_cast<telemetry::MetricsModule>(255), 9);
  registry.RecordBackpressure(
      static_cast<telemetry::MetricsModule>(255), 1);
  registry.RecordLatencyAt(
      static_cast<telemetry::MetricsLatency>(255), 9,
      40 * kSecondNs);
  EXPECT_EQ(
      registry.LatencyP99At(
          static_cast<telemetry::MetricsLatency>(255),
          40 * kSecondNs),
      0U);
  EXPECT_EQ(
      registry.LatencySampleCountAt(
          static_cast<telemetry::MetricsLatency>(255),
          40 * kSecondNs),
      0U);

  const auto oob_module =
      static_cast<telemetry::MetricsModule>(
          telemetry::kMetricsModuleCount);
  const auto oob_latency =
      static_cast<telemetry::MetricsLatency>(
          telemetry::kMetricsLatencyCount);
  registry.RecordEvent(oob_module, 1);
  registry.SetQueueDepth(oob_module, 9);
  registry.RecordBackpressure(oob_module, 1);
  registry.RecordLatencyAt(oob_latency, 9, 40 * kSecondNs);
  EXPECT_EQ(
      registry.LatencyP99At(oob_latency, 40 * kSecondNs),
      0U);
  EXPECT_EQ(
      registry.LatencySampleCountAt(
          oob_latency, 40 * kSecondNs),
      0U);

  registry.RecordLatency(
      telemetry::MetricsLatency::kRisk, 123);
  EXPECT_EQ(
      registry.LatencySampleCount(
          telemetry::MetricsLatency::kRisk),
      1U);
  EXPECT_EQ(
      registry.LatencyP99(
          telemetry::MetricsLatency::kRisk),
      123U);
}

TEST(MetricsRegistryTest,
     ConcurrentWritersAccumulateWithoutBlockingScrapes) {
  telemetry::MetricsRegistry registry;
  constexpr std::size_t kWriterCount = 4;
  constexpr std::size_t kIterations = 5000;
  constexpr std::uint64_t kSampleTime = 12 * kSecondNs;

  std::atomic<bool> writers_done{false};
  std::thread scraper([&] {
    while (!writers_done.load(std::memory_order_acquire)) {
      const std::string output =
          registry.ExportPrometheus();
      EXPECT_NE(
          output.find("tradeengine_module_events_total"),
          std::string::npos);
    }
  });

  std::vector<std::thread> writers;
  writers.reserve(kWriterCount);
  for (std::size_t writer = 0;
       writer < kWriterCount; ++writer) {
    writers.emplace_back([&, writer] {
      for (std::size_t index = 0;
           index < kIterations; ++index) {
        registry.RecordEvent(
            telemetry::MetricsModule::kMatchCore);
        registry.RecordLatencyAt(
            telemetry::MetricsLatency::kMatch,
            (writer * kIterations + index) % 400,
            kSampleTime);
      }
    });
  }
  for (std::thread& writer : writers) {
    writer.join();
  }
  writers_done.store(true, std::memory_order_release);
  scraper.join();

  const std::string output = registry.ExportPrometheus();
  constexpr std::uint64_t kExpected =
      kWriterCount * kIterations;
  EXPECT_NE(
      output.find(
          "tradeengine_module_events_total{"
          "module=\"matchcore\"} " +
          std::to_string(kExpected) + "\n"),
      std::string::npos);
  EXPECT_EQ(
      registry.LatencySampleCountAt(
          telemetry::MetricsLatency::kMatch,
          kSampleTime),
      kExpected);
}

TEST(MetricsRegistryTest,
     ExportsRaftModulesAndStorageLatencyMetrics) {
  telemetry::MetricsRegistry registry;
  registry.RecordEvent(
      telemetry::MetricsModule::kRaftKv, 11);
  registry.SetQueueDepth(
      telemetry::MetricsModule::kRaftKv, 5);
  registry.RecordBackpressure(
      telemetry::MetricsModule::kRaftKv, 2);

  registry.RecordEvent(
      telemetry::MetricsModule::kRaftPd, 13);
  registry.SetQueueDepth(
      telemetry::MetricsModule::kRaftPd, 6);
  registry.RecordBackpressure(
      telemetry::MetricsModule::kRaftPd, 3);

  registry.RecordEvent(
      telemetry::MetricsModule::kRaftProxy, 17);
  registry.SetQueueDepth(
      telemetry::MetricsModule::kRaftProxy, 8);
  registry.RecordBackpressure(
      telemetry::MetricsModule::kRaftProxy, 4);

  constexpr std::uint64_t kWindow = 50 * kSecondNs;
  for (std::uint64_t value = 1; value <= 100; ++value) {
    registry.RecordLatencyAt(
        telemetry::MetricsLatency::kRaftCommit, value,
        kWindow);
  }
  registry.RecordLatencyAt(
      telemetry::MetricsLatency::kRaftApply, 120, kWindow);
  registry.RecordLatencyAt(
      telemetry::MetricsLatency::kRaftApply, 240, kWindow);
  registry.RecordLatencyAt(
      telemetry::MetricsLatency::kStorageTxn, 88, kWindow);

  EXPECT_EQ(
      registry.LatencySampleCountAt(
          telemetry::MetricsLatency::kRaftCommit, kWindow),
      100U);
  EXPECT_EQ(
      registry.LatencyP99At(
          telemetry::MetricsLatency::kRaftCommit, kWindow),
      99U);
  EXPECT_EQ(
      registry.LatencySampleCountAt(
          telemetry::MetricsLatency::kRaftApply, kWindow),
      2U);
  EXPECT_EQ(
      registry.LatencyP99At(
          telemetry::MetricsLatency::kRaftApply, kWindow),
      240U);
  EXPECT_EQ(
      registry.LatencySampleCountAt(
          telemetry::MetricsLatency::kStorageTxn, kWindow),
      1U);
  EXPECT_EQ(
      registry.LatencyP99At(
          telemetry::MetricsLatency::kStorageTxn, kWindow),
      88U);

  constexpr std::uint64_t kExpired = 60 * kSecondNs;
  EXPECT_EQ(
      registry.LatencySampleCountAt(
          telemetry::MetricsLatency::kRaftCommit, kExpired),
      0U);
  EXPECT_EQ(
      registry.LatencyP99At(
          telemetry::MetricsLatency::kRaftCommit, kExpired),
      0U);

  registry.RecordLatency(
      telemetry::MetricsLatency::kRaftCommit, 111);
  registry.RecordLatency(
      telemetry::MetricsLatency::kRaftApply, 122);
  registry.RecordLatency(
      telemetry::MetricsLatency::kStorageTxn, 133);

  const std::string output = registry.ExportPrometheus();
  EXPECT_NE(
      output.find(
          "tradeengine_module_events_total{"
          "module=\"raftkv\"} 11\n"),
      std::string::npos);
  EXPECT_NE(
      output.find(
          "tradeengine_queue_depth{"
          "module=\"raftkv\"} 5\n"),
      std::string::npos);
  EXPECT_NE(
      output.find(
          "tradeengine_queue_backpressure_total{"
          "module=\"raftkv\"} 2\n"),
      std::string::npos);

  EXPECT_NE(
      output.find(
          "tradeengine_module_events_total{"
          "module=\"raftpd\"} 13\n"),
      std::string::npos);
  EXPECT_NE(
      output.find(
          "tradeengine_queue_depth{"
          "module=\"raftpd\"} 6\n"),
      std::string::npos);
  EXPECT_NE(
      output.find(
          "tradeengine_queue_backpressure_total{"
          "module=\"raftpd\"} 3\n"),
      std::string::npos);

  EXPECT_NE(
      output.find(
          "tradeengine_module_events_total{"
          "module=\"raftproxy\"} 17\n"),
      std::string::npos);
  EXPECT_NE(
      output.find(
          "tradeengine_queue_depth{"
          "module=\"raftproxy\"} 8\n"),
      std::string::npos);
  EXPECT_NE(
      output.find(
          "tradeengine_queue_backpressure_total{"
          "module=\"raftproxy\"} 4\n"),
      std::string::npos);

  EXPECT_NE(
      output.find(
          "tradeengine_latency_p99_nanoseconds{"
          "stage=\"raft_commit\"} 111\n"),
      std::string::npos);
  EXPECT_NE(
      output.find(
          "tradeengine_latency_window_samples{"
          "stage=\"raft_commit\"} 1\n"),
      std::string::npos);
  EXPECT_NE(
      output.find(
          "tradeengine_latency_p99_nanoseconds{"
          "stage=\"raft_apply\"} 122\n"),
      std::string::npos);
  EXPECT_NE(
      output.find(
          "tradeengine_latency_window_samples{"
          "stage=\"raft_apply\"} 1\n"),
      std::string::npos);
  EXPECT_NE(
      output.find(
          "tradeengine_latency_p99_nanoseconds{"
          "stage=\"storage_txn\"} 133\n"),
      std::string::npos);
  EXPECT_NE(
      output.find(
          "tradeengine_latency_window_samples{"
          "stage=\"storage_txn\"} 1\n"),
      std::string::npos);
}

}  // namespace
