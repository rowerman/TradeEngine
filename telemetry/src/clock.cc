#include "telemetry/clock.h"

#include <algorithm>
#include <limits>
#include <time.h>

#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#include <x86intrin.h>

__extension__ using UInt128 = unsigned __int128;
#endif

namespace telemetry {
namespace {

#if defined(__x86_64__) || defined(__i386__)
bool HasRdtsc() noexcept {
  unsigned int eax = 0;
  unsigned int ebx = 0;
  unsigned int ecx = 0;
  unsigned int edx = 0;
  if (__get_cpuid(1U, &eax, &ebx, &ecx, &edx) == 0) {
    return false;
  }
  return (edx & (1U << 4U)) != 0;
}

std::uint64_t ReadTsc() noexcept {
  return __rdtsc();
}
#endif

}  // namespace

std::uint64_t NowNs() noexcept {
  timespec value{};
  if (clock_gettime(CLOCK_MONOTONIC_RAW, &value) != 0) {
    return 0;
  }
  return static_cast<std::uint64_t>(value.tv_sec) * 1'000'000'000ULL +
         static_cast<std::uint64_t>(value.tv_nsec);
}

std::optional<TscCalibration> CalibrateTsc(
    std::chrono::microseconds sample_window) noexcept {
#if defined(__x86_64__) || defined(__i386__)
  if (sample_window.count() <= 0 || !HasRdtsc()) {
    return std::nullopt;
  }

  constexpr std::int64_t kMinimumWindowUs = 100;
  constexpr std::int64_t kMaximumWindowUs = 1'000'000;
  const std::int64_t requested_us = std::clamp<std::int64_t>(
      sample_window.count(), kMinimumWindowUs, kMaximumWindowUs);
  const std::uint64_t window_ns =
      static_cast<std::uint64_t>(requested_us) * 1'000ULL;

  // 用忙等采样同一时间区间内的 TSC 与系统单调时钟增量。
  const std::uint64_t start_ns = NowNs();
  const std::uint64_t start_tsc = ReadTsc();
  std::uint64_t end_ns = start_ns;
  while (end_ns - start_ns < window_ns) {
    end_ns = NowNs();
  }
  const std::uint64_t end_tsc = ReadTsc();

  const std::uint64_t elapsed_ns = end_ns - start_ns;
  const std::uint64_t elapsed_tsc = end_tsc - start_tsc;
  if (start_ns == 0 || elapsed_ns == 0 || elapsed_tsc == 0) {
    return std::nullopt;
  }

  const UInt128 frequency_scaled =
      static_cast<UInt128>(elapsed_tsc) * 1'000'000'000ULL +
      elapsed_ns / 2;
  const std::uint64_t cycles_per_second =
      static_cast<std::uint64_t>(frequency_scaled / elapsed_ns);
  const UInt128 nanoseconds_per_cycle_scaled =
      (static_cast<UInt128>(1'000'000'000ULL) << 32U) +
      cycles_per_second / 2;
  const std::uint64_t nanoseconds_per_cycle_q32 =
      static_cast<std::uint64_t>(
          nanoseconds_per_cycle_scaled / cycles_per_second);
  const TscCalibration calibration{
      .cycles_per_second = cycles_per_second,
      .anchor_tsc = start_tsc,
      .anchor_ns = start_ns,
      .nanoseconds_per_cycle_q32 = nanoseconds_per_cycle_q32,
  };
  if (!calibration.valid()) {
    return std::nullopt;
  }
  return calibration;
#else
  (void)sample_window;
  return std::nullopt;
#endif
}

std::uint64_t NowNs(const TscCalibration& calibration) noexcept {
  if (!calibration.valid()) {
    return NowNs();
  }

#if defined(__x86_64__) || defined(__i386__)
  const std::uint64_t elapsed_tsc = ReadTsc() - calibration.anchor_tsc;
  const UInt128 scaled_elapsed =
      static_cast<UInt128>(elapsed_tsc) *
      calibration.nanoseconds_per_cycle_q32;
  const UInt128 elapsed_ns_scaled = scaled_elapsed >> 32U;
  constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
  if (elapsed_ns_scaled > kMax - calibration.anchor_ns) {
    return kMax;
  }
  return calibration.anchor_ns +
         static_cast<std::uint64_t>(elapsed_ns_scaled);
#else
  return NowNs();
#endif
}

}  // namespace telemetry
