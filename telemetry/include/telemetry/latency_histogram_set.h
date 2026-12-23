#pragma once

#include <array>
#include <cstdint>
#include <iosfwd>

#include "telemetry/hdr_histogram.h"
#include "trading_common/types.h"

namespace telemetry {

enum class LatencyMetric : std::uint8_t {
  kRisk = 0,
  kMatch = 1,
  kEndToEnd = 2,
};

// 统一维护 T_risk、T_match、T_e2e 三组延迟分布。
class LatencyHistogramSet {
 public:
  LatencyHistogramSet() = default;

  // 根据阶段时间戳计算有效且非负的延迟。
  void Record(const trading::TraceAndOrderMeta& meta) noexcept;
  void Record(LatencyMetric metric, std::uint64_t latency_ns) noexcept;
  void Merge(const LatencyHistogramSet& other) noexcept;
  void Reset() noexcept;
  [[nodiscard]] std::uint64_t Count(LatencyMetric metric) const noexcept;

  void DumpReport(std::ostream& os) const;
  void DumpCsv(std::ostream& os) const;

 private:
  std::array<HdrHistogram, 3> histograms_;
};

}  // namespace telemetry
