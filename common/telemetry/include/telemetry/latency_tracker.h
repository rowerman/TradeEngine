#pragma once

#include <cstdint>

#include "telemetry/clock.h"
#include "trading_common/types.h"

namespace telemetry {

enum class Stage : std::uint8_t {
  kIngress = 0,
  kRisk = 1,
  kMatch = 2,
  kEgress = 3,
};

// 写入调用方采集的时间戳；未知阶段不修改元数据。
inline void RecordStage(
    trading::TraceAndOrderMeta& meta,
    Stage stage,
    std::uint64_t timestamp_ns) noexcept {
  switch (stage) {
    case Stage::kIngress:
      meta.ts_ingress_ns = timestamp_ns;
      break;
    case Stage::kRisk:
      meta.ts_risk_ns = timestamp_ns;
      break;
    case Stage::kMatch:
      meta.ts_match_ns = timestamp_ns;
      break;
    case Stage::kEgress:
      meta.ts_egress_ns = timestamp_ns;
      break;
  }
}

// 使用默认时钟写入一个阶段时间戳。
void RecordStage(
    trading::TraceAndOrderMeta& meta,
    Stage stage) noexcept;

// 按阶段写入订单全链路元数据；默认时钟由构建期 RDTSC 开关决定。
class LatencyTracker {
 public:
  LatencyTracker() noexcept;
  explicit LatencyTracker(TscCalibration calibration) noexcept;

  // 使用当前时钟或已注入的校准 TSC 写入一个阶段时间戳。
  void RecordStage(trading::TraceAndOrderMeta& meta,
                   Stage stage) const noexcept;

 private:
  TscCalibration calibration_{};
};

}  // namespace telemetry
