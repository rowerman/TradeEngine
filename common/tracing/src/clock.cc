#include "te/tracing/clock.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>

#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#endif

namespace te::tracing {
namespace {

#if defined(__SIZEOF_INT128__)
__extension__ using WideUnsigned = unsigned __int128;

constexpr std::uint32_t kFixedPointShift = 32;
constexpr long kCalibrationWindowNanoseconds = 8000000L;
constexpr std::uint64_t kMinTscFrequencyHz = UINT64_C(1000000);
constexpr std::uint64_t kMaxTscFrequencyHz = UINT64_C(100000000000);
constexpr unsigned kCalibrationAttempts = 3;
constexpr unsigned kTscBracketAttempts = 4;
constexpr unsigned kSleepAttemptLimit = 8;
#endif

constexpr std::uint64_t kNanosecondsPerSecond = UINT64_C(1000000000);

bool IsClockSourceWhitespace(char value) noexcept {
  return value == ' ' || value == '\t' || value == '\n' || value == '\r' ||
         value == '\f' || value == '\v';
}

bool ReadMonotonicRawNs(std::uint64_t* value) noexcept {
  timespec ts{};
  if (::clock_gettime(CLOCK_MONOTONIC_RAW, &ts) != 0) {
    return false;
  }
  if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000L) {
    return false;
  }

