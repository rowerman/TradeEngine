#include "te/tracing/clock.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <time.h>

namespace {

using te::tracing::ClockInfo;
using te::tracing::ClockSource;
using te::tracing::TraceClock;

bool Check(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "%s\n", message);
  }
  return condition;
}

bool ReadMonotonicRaw(std::uint64_t* value) {
  timespec ts{};
  if (::clock_gettime(CLOCK_MONOTONIC_RAW, &ts) != 0) {
    return false;
  }
  const auto seconds = static_cast<std::uint64_t>(ts.tv_sec);
  *value = seconds * UINT64_C(1000000000) +
           static_cast<std::uint64_t>(ts.tv_nsec);
  return true;
}

std::uint64_t AddSaturated(std::uint64_t lhs, std::uint64_t rhs) {
  if (rhs > UINT64_MAX - lhs) {
    return UINT64_MAX;
  }
  return lhs + rhs;
}

std::uint64_t Difference(std::uint64_t lhs, std::uint64_t rhs) {
  return lhs >= rhs ? lhs - rhs : rhs - lhs;
}

bool TestClockSourceText() {
  struct Case {
    const char* text;
    std::size_t length;
    bool expected;
  };
  const Case cases[] = {
      {"tsc", 3, true},
      {"tsc\n", 4, true},
      {"tsc ", 4, true},
      {"\ttsc\r\n", 6, false},
      {"tsc\0", 4, false},
      {" tsc", 4, false},
      {"tsc\r\n", 5, true},
      {"hpet", 4, false},
      {"acpi_pm", 7, false},
      {"tsc_alt", 7, false},
      {"", 0, false},
      {nullptr, 0, false},
  };

  bool ok = true;
  for (const Case& test_case : cases) {
    ok = Check(TraceClock::ClockSourceTextIsTsc(
                   test_case.text, test_case.length) == test_case.expected,
               "clocksource text parsing returned an unexpected result") &&
         ok;
  }
  return ok;
}

bool TestFixedPointConversion() {
  bool ok = Check(TraceClock::CyclesToNs(7, UINT64_C(48), 4) == 21,
                  "fixed-point conversion failed an exact case");
  ok = Check(TraceClock::CyclesToNs(0, UINT64_C(48), 4) == 0,
             "zero-cycle conversion did not return zero") &&
       ok;
  ok = Check(TraceClock::CyclesToNs(7, 0, 4) == 0,
             "zero-multiplier conversion did not return zero") &&
       ok;

  constexpr std::uint64_t kThreeGhzMultiplier = UINT64_C(1431655765);
  const std::uint64_t one_second =
      TraceClock::CyclesToNs(UINT64_C(3000000000), kThreeGhzMultiplier, 32);
  ok = Check(Difference(one_second, UINT64_C(1000000000)) <= 2,
             "fixed-point conversion lost substantial rate accuracy") &&
       ok;

  const std::uint64_t large_delta = TraceClock::CyclesToNs(
      UINT64_C(1000000000000000000), kThreeGhzMultiplier, 32);
  ok = Check(
           Difference(large_delta, UINT64_C(333333333333333333)) <=
               UINT64_C(100000000),
           "large fixed-point conversion exceeded 64-bit intermediate range") &&
       ok;

  ok = Check(TraceClock::CyclesToNs(UINT64_MAX, UINT64_MAX, 0) ==
                 UINT64_MAX,
             "fixed-point conversion did not saturate an overflowing result") &&
       ok;
  ok = Check(TraceClock::CyclesToNs(UINT64_MAX, UINT64_MAX, 64) ==
                 UINT64_MAX - 1,
             "128-bit fixed-point multiplication overflowed") &&
       ok;
  ok = Check(TraceClock::CyclesToNs(UINT64_MAX, UINT64_MAX, 128) == 0,
             "out-of-range fixed-point shift was not handled safely") &&
       ok;
  return ok;
}

