#include "te/tracing/config.h"
#include "te/tracing/flight_recorder.h"
#include "te/tracing/macros.h"
#include "te/tracing/span.h"

#if TE_TRACING_ENABLED
#include "te/tracing/clock.h"
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <time.h>
#include <vector>

#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#endif

#if defined(__GNUC__) || defined(__clang__)
#define TE_TRACING_BENCH_NOINLINE __attribute__((noinline))
#else
#define TE_TRACING_BENCH_NOINLINE
#endif

namespace {

using te::tracing::FlightRecorder;
using te::tracing::RecorderConfig;
using te::tracing::RecorderStats;
using te::tracing::TraceId;
using te::tracing::TraceRecord;

static_assert(__cplusplus == 201703L,
              "F4.3 benchmark must compile as C++17");

inline constexpr TraceId kTraceIdBase = UINT64_C(0x100000000);
inline constexpr std::uint64_t kTraceIdSalt = UINT64_C(0xD1B54A32D192ED03);
inline constexpr std::uint64_t kDefaultTimedBatches = 128;
inline constexpr std::uint64_t kDefaultEventsPerBatch = 1024;
inline constexpr std::uint64_t kDefaultWarmupBatches = 2;
inline constexpr std::uint64_t kSmokeTimedBatches = 8;
inline constexpr std::uint64_t kSmokeEventsPerBatch = 1000;
inline constexpr std::uint64_t kSmokeWarmupBatches = 1;
inline constexpr std::uint64_t kRecorderReorderWindowNs = 0;
inline constexpr std::uint64_t kRecorderIdleGraceNs = 0;
inline constexpr std::uint64_t kRecorderPollIntervalUs = 50;
inline constexpr std::size_t kRecorderMaxDrainPerBuffer = 2048;

volatile std::uint64_t g_volatile_sink = 0;

inline void DoNotOptimize(std::uint64_t value) noexcept {
#if defined(__GNUC__) || defined(__clang__)
  __asm__ volatile("" : : "g"(value) : "memory");
#else
  g_volatile_sink = value;
#endif
}

std::uint64_t ReadMonotonicRawNs() {
  timespec timestamp{};
  if (::clock_gettime(CLOCK_MONOTONIC_RAW, &timestamp) != 0 ||
      timestamp.tv_sec < 0 || timestamp.tv_nsec < 0 ||
      timestamp.tv_nsec >= 1'000'000'000L) {
    throw std::runtime_error("clock_gettime(CLOCK_MONOTONIC_RAW) failed");
  }
  return static_cast<std::uint64_t>(timestamp.tv_sec) *
             UINT64_C(1000000000) +
         static_cast<std::uint64_t>(timestamp.tv_nsec);
}

std::string TrimAscii(std::string value) {
  const std::size_t first = value.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) {
    return {};
  }
  const std::size_t last = value.find_last_not_of(" \t\r\n");
  return value.substr(first, last - first + 1);
}

std::string ReadCpuModel() {
  std::ifstream input("/proc/cpuinfo");
  std::string line;
  constexpr const char* kModelPrefix = "model name";
  constexpr std::size_t kModelPrefixLength = 10;
  while (std::getline(input, line)) {
    if (line.compare(0, kModelPrefixLength, kModelPrefix) != 0) {
      continue;
    }
    const std::size_t separator = line.find(':');
    if (separator != std::string::npos) {
      std::string model = TrimAscii(line.substr(separator + 1));
      if (!model.empty()) {
        return model;
      }
    }
  }
  return "unknown";
}