  const auto seconds = static_cast<std::uint64_t>(ts.tv_sec);
  if (seconds > UINT64_MAX / kNanosecondsPerSecond) {
    return false;
  }
  const auto nanoseconds = static_cast<std::uint64_t>(ts.tv_nsec);
  const auto seconds_ns = seconds * kNanosecondsPerSecond;
  if (nanoseconds > UINT64_MAX - seconds_ns) {
    return false;
  }
  *value = seconds_ns + nanoseconds;
  return true;
}

bool HasInvariantTsc() noexcept {
#if defined(__x86_64__) || defined(__i386__)
  constexpr unsigned kExtendedLeaf = 0x80000000u;
  constexpr unsigned kInvariantTscLeaf = 0x80000007u;
  if (__get_cpuid_max(kExtendedLeaf, nullptr) < kInvariantTscLeaf) {
    return false;
  }

  unsigned eax = 0;
  unsigned ebx = 0;
  unsigned ecx = 0;
  unsigned edx = 0;
  __cpuid(kInvariantTscLeaf, eax, ebx, ecx, edx);
  static_cast<void>(eax);
  static_cast<void>(ebx);
  static_cast<void>(ecx);
  return (edx & (1u << 8)) != 0;
#else
  return false;
#endif
}

bool ReadCurrentClocksourceIsTsc() noexcept {
  constexpr char kPath[] =
      "/sys/devices/system/clocksource/clocksource0/current_clocksource";
  const int fd = ::open(kPath, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return false;
  }

  char buffer[64]{};
  std::size_t length = 0;
  for (;;) {
    ssize_t bytes_read = 0;
    do {
      bytes_read = ::read(fd, buffer + length, sizeof(buffer) - length);
    } while (bytes_read < 0 && errno == EINTR);

    if (bytes_read == 0) {
      ::close(fd);
      return length > 0 &&
             TraceClock::ClockSourceTextIsTsc(buffer, length);
    }
    if (bytes_read < 0) {
      ::close(fd);
      return false;
    }

    const auto bytes_read_size = static_cast<std::size_t>(bytes_read);
    if (bytes_read_size >= sizeof(buffer) - length) {
      ::close(fd);
      return false;
    }
    length += bytes_read_size;
  }
}

std::uint64_t ReadTsc() noexcept {
#if defined(__x86_64__) || defined(__i386__)
  unsigned low = 0;
  unsigned high = 0;
  __asm__ __volatile__("rdtsc" : "=a"(low), "=d"(high));
  return (static_cast<std::uint64_t>(high) << 32) |
         static_cast<std::uint64_t>(low);
#else
  return 0;
#endif
}

#if defined(__SIZEOF_INT128__)
std::uint64_t ReadTscSerialized() noexcept {
#if defined(__x86_64__) || defined(__i386__)
  unsigned low = 0;
  unsigned high = 0;
  __asm__ __volatile__("lfence\n\trdtsc"
                       : "=a"(low), "=d"(high)
                       :
                       : "memory");
  return (static_cast<std::uint64_t>(high) << 32) |
         static_cast<std::uint64_t>(low);
#else
  return 0;
#endif
}

void SleepCalibrationWindow() noexcept {
  timespec remaining{0, kCalibrationWindowNanoseconds};
  for (unsigned attempt = 0; attempt < kSleepAttemptLimit; ++attempt) {
    timespec request = remaining;
    timespec unslept{};
    if (::nanosleep(&request, &unslept) == 0) {
      return;
    }
    if (errno != EINTR) {
      return;
    }
    remaining = unslept;
    if (remaining.tv_sec == 0 && remaining.tv_nsec == 0) {
      return;
    }
  }
}
#endif

std::uint64_t ConvertCyclesToNs(std::uint64_t delta_cycles,
                                std::uint64_t ns_per_tsc_mul,
                                std::uint32_t shift) noexcept {
#if defined(__SIZEOF_INT128__)
  if (delta_cycles == 0 || ns_per_tsc_mul == 0) {
    return 0;
  }

  const WideUnsigned product =
      static_cast<WideUnsigned>(delta_cycles) * ns_per_tsc_mul;
  WideUnsigned converted = 0;
  if (shift == 0) {
    converted = product;
  } else if (shift < 128) {
    converted = product >> shift;
  } else {
    return 0;
  }

  if (converted > UINT64_MAX) {
    return UINT64_MAX;
  }
  return static_cast<std::uint64_t>(converted);
#else
  static_cast<void>(delta_cycles);
  static_cast<void>(ns_per_tsc_mul);
  static_cast<void>(shift);
  return 0;
#endif
}

std::uint64_t AddWithoutOverflow(std::uint64_t base,
                                 std::uint64_t delta) noexcept {
  if (delta > UINT64_MAX - base) {
    return UINT64_MAX;
  }
  return base + delta;
}

std::uint64_t ClampThreadMonotonic(std::uint64_t value) noexcept {
  thread_local std::uint64_t last_ns = 0;
  if (value < last_ns) {
    return last_ns;
  }
  last_ns = value;
  return value;
}

struct CalibrationResult {
  bool succeeded;
  std::uint64_t tsc_frequency_hz;
  std::uint64_t ns_per_tsc_mul;
  std::uint32_t shift;
  std::uint64_t base_tsc;
  std::uint64_t base_ns;
};

#if defined(__SIZEOF_INT128__)
struct TscBracket {
  bool valid;
  std::uint64_t midpoint_tsc;
  std::uint64_t width_tsc;
  std::uint64_t midpoint_raw_ns;
};

TscBracket SampleTscBracket() noexcept {
  TscBracket best{false, 0, UINT64_MAX, 0};
  for (unsigned attempt = 0; attempt < kTscBracketAttempts; ++attempt) {
    const std::uint64_t tsc0 = ReadTscSerialized();
    std::uint64_t raw_ns = 0;
    if (!ReadMonotonicRawNs(&raw_ns)) {
      continue;
    }
    const std::uint64_t tsc1 = ReadTscSerialized();
    if (tsc1 < tsc0) {
      continue;
    }

    const std::uint64_t width_tsc = tsc1 - tsc0;
    if (!best.valid || width_tsc < best.width_tsc) {
      best.valid = true;
      best.midpoint_tsc = tsc0 + width_tsc / 2;
      best.width_tsc = width_tsc;
      best.midpoint_raw_ns = raw_ns;
    }
  }
  return best;
}
#endif

CalibrationResult CalibrateTsc() noexcept {
#if !defined(__SIZEOF_INT128__)
  return CalibrationResult{false, 0, 0, 0, 0, 0};
#else
  for (unsigned attempt = 0; attempt < kCalibrationAttempts; ++attempt) {
    const TscBracket start = SampleTscBracket();
    if (!start.valid) {
      continue;
    }

    SleepCalibrationWindow();

    const TscBracket end = SampleTscBracket();
    if (!end.valid) {
      continue;
    }
    if (end.midpoint_tsc <= start.midpoint_tsc ||
        end.midpoint_raw_ns <= start.midpoint_raw_ns) {
      continue;
    }

    const std::uint64_t delta_tsc =
        end.midpoint_tsc - start.midpoint_tsc;
    const std::uint64_t delta_raw_ns =
        end.midpoint_raw_ns - start.midpoint_raw_ns;
    if (delta_raw_ns <
        static_cast<std::uint64_t>(kCalibrationWindowNanoseconds / 2)) {
      continue;
    }

    const WideUnsigned frequency =
        static_cast<WideUnsigned>(delta_tsc) * kNanosecondsPerSecond /
        delta_raw_ns;
    if (frequency < kMinTscFrequencyHz ||
        frequency > kMaxTscFrequencyHz) {
      continue;
    }

    const WideUnsigned multiplier =
        ((static_cast<WideUnsigned>(delta_raw_ns) << kFixedPointShift) +
         delta_tsc / 2) /
        delta_tsc;
    if (multiplier == 0 || multiplier > UINT64_MAX) {
      continue;
    }

    return CalibrationResult{
        true,
        static_cast<std::uint64_t>(frequency),
        static_cast<std::uint64_t>(multiplier),
        kFixedPointShift,
        end.midpoint_tsc,
        end.midpoint_raw_ns,
    };
  }

  return CalibrationResult{false, 0, 0, 0, 0, 0};
#endif
}

}  // namespace

