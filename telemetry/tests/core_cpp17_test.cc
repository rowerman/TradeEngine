static_assert(
    __cplusplus == 201703L,
    "telemetry_core consumer test must compile as C++17");

#if defined(__has_include)
#if __has_include("trading_common/types.h")
#error "telemetry::core must not expose trading_common headers"
#endif
#endif

#include <cstdint>
#include <iostream>
#include <sstream>
#include <string>

#include "telemetry/clock.h"
#include "telemetry/hdr_histogram.h"
#include "telemetry/metrics_http_server.h"
#include "telemetry/metrics_registry.h"
#include "telemetry/thread_affinity.h"

namespace {

bool Expect(bool condition, const char* message) {
  if (!condition) {
    std::cerr << "C++17 telemetry::core check failed: " << message << '\n';
    return false;
  }
  return true;
}

}  // namespace

int main() {
  const std::uint64_t now = telemetry::NowNs();
  if (!Expect(now > 0, "NowNs() returned non-positive timestamp")) {
    return 1;
  }

  telemetry::HdrHistogram histogram;
  histogram.RecordValue(120);
  histogram.RecordValue(4096);
  if (!Expect(histogram.Count() == 2U, "HdrHistogram count mismatch") ||
      !Expect(histogram.Min() == 120U, "HdrHistogram min mismatch") ||
      !Expect(histogram.Max() == 4096U, "HdrHistogram max mismatch") ||
      !Expect(histogram.ValueAtPercentile(50.0) == 120U,
              "HdrHistogram P50 mismatch")) {
    return 1;
  }
  std::ostringstream csv;
  histogram.DumpCsv(csv);
  if (!Expect(csv.str().find("latency,2,") != std::string::npos,
              "HdrHistogram CSV output mismatch")) {
    return 1;
  }

  telemetry::MetricsRegistry registry;
  registry.RecordEvent(telemetry::MetricsModule::kOms, 5);
  registry.SetQueueDepth(telemetry::MetricsModule::kMatchCore, 3);
  registry.RecordBackpressure(telemetry::MetricsModule::kFeedHub, 1);
  registry.RecordRiskDecision(true);
  registry.RecordLatencyAt(telemetry::MetricsLatency::kEndToEnd, 250, now);
  if (!Expect(registry.LatencySampleCountAt(
                  telemetry::MetricsLatency::kEndToEnd, now) == 1U,
              "MetricsRegistry sample count mismatch") ||
      !Expect(registry.LatencyP99At(
                  telemetry::MetricsLatency::kEndToEnd, now) == 250U,
              "MetricsRegistry P99 mismatch")) {
    return 1;
  }
  const std::string prom = registry.ExportPrometheus();
  if (!Expect(prom.find("tradeengine_module_events_total{module=\"oms\"} 5") !=
                  std::string::npos,
              "Prometheus output missing oms counter")) {
    return 1;
  }

  telemetry::MetricsHttpServerOptions options;
  options.port = 0;
  telemetry::MetricsHttpServer server(registry, options);
  if (!Expect(server.Start(), "MetricsHttpServer failed to start") ||
      !Expect(server.IsRunning(), "MetricsHttpServer not running") ||
      !Expect(server.BoundPort() != 0, "MetricsHttpServer port not bound")) {
    server.Stop();
    return 1;
  }
  server.Stop();
  if (!Expect(!server.IsRunning(), "MetricsHttpServer still running after Stop")) {
    return 1;
  }

  std::ostringstream affinity_log;
  if (!Expect(!telemetry::PinCurrentThread(-1, &affinity_log),
              "PinCurrentThread(-1) should fail") ||
      !Expect(!affinity_log.str().empty(),
              "PinCurrentThread(-1) should write log")) {
    return 1;
  }

  return 0;
}