bool TestConcurrentUse() {
  constexpr std::size_t kThreadCount = 4;
  constexpr std::size_t kSamplesPerThread = 20000;
  std::array<bool, kThreadCount> thread_ok{};
  std::atomic<std::size_t> ready{0};
  std::atomic<bool> start{false};
  std::array<std::thread, kThreadCount> workers;

  for (std::size_t index = 0; index < workers.size(); ++index) {
    workers[index] = std::thread([&, index] {
      ready.fetch_add(1, std::memory_order_release);
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }

      const ClockInfo info = TraceClock::Info();
      bool ok =
          info.source == TraceClock::Source() &&
          TraceClock::UsingTsc() ==
              (info.source == ClockSource::kInvariantTsc) &&
          (!TraceClock::UsingTsc() ||
           (info.invariant_tsc && info.clocksource_is_tsc &&
            info.tsc_freq_hz != 0));

      std::uint64_t previous = TraceClock::NowNs();
      for (std::size_t sample = 0; sample < kSamplesPerThread; ++sample) {
        const std::uint64_t current = TraceClock::NowNs();
        if (current < previous) {
          ok = false;
        }
        previous = current;
      }
      thread_ok[index] = ok;
    });
  }

  while (ready.load(std::memory_order_acquire) != kThreadCount) {
    std::this_thread::yield();
  }
  start.store(true, std::memory_order_release);
  for (std::thread& worker : workers) {
    worker.join();
  }

  bool ok = true;
  for (const bool result : thread_ok) {
    ok = Check(result,
               "concurrent clock use failed consistency or monotonicity") &&
         ok;
  }
  return ok;
}

bool TestSequentialMonotonicity() {
  bool ok = true;
  std::uint64_t previous = TraceClock::NowNs();
  for (std::size_t sample = 0; sample < 100000; ++sample) {
    const std::uint64_t current = TraceClock::NowNs();
    if (current < previous) {
      ok = false;
    }
    previous = current;
  }
  return Check(ok, "100,000 sequential clock samples moved backwards");
}

bool TestImmediateAlignment() {
  constexpr std::uint64_t kToleranceNs = UINT64_C(2000000);
  for (unsigned attempt = 0; attempt < 3; ++attempt) {
    std::uint64_t raw_before = 0;
    std::uint64_t raw_after = 0;
    if (!ReadMonotonicRaw(&raw_before)) {
      continue;
    }
    const std::uint64_t clock = TraceClock::NowNs();
    if (!ReadMonotonicRaw(&raw_after)) {
      continue;
    }
    const bool not_too_early =
        AddSaturated(clock, kToleranceNs) >= raw_before;
    const bool not_too_late =
        AddSaturated(raw_after, kToleranceNs) >= clock;
    if (not_too_early && not_too_late) {
      return true;
    }
  }
  return Check(false, "NowNs was not aligned with CLOCK_MONOTONIC_RAW");
}

bool TestSleepDrift() {
  constexpr std::uint64_t kToleranceNs = UINT64_C(2000000);
  for (unsigned attempt = 0; attempt < 3; ++attempt) {
    std::uint64_t raw_start = 0;
    std::uint64_t raw_end = 0;
    if (!ReadMonotonicRaw(&raw_start)) {
      continue;
    }
    const std::uint64_t trace_start = TraceClock::NowNs();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const std::uint64_t trace_end = TraceClock::NowNs();
    if (!ReadMonotonicRaw(&raw_end)) {
      continue;
    }
    if (raw_end <= raw_start || trace_end < trace_start) {
      continue;
    }

    const std::uint64_t raw_delta = raw_end - raw_start;
    const std::uint64_t trace_delta = trace_end - trace_start;
    if (Difference(raw_delta, trace_delta) <= kToleranceNs) {
      return true;
    }
  }
  return Check(false,
               "NowNs drifted from CLOCK_MONOTONIC_RAW across a sleep");
}

void PrintClockInfo() {
  const ClockInfo info = TraceClock::Info();
  const char* source =
      info.source == ClockSource::kInvariantTsc ? "invariant_tsc"
                                                : "monotonic_raw";
  std::printf(
      "ClockInfo: source=%s invariant_tsc=%s clocksource_is_tsc=%s "
      "tsc_freq_hz=%llu\n",
      source, info.invariant_tsc ? "true" : "false",
      info.clocksource_is_tsc ? "true" : "false",
      static_cast<unsigned long long>(info.tsc_freq_hz));
}

}  // namespace

int main() {
  bool ok = TestClockSourceText();
  ok = TestFixedPointConversion() && ok;
  ok = TestConcurrentUse() && ok;
  ok = TestSequentialMonotonicity() && ok;
  ok = TestImmediateAlignment() && ok;
  ok = TestSleepDrift() && ok;
  PrintClockInfo();
  return ok ? 0 : 1;
}
