#pragma once

#include <chrono>
#include <cstdint>
#include <optional>

namespace telemetry {

#ifndef TELEMETRY_ENABLE_RDTSC
#define TELEMETRY_ENABLE_RDTSC 0
#endif

inline constexpr bool kDefaultUseRdtsc = TELEMETRY_ENABLE_RDTSC != 0;

// 基于 TSC 的时钟锚点；无效值表示应退回系统单调时钟。
struct TscCalibration {
  std::uint64_t cycles_per_second{0};
  std::uint64_t anchor_tsc{0};
  std::uint64_t anchor_ns{0};
  std::uint64_t nanoseconds_per_cycle_q32{0};

  [[nodiscard]] constexpr bool valid() const noexcept {
    return cycles_per_second >= 100'000'000 &&
           cycles_per_second <= 10'000'000'000 &&
           anchor_ns != 0 &&
           nanoseconds_per_cycle_q32 != 0;
  }
};

// 返回 CLOCK_MONOTONIC_RAW 的纳秒值，不受时间墙钟调整影响。
[[nodiscard]] std::uint64_t NowNs() noexcept;

// 校准 x86 TSC；未提供 RDTSC 指令或采样异常时返回空值。
[[nodiscard]] std::optional<TscCalibration> CalibrateTsc(
    std::chrono::microseconds sample_window =
        std::chrono::milliseconds{10}) noexcept;

// 使用校准锚点读取纳秒；锚点无效或平台不支持时退回 NowNs()。
[[nodiscard]] std::uint64_t NowNs(
    const TscCalibration& calibration) noexcept;

}  // namespace telemetry
