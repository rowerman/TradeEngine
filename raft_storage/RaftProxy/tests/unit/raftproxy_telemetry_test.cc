#include <gtest/gtest.h>

#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "raftproxy/txn/txn_coordinator.h"
#include "telemetry/metrics_registry.h"

namespace raftproxy {
namespace {

template <typename T>
T RunTask(Task<T> task) {
  auto driver = DriveTask(std::move(task));
  driver.Resume();
  if (!driver.Done()) {
    throw std::runtime_error("任务未完成");
  }
  return std::move(driver).Result();
}

class FixedTimestampOracle final : public TxnTimestampOracle {
 public:
  Task<StatusOr<std::uint64_t>> GetTimestamp() override {
    co_return std::uint64_t{100};
  }
};

class FailingBackend final : public TxnCoordinatorBackend,
                             public TxnBackend {
 public:
  Task<StatusOr<RegionRoute>> LocateRegion(
      std::string_view) override {
    RegionRoute route;
    route.region_id = 1;
    co_return route;
  }

  Task<StatusOr<KvResponse>> Get(
      std::string_view, std::string_view) override {
    KvResponse response;
    response.status = KvResponseStatus::kNotFound;
    co_return response;
  }

  Task<StatusOr<KvResponse>> Get(
      std::string_view) override {
    co_return co_await Get({}, {});
  }

  Task<StatusOr<KvScanResult>> Scan(
      std::string_view, std::string_view,
      std::size_t) override {
    KvScanResult result;
    result.status = KvResponseStatus::kNotFound;
    co_return result;
  }

  Task<raftkv::Status> AtomicBatch(
      std::string_view, std::vector<KvWriteEntry>,
      std::vector<KvCondition>) override {
    co_return raftkv::Status::IOError("backend unavailable");
  }
};

class NoopLockResolver final : public TxnLockResolver {
 public:
  Task<raftkv::Status> Resolve(
      std::string_view, const MvccLockRecord&,
      std::string_view, std::uint64_t) override {
    co_return raftkv::Status::OK();
  }
};

TEST(RaftProxyTelemetryTest, ExportsTransactionFailureMetrics) {
  telemetry::MetricsRegistry metrics;
  FixedTimestampOracle oracle;
  FailingBackend backend;
  NoopLockResolver resolver;
  TxnContext context(&oracle, &backend, &resolver);
  TxnCoordinator coordinator(&oracle, &backend, &resolver);
  coordinator.SetMetricsRegistry(&metrics);

  ASSERT_TRUE(RunTask(context.Begin()).ok());
  ASSERT_TRUE(context.Set("account", "balance").ok());
  EXPECT_FALSE(RunTask(coordinator.Prewrite(&context)).ok());

  const std::string exported = metrics.ExportPrometheus();
  EXPECT_NE(
      exported.find(
          "tradeengine_module_events_total{module=\"raftproxy\"} 1"),
      std::string::npos);
  EXPECT_NE(
      exported.find(
          "tradeengine_queue_backpressure_total"
          "{module=\"raftproxy\"} 1"),
      std::string::npos);
  EXPECT_NE(
      exported.find(
          "tradeengine_latency_window_samples"
          "{stage=\"storage_txn\"} 1"),
      std::string::npos);
}

}  // namespace
}  // namespace raftproxy