std::string ReadKernelClocksource() {
  std::ifstream input(
      "/sys/devices/system/clocksource/clocksource0/current_clocksource");
  std::string clocksource;
  if (std::getline(input, clocksource)) {
    clocksource = TrimAscii(clocksource);
  }
  return clocksource.empty() ? "unknown" : clocksource;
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

struct SystemInfo {
  std::string cpu_model;
  std::string kernel_clocksource;
  bool invariant_tsc;
  unsigned int hardware_threads;
};

SystemInfo ReadSystemInfo() {
  return SystemInfo{
      ReadCpuModel(),
      ReadKernelClocksource(),
      HasInvariantTsc(),
      std::thread::hardware_concurrency()};
}

[[maybe_unused]] TE_TRACING_BENCH_NOINLINE std::uint64_t RunBaselineEvents(
    std::uint64_t start_index,
    std::uint64_t event_count) noexcept {
  TraceId trace_id = kTraceIdBase + start_index;
  std::uint64_t arg0 = start_index;
  std::uint64_t arg1 = arg0 ^ kTraceIdSalt;
  for (std::uint64_t index = 0; index < event_count; ++index) {
    trace_id = kTraceIdBase + start_index + index;
    arg0 = start_index + index;
    arg1 = arg0 ^ (trace_id + kTraceIdSalt);
    DoNotOptimize(trace_id);
    DoNotOptimize(arg0);
    DoNotOptimize(arg1);
  }
  return trace_id ^ arg0 ^ arg1;
}

[[maybe_unused]] TE_TRACING_BENCH_NOINLINE std::uint64_t
RunInstrumentedEvents(std::uint64_t start_index,
                      std::uint64_t event_count) noexcept {
  [[maybe_unused]] constexpr te::tracing::SpanId kParentSpanId =
      UINT64_C(0x123456789ABCDEF0);
  [[maybe_unused]] constexpr std::uint16_t kEventId = 0x4301;
  [[maybe_unused]] constexpr std::uint8_t kModuleId = 0x43;

  TraceId trace_id = kTraceIdBase + start_index;
  std::uint64_t arg0 = start_index;
  std::uint64_t arg1 = arg0 ^ kTraceIdSalt;
  for (std::uint64_t index = 0; index < event_count; ++index) {
    trace_id = kTraceIdBase + start_index + index;
    arg0 = start_index + index;
    arg1 = arg0 ^ (trace_id + kTraceIdSalt);
    TE_TRACE_INSTANT(
        trace_id, kParentSpanId, kEventId, kModuleId, arg0, arg1);
    DoNotOptimize(trace_id);
    DoNotOptimize(arg0);
    DoNotOptimize(arg1);
  }
  return trace_id ^ arg0 ^ arg1;
}

using EventLoopFn = std::uint64_t (*)(std::uint64_t, std::uint64_t);

struct Workload {
  std::uint64_t timed_batches;
  std::uint64_t events_per_batch;
  std::uint64_t warmup_batches;
};

struct TimingResult {
  bool valid = false;
  std::uint64_t batches = 0;
  std::uint64_t events_per_batch = 0;
  std::uint64_t total_events = 0;
  std::uint64_t total_ns = 0;
  double mean_ns_per_event = 0.0;
  double median_ns_per_event = 0.0;
  std::uint64_t emitted = 0;
  std::uint64_t dropped = 0;
};

struct ModeResult {
  const char* name;
  TimingResult timing;
};

template <typename AfterBatchFn>
void RunWarmup(const Workload& workload,
               EventLoopFn event_loop,
               AfterBatchFn&& after_batch) {
  std::uint64_t completed = 0;
  for (std::uint64_t batch = 0; batch < workload.warmup_batches; ++batch) {
    g_volatile_sink =
        g_volatile_sink ^ event_loop(completed, workload.events_per_batch);
    completed += workload.events_per_batch;
    after_batch(completed);
  }
}

template <typename AfterBatchFn>
TimingResult MeasureBatches(const Workload& workload,
                            std::uint64_t start_index,
                            EventLoopFn event_loop,
                            AfterBatchFn&& after_batch) {
  TimingResult result;
  result.batches = workload.timed_batches;
  result.events_per_batch = workload.events_per_batch;
  result.total_events =
      workload.timed_batches * workload.events_per_batch;

  std::vector<double> batch_ns_per_event;
  batch_ns_per_event.reserve(
      static_cast<std::size_t>(workload.timed_batches));
  std::uint64_t completed = start_index;
  for (std::uint64_t batch = 0; batch < workload.timed_batches; ++batch) {
    const std::uint64_t begin_ns = ReadMonotonicRawNs();
    g_volatile_sink =
        g_volatile_sink ^ event_loop(completed, workload.events_per_batch);
    const std::uint64_t end_ns = ReadMonotonicRawNs();
    if (end_ns < begin_ns) {
      return result;
    }

    const std::uint64_t elapsed_ns = end_ns - begin_ns;
    result.total_ns += elapsed_ns;
    batch_ns_per_event.push_back(
        static_cast<double>(elapsed_ns) /
        static_cast<double>(workload.events_per_batch));
    completed += workload.events_per_batch;
    after_batch(completed);
  }

  if (result.total_events == 0 || batch_ns_per_event.empty()) {
    return result;
  }
  std::sort(batch_ns_per_event.begin(), batch_ns_per_event.end());
  const std::size_t middle = batch_ns_per_event.size() / 2;
  if (batch_ns_per_event.size() % 2 == 0) {
    result.median_ns_per_event =
        (batch_ns_per_event[middle - 1] + batch_ns_per_event[middle]) / 2.0;
  } else {
    result.median_ns_per_event = batch_ns_per_event[middle];
  }
  result.mean_ns_per_event =
      static_cast<double>(result.total_ns) /
      static_cast<double>(result.total_events);
  result.valid = true;
  return result;
}

TimingResult RunBaselineMode(const Workload& workload) {
  RunWarmup(workload, &RunBaselineEvents,
            [](std::uint64_t) noexcept {});
  return MeasureBatches(
      workload, workload.warmup_batches * workload.events_per_batch,
      &RunBaselineEvents, [](std::uint64_t) noexcept {});
}

#if !TE_TRACING_ENABLED
TimingResult RunCompileDisabledMode(const Workload& workload) {
  RunWarmup(workload, &RunInstrumentedEvents,
            [](std::uint64_t) noexcept {});
  return MeasureBatches(
      workload, workload.warmup_batches * workload.events_per_batch,
      &RunInstrumentedEvents, [](std::uint64_t) noexcept {});
}
#endif

void PrintTable(const std::vector<ModeResult>& results) {
  std::printf("\n");
  std::printf(
      "%-24s %10s %11s %12s %13s %10s %10s\n",
      "Mode", "Events", "Total(ms)", "Mean(ns/ev)", "Median(ns/ev)",
      "Emitted", "Dropped");
  std::printf(
      "------------------------ "
      "---------- ----------- ------------ ------------- "
      "---------- ----------\n");
  for (const ModeResult& result : results) {
    const TimingResult& timing = result.timing;
    std::printf(
        "%-24s %10llu %11.3f %12.3f %13.3f %10llu %10llu\n",
        result.name,
        static_cast<unsigned long long>(timing.total_events),
        static_cast<double>(timing.total_ns) / 1'000'000.0,
        timing.mean_ns_per_event,
        timing.median_ns_per_event,
        static_cast<unsigned long long>(timing.emitted),
        static_cast<unsigned long long>(timing.dropped));
  }
}

const ModeResult* FindMode(const std::vector<ModeResult>& results,
                           const char* name) noexcept {
  const auto found =
      std::find_if(results.begin(), results.end(),
                   [name](const ModeResult& result) {
                     return std::string_view(result.name) == name;
                   });
  return found == results.end() ? nullptr : &*found;
}

#if TE_TRACING_ENABLED

using te::tracing::ClockInfo;
using te::tracing::ClockSource;
using te::tracing::SetSampleRate;
using te::tracing::TraceClock;

class SampleRateGuard final {
 public:
  SampleRateGuard() : previous_(te::tracing::SampleRate()) {}
  ~SampleRateGuard() { SetSampleRate(previous_); }

  SampleRateGuard(const SampleRateGuard&) = delete;
  SampleRateGuard& operator=(const SampleRateGuard&) = delete;

 private:
  std::uint32_t previous_;
};

RecorderConfig BenchmarkRecorderConfig() {
  RecorderConfig config;
  config.reorder_window_ns = kRecorderReorderWindowNs;
  config.idle_grace_ns = kRecorderIdleGraceNs;
  config.poll_interval_us = kRecorderPollIntervalUs;
  config.max_drain_per_buffer = kRecorderMaxDrainPerBuffer;
  config.warm_up_clock = true;
  return config;
}

bool StartRecorder(FlightRecorder& recorder) {
  return recorder.Start(
      [](const TraceRecord&) {}, BenchmarkRecorderConfig());
}

bool WaitForRecorderCompletion(FlightRecorder& recorder,
                               std::uint64_t attempts,
                               std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  for (;;) {
    const RecorderStats stats = recorder.Stats();
    if (stats.emitted_count + stats.dropped_count >= attempts) {
      return true;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::microseconds(25));
  }
}

TimingResult RunRuntimeDisabledMode(const Workload& workload) {
  SampleRateGuard sample_rate_guard;
  SetSampleRate(0);
  FlightRecorder& recorder = FlightRecorder::Instance();
  if (recorder.IsRunning()) {
    throw std::runtime_error(
        "runtime-disabled benchmark requires a stopped recorder");
  }

  RunWarmup(workload, &RunInstrumentedEvents,
            [](std::uint64_t) noexcept {});
  return MeasureBatches(
      workload, workload.warmup_batches * workload.events_per_batch,
      &RunInstrumentedEvents, [](std::uint64_t) noexcept {});
}

TimingResult RunSampleMode(const Workload& workload) {
  SampleRateGuard sample_rate_guard;
  FlightRecorder& recorder = FlightRecorder::Instance();
  if (recorder.IsRunning()) {
    throw std::runtime_error(
        "sample benchmark requires a stopped recorder");
  }
  if (!StartRecorder(recorder)) {
    throw std::runtime_error("could not start the sampling recorder");
  }

  SetSampleRate(1);
  RunWarmup(workload, &RunInstrumentedEvents,
            [&recorder](std::uint64_t completed) {
              static_cast<void>(WaitForRecorderCompletion(
                  recorder, completed, std::chrono::milliseconds(100)));
            });
  const RecorderStats before = recorder.Stats();

  SetSampleRate(1000);
  TimingResult result = MeasureBatches(
      workload, workload.warmup_batches * workload.events_per_batch,
      &RunInstrumentedEvents, [](std::uint64_t) noexcept {});
  if (!recorder.StopAndFlush()) {
    throw std::runtime_error("could not stop the sampling recorder");
  }

  const RecorderStats after = recorder.Stats();
  result.emitted = after.emitted_count - before.emitted_count;
  result.dropped = after.dropped_count - before.dropped_count;
  return result;
}

TimingResult RunFullEnabledMode(const Workload& workload) {
  SampleRateGuard sample_rate_guard;
  FlightRecorder& recorder = FlightRecorder::Instance();
  if (recorder.IsRunning()) {
    throw std::runtime_error(
        "full-enabled benchmark requires a stopped recorder");
  }
  if (!StartRecorder(recorder)) {
    throw std::runtime_error("could not start the full recorder");
  }

  SetSampleRate(1);
  bool draining_timed_batches = true;
  RunWarmup(workload, &RunInstrumentedEvents,
            [&recorder](std::uint64_t completed) {
              static_cast<void>(WaitForRecorderCompletion(
                  recorder, completed, std::chrono::milliseconds(100)));
            });
  const RecorderStats before = recorder.Stats();

  TimingResult result = MeasureBatches(
      workload, workload.warmup_batches * workload.events_per_batch,
      &RunInstrumentedEvents,
      [&recorder, &draining_timed_batches](std::uint64_t completed) {
        if (draining_timed_batches) {
          draining_timed_batches = WaitForRecorderCompletion(
              recorder, completed, std::chrono::milliseconds(20));
        }
      });
  if (!recorder.StopAndFlush()) {
    throw std::runtime_error("could not stop the full recorder");
  }

  const RecorderStats after = recorder.Stats();
  result.emitted = after.emitted_count - before.emitted_count;
  result.dropped = after.dropped_count - before.dropped_count;
  if (!draining_timed_batches) {
    std::fprintf(
        stderr,
        "warning: recorder did not drain within the per-batch timeout; "
        "full-enabled result includes drop-newest behavior\n");
  }
  return result;
}

void PrintTraceClockInfo() {
  const ClockInfo info = TraceClock::Info();
  const char* source =
      info.source == ClockSource::kInvariantTsc ? "invariant_tsc"
                                                : "monotonic_raw";
  std::printf(
      "TraceClock: source=%s invariant_tsc=%s clocksource_is_tsc=%s "
      "tsc_freq_hz=%llu\n",
      source, info.invariant_tsc ? "yes" : "no",
      info.clocksource_is_tsc ? "yes" : "no",
      static_cast<unsigned long long>(info.tsc_freq_hz));
}

void PrintRecorderConfig() {
  std::printf(
      "Recorder: reorder_window_ns=%llu idle_grace_ns=%llu "
      "poll_interval_us=%llu max_drain_per_buffer=%llu "
      "(producer hot path unchanged)\n",
      static_cast<unsigned long long>(kRecorderReorderWindowNs),
      static_cast<unsigned long long>(kRecorderIdleGraceNs),
      static_cast<unsigned long long>(kRecorderPollIntervalUs),
      static_cast<unsigned long long>(kRecorderMaxDrainPerBuffer));
  std::printf(
      "Runtime-off state: FlightRecorder stopped, SampleRate(0)\n");
}

void PrintEnabledTargetChecks(const std::vector<ModeResult>& results,
                              const SystemInfo& system_info) {
  const ModeResult* runtime =
      FindMode(results, "runtime disabled");
  const ModeResult* full = FindMode(results, "full enabled");
  if (runtime == nullptr || full == nullptr) {
    return;
  }

  const bool runtime_met = runtime->timing.mean_ns_per_event < 2.0;
  const bool full_met = full->timing.mean_ns_per_event < 30.0;
  std::printf(
      "\nSpec target checks (diagnostic; no hard CTest latency failure):\n");
  std::printf(
      "  runtime disabled < 2 ns/event: %s (%.3f ns/event)\n",
      runtime_met ? "PASS" : "MISS",
      runtime->timing.mean_ns_per_event);
  if (!runtime_met) {
    std::printf(
        "  note: runtime-disabled TE_TRACE_INSTANT still performs "
        "out-of-line FlightRecorder::Instance()/IsRunning() checks per "
        "event in this build.\n");
  }
  std::printf(
      "  full enabled < 30 ns/event: %s (%.3f ns/event)\n",
      full_met ? "PASS" : "MISS",
      full->timing.mean_ns_per_event);
  if (!full_met && TraceClock::Source() == ClockSource::kMonotonicRaw) {
    const ClockInfo clock_info = TraceClock::Info();
    std::printf(
        "  note: TraceClock uses CLOCK_MONOTONIC_RAW here "
        "(invariant_tsc=%s, clocksource_is_tsc=%s, kernel clocksource=%s); "
        "full Emit includes kernel timestamp acquisition plus production "
        "ring-buffer/atomic overhead.\n",
        clock_info.invariant_tsc ? "yes" : "no",
        clock_info.clocksource_is_tsc ? "yes" : "no",
        system_info.kernel_clocksource.c_str());
  }
  if (!full_met && full->timing.dropped == 0) {
    std::printf(
        "  note: no drops occurred, so the full-enabled cost is not "
        "drop-newest dominated.\n");
  }
}

#endif

#if !TE_TRACING_ENABLED
void PrintDisabledTargetChecks(const std::vector<ModeResult>& results) {
  const ModeResult* baseline = FindMode(results, "baseline");
  const ModeResult* disabled = FindMode(results, "compile-time disabled");
  if (baseline == nullptr || disabled == nullptr) {
    return;
  }
  const double delta =
      disabled->timing.mean_ns_per_event -
      baseline->timing.mean_ns_per_event;
  const bool consistent = std::fabs(delta) <= 0.25;
  std::printf(
      "\nSpec target checks (diagnostic; no hard CTest latency failure):\n");
  std::printf(
      "  TE_TRACING_ENABLED=0 vs baseline: %.3f ns/event delta (%s)\n",
      delta, consistent ? "consistent" : "review");
}
#endif

void PrintUsage(const char* program) {
  std::printf(
      "Usage: %s [--smoke] [--help]\n"
      "  --smoke  Run a short functional benchmark without latency checks.\n"
      "  --help   Show this help.\n"
      "Build both te_tracing_bench_enabled and te_tracing_bench_disabled to "
      "cover all five F4.3 modes.\n",
      program);
}

int RunBenchmark(bool smoke) {
  const Workload workload{
      smoke ? kSmokeTimedBatches : kDefaultTimedBatches,
      smoke ? kSmokeEventsPerBatch : kDefaultEventsPerBatch,
      smoke ? kSmokeWarmupBatches : kDefaultWarmupBatches};
  const SystemInfo system_info = ReadSystemInfo();

  std::printf("te::tracing F4.3 hot-path benchmark\n");
  std::printf("Build: TE_TRACING_ENABLED=%d\n", TE_TRACING_ENABLED);
  std::printf("Timing clock: CLOCK_MONOTONIC_RAW\n");
  std::printf(
      "CPU: %s (%u hardware threads)\n",
      system_info.cpu_model.c_str(), system_info.hardware_threads);
  std::printf(
      "Hardware: CPUID invariant_tsc=%s kernel_clocksource=%s\n",
      system_info.invariant_tsc ? "yes" : "no",
      system_info.kernel_clocksource.c_str());
  std::printf(
      "Workload: warmup=%llu x %llu events, timed=%llu x %llu events "
      "(%llu total)\n",
      static_cast<unsigned long long>(workload.warmup_batches),
      static_cast<unsigned long long>(workload.events_per_batch),
      static_cast<unsigned long long>(workload.timed_batches),
      static_cast<unsigned long long>(workload.events_per_batch),
      static_cast<unsigned long long>(
          workload.timed_batches * workload.events_per_batch));

#if TE_TRACING_ENABLED
  PrintTraceClockInfo();
  PrintRecorderConfig();
#else
  std::printf(
      "TraceClock: not linked in TE_TRACING_ENABLED=0 binary\n");
#endif

  std::vector<ModeResult> results;
  results.reserve(4);
  results.push_back(ModeResult{"baseline", RunBaselineMode(workload)});
#if TE_TRACING_ENABLED
  results.push_back(
      ModeResult{"runtime disabled", RunRuntimeDisabledMode(workload)});
  results.push_back(ModeResult{"1/1000 sampling", RunSampleMode(workload)});
  results.push_back(ModeResult{"full enabled", RunFullEnabledMode(workload)});
#else
  results.push_back(ModeResult{
      "compile-time disabled", RunCompileDisabledMode(workload)});
#endif

  for (const ModeResult& result : results) {
    if (!result.timing.valid) {
      throw std::runtime_error("monotonic clock measurement failed");
    }
  }
  PrintTable(results);

  if (smoke) {
    std::printf(
        "\nSmoke check: completed without hard latency assertions.\n");
  } else {
#if TE_TRACING_ENABLED
    PrintEnabledTargetChecks(results, system_info);
#else
    PrintDisabledTargetChecks(results);
#endif
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  bool smoke = false;
  for (int index = 1; index < argc; ++index) {
    const std::string_view argument(argv[index]);
    if (argument == "--smoke") {
      smoke = true;
    } else if (argument == "--help") {
      PrintUsage(argv[0]);
      return 0;
    } else {
      std::fprintf(stderr, "unknown argument: %s\n", argv[index]);
      PrintUsage(argv[0]);
      return 2;
    }
  }

  try {
    return RunBenchmark(smoke);
  } catch (const std::exception& error) {
    std::fprintf(stderr, "benchmark failed: %s\n", error.what());
    return 1;
  }
}