struct TraceClock::Impl {
  ClockInfo info;
  std::uint64_t ns_per_tsc_mul;
  std::uint32_t shift;
  std::uint64_t base_tsc;
  std::uint64_t base_ns;

  Impl() noexcept
      : info{ClockSource::kMonotonicRaw, HasInvariantTsc(),
             ReadCurrentClocksourceIsTsc(), 0},
        ns_per_tsc_mul(0),
        shift(0),
        base_tsc(0),
        base_ns(0) {
    if (!info.invariant_tsc || !info.clocksource_is_tsc) {
      return;
    }

    const CalibrationResult calibration = CalibrateTsc();
    if (!calibration.succeeded) {
      return;
    }
    info.source = ClockSource::kInvariantTsc;
    info.tsc_freq_hz = calibration.tsc_frequency_hz;
    ns_per_tsc_mul = calibration.ns_per_tsc_mul;
    shift = calibration.shift;
    base_tsc = calibration.base_tsc;
    base_ns = calibration.base_ns;
  }
};

const TraceClock::Impl& TraceClock::State() noexcept {
  static const Impl state;
  return state;
}

bool TraceClock::ClockSourceTextIsTsc(const char* text,
                                      std::size_t len) noexcept {
  if (text == nullptr) {
    return false;
  }
  while (len > 0 && IsClockSourceWhitespace(text[len - 1])) {
    --len;
  }
  return len == 3 && text[0] == 't' && text[1] == 's' && text[2] == 'c';
}

std::uint64_t TraceClock::CyclesToNs(std::uint64_t delta_cycles,
                                     std::uint64_t ns_per_tsc_mul,
                                     std::uint32_t shift) noexcept {
  return ConvertCyclesToNs(delta_cycles, ns_per_tsc_mul, shift);
}

ClockInfo TraceClock::Info() noexcept {
  return State().info;
}

ClockSource TraceClock::Source() noexcept {
  return State().info.source;
}

bool TraceClock::UsingTsc() noexcept {
  return State().info.source == ClockSource::kInvariantTsc;
}

std::uint64_t TraceClock::MonotonicRawNs() noexcept {
  std::uint64_t value = 0;
  if (!ReadMonotonicRawNs(&value)) {
    return 0;
  }
  return value;
}

std::uint64_t TraceClock::NowNs() noexcept {
  const Impl& state = State();
  std::uint64_t value = 0;
  if (state.info.source == ClockSource::kInvariantTsc) {
    const std::uint64_t cycles = ReadTsc();
    if (cycles < state.base_tsc) {
      value = state.base_ns;
    } else {
      const std::uint64_t delta_cycles = cycles - state.base_tsc;
      const std::uint64_t delta_ns = ConvertCyclesToNs(
          delta_cycles, state.ns_per_tsc_mul, state.shift);
      value = AddWithoutOverflow(state.base_ns, delta_ns);
    }
  } else if (!ReadMonotonicRawNs(&value)) {
    value = 0;
  }
  return ClampThreadMonotonic(value);
}

}  // namespace te::tracing
