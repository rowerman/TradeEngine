#ifndef TE_TRACING_CLOCK_H
#define TE_TRACING_CLOCK_H

#include <cstddef>
#include <cstdint>

namespace te::tracing {

enum class ClockSource : std::uint8_t {
  kMonotonicRaw = 0,
  kInvariantTsc = 1,
};

struct ClockInfo {
  ClockSource source;
  bool invariant_tsc;
  bool clocksource_is_tsc;
  std::uint64_t tsc_freq_hz;
};

class TraceClock final {
 public:
  // Call once at startup to warm up calibration off the hot path.
  static ClockInfo Info() noexcept;
  static ClockSource Source() noexcept;
  static bool UsingTsc() noexcept;
  static std::uint64_t MonotonicRawNs() noexcept;
  // Per-thread monotonic via a TLS clamp; not strict across threads.
  static std::uint64_t NowNs() noexcept;

  static std::uint64_t CyclesToNs(std::uint64_t delta_cycles,
                                  std::uint64_t ns_per_tsc_mul,
                                  std::uint32_t shift) noexcept;
  static bool ClockSourceTextIsTsc(const char* text,
                                   std::size_t len) noexcept;

 private:
  struct Impl;
  static const Impl& State() noexcept;
};

}  // namespace te::tracing

#endif
