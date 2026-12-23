#include "telemetry/latency_tracker.h"

namespace telemetry {
namespace {

// 首次需要默认 RDTSC 时完成一次进程内校准。
const TscCalibration& DefaultTscCalibration() noexcept {
  static const TscCalibration calibration =
      CalibrateTsc().value_or(TscCalibration{});
  return calibration;
}

}  // namespace

void RecordStage(
    trading::TraceAndOrderMeta& meta,
    Stage stage) noexcept {
  // 构建期开关消除每次打点的时钟模式判断。
  if constexpr (kDefaultUseRdtsc) {
    const TscCalibration& calibration = DefaultTscCalibration();
    RecordStage(
        meta,
        stage,
        calibration.valid() ? NowNs(calibration) : NowNs());
    return;
  }
  RecordStage(meta, stage, NowNs());
}

LatencyTracker::LatencyTracker() noexcept {
  if constexpr (kDefaultUseRdtsc) {
    calibration_ = DefaultTscCalibration();
  }
}

LatencyTracker::LatencyTracker(TscCalibration calibration) noexcept
    : calibration_(calibration) {}

void LatencyTracker::RecordStage(
    trading::TraceAndOrderMeta& meta,
    Stage stage) const noexcept {
  const std::uint64_t timestamp_ns =
      calibration_.valid() ? NowNs(calibration_) : NowNs();
  telemetry::RecordStage(meta, stage, timestamp_ns);
}

}  // namespace telemetry
