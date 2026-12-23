#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace telemetry {

enum class MetricsModule : std::uint8_t {
  kOms = 0,
  kRiskGate = 1,
  kMatchCore = 2,
  kFeedHub = 3,
  kRaftKv = 4,
  kRaftPd = 5,
  kRaftProxy = 6,
};

inline constexpr std::size_t kMetricsModuleCount = 7;

enum class MetricsLatency : std::uint8_t {
  kRisk = 0,
  kMatch = 1,
  kEndToEnd = 2,
  kRaftCommit = 3,
  kRaftApply = 4,
  kStorageTxn = 5,
};

inline constexpr std::size_t kMetricsLatencyCount = 6;

// 供各模块热路径写入的固定槽位指标表；记录接口不加锁、不分配内存。
class MetricsRegistry {
 public:
  static constexpr std::uint64_t kLatencyWindowNs =
      10'000'000'000ULL;

  MetricsRegistry();
  ~MetricsRegistry();

  MetricsRegistry(const MetricsRegistry&) = delete;
  MetricsRegistry& operator=(const MetricsRegistry&) = delete;
  MetricsRegistry(MetricsRegistry&&) = delete;
  MetricsRegistry& operator=(MetricsRegistry&&) = delete;

  // 累加模块完成事件数。
  void RecordEvent(MetricsModule module,
                   std::uint64_t count = 1) noexcept;

  // 更新模块当前队列水位。
  void SetQueueDepth(MetricsModule module,
                     std::uint64_t depth) noexcept;

  // 累加因队列满等原因产生的背压次数。
  void RecordBackpressure(
      MetricsModule module,
      std::uint64_t count = 1) noexcept;

  // 记录一次风控结论；拒绝结论同时累加拒单计数。
  void RecordRiskDecision(bool accepted) noexcept;

  // 使用系统单调时钟记录延迟。
  void RecordLatency(MetricsLatency metric,
                     std::uint64_t latency_ns) noexcept;

  // 使用调用方时间戳记录延迟，时间戳应单调递增。
  void RecordLatencyAt(
      MetricsLatency metric,
      std::uint64_t latency_ns,
      std::uint64_t timestamp_ns) noexcept;

  // 计算当前 10 秒滑窗内的 P99 和样本数；空窗口或非法指标返回 0。
  [[nodiscard]] std::uint64_t LatencyP99(
      MetricsLatency metric) const noexcept;
  [[nodiscard]] std::uint64_t LatencyP99At(
      MetricsLatency metric,
      std::uint64_t timestamp_ns) const noexcept;
  [[nodiscard]] std::uint64_t LatencySampleCount(
      MetricsLatency metric) const noexcept;
  [[nodiscard]] std::uint64_t LatencySampleCountAt(
      MetricsLatency metric,
      std::uint64_t timestamp_ns) const noexcept;

  // 导出 Prometheus 0.0.4 文本格式快照。
  [[nodiscard]] std::string ExportPrometheus() const;

 private:
  struct AtomicCounter {
    alignas(64) std::atomic<std::uint64_t> value{0};
  };

  struct LatencyWindow;

  static std::size_t ModuleIndex(MetricsModule module) noexcept;
  static std::size_t LatencyIndex(MetricsLatency metric) noexcept;

  std::array<AtomicCounter, kMetricsModuleCount> events_{};
  std::array<AtomicCounter, kMetricsModuleCount> queue_depths_{};
  std::array<AtomicCounter, kMetricsModuleCount> backpressure_{};
  AtomicCounter risk_decisions_{};
  AtomicCounter risk_rejections_{};
  std::array<std::unique_ptr<LatencyWindow>, kMetricsLatencyCount>
      latency_windows_{};
};

}  // namespace telemetry
