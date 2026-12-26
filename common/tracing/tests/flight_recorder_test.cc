#include "te/tracing/flight_recorder.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <unordered_set>
#include <vector>

static_assert(__cplusplus == 201703L,
              "F1.4 tests must compile as C++17");

namespace {

using te::tracing::FlightRecorder;
using te::tracing::RecorderConfig;
using te::tracing::TraceRecord;
namespace detail = te::tracing::detail;

bool Check(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "%s\n", message);
  }
  return condition;
}

bool RecordKeyLess(const TraceRecord& lhs, const TraceRecord& rhs) {
  return std::tie(lhs.timestamp_ns, lhs.thread_id, lhs.sequence) <
         std::tie(rhs.timestamp_ns, rhs.thread_id, rhs.sequence);
}

bool CheckSorted(const std::vector<TraceRecord>& records) {
  for (std::size_t index = 1; index < records.size(); ++index) {
    if (RecordKeyLess(records[index], records[index - 1])) {
      return false;
    }
  }
  return true;
}

RecorderConfig TestConfig() {
  RecorderConfig config;
  config.reorder_window_ns = 2'000'000;
  config.idle_grace_ns = 0;
  config.poll_interval_us = 25;
  config.max_drain_per_buffer = 64;
  config.warm_up_clock = false;
  return config;
}

bool TestTenLifecycleCycles() {
  constexpr std::size_t kCycles = 10;
  constexpr std::size_t kProducerCount = 4;
  constexpr std::size_t kRecordsPerProducer = 128;

  FlightRecorder recorder;
  std::uint64_t previous_epoch = 0;
  bool ok = true;

  for (std::size_t cycle = 0; cycle < kCycles; ++cycle) {
    std::vector<TraceRecord> output;
    std::atomic<std::size_t> accepted{0};
    ok = Check(recorder.Start(
                   [&output](const TraceRecord& record) {
                     output.push_back(record);
                   },
                   TestConfig()),
               "FlightRecorder refused a fresh Start") &&
         ok;

    std::array<std::thread, kProducerCount> producers;
    for (std::size_t producer = 0; producer < kProducerCount; ++producer) {
      producers[producer] = std::thread([&, producer] {
        for (std::size_t index = 0; index < kRecordsPerProducer; ++index) {
          TraceRecord record{};
          record.timestamp_ns =
              1 + cycle * 1'000'000 +
              ((index * kProducerCount + producer) % 997);
          record.trace_id = cycle + 1;
          record.arg0 = index;
          record.arg1 = producer;
          if (recorder.Emit(record)) {
            accepted.fetch_add(1, std::memory_order_relaxed);
          }
        }
      });
    }
    for (std::thread& producer : producers) {
      producer.join();
    }

    ok = Check(recorder.StopAndFlush(),
               "FlightRecorder refused StopAndFlush while running") &&
         Check(!recorder.StopAndFlush(),
               "a repeated StopAndFlush unexpectedly succeeded") &&
         ok;

    const auto stats = recorder.Stats();
    ok = Check(output.size() == accepted.load(std::memory_order_relaxed),
               "a lifecycle cycle lost or duplicated accepted records") &&
         Check(CheckSorted(output),
               "a lifecycle cycle emitted records out of order") &&
         Check(stats.buffered_count == 0 && !stats.running,
               "final recorder statistics were not stopped and empty") &&
         Check(stats.emitted_count == output.size() &&
                   stats.dropped_count == 0,
               "final recorder counters did not match emitted records") &&
         Check(stats.epoch > previous_epoch,
               "the recorder epoch did not advance between cycles") &&
         ok;
    previous_epoch = stats.epoch;

    std::unordered_set<std::uint64_t> tags;
    for (const TraceRecord& record : output) {
      ok = Check(record.trace_id == cycle + 1,
                 "records leaked from another lifecycle cycle") &&
           ok;
      tags.insert((record.arg1 << 32) | record.arg0);
    }
    ok = Check(tags.size() == output.size(),
               "a lifecycle cycle emitted duplicate records") &&
         ok;
  }

  return Check(ok, "ten lifecycle cycle test failed");
}

bool TestStoppedEmitDoesNotCreateInput() {
  FlightRecorder recorder;
  TraceRecord stopped_record{};
  stopped_record.timestamp_ns = 123;
  stopped_record.arg0 = 0xDEADBEEF;

  std::vector<TraceRecord> output;
  const bool ok =
      Check(!recorder.Emit(stopped_record),
            "Emit accepted a record while stopped") &&
      Check(!recorder.Stats().running && recorder.Stats().buffered_count == 0,
            "a stopped Emit changed the recorder statistics") &&
      Check(recorder.Start(
                [&output](const TraceRecord& record) {
                  output.push_back(record);
                },
                TestConfig()) &&
                recorder.StopAndFlush(),
            "the recorder could not start after a stopped Emit") &&
      Check(output.empty(),
            "a stopped Emit left a record for a later run");
  return Check(ok, "stopped Emit test failed");
}

bool TestProducerOutlivesStopAndRestart() {
  FlightRecorder recorder;
  std::vector<TraceRecord> first_output;
  std::vector<TraceRecord> second_output;
  std::atomic<std::uint64_t> attempts{0};
  std::atomic<std::uint64_t> accepted{0};
  std::atomic<std::uint64_t> accepted_in_phase_1{0};
  std::atomic<std::uint64_t> accepted_in_phase_2{0};
  std::atomic<std::uint64_t> phase{1};
  std::atomic<std::uint64_t> observed_phase{0};
  std::atomic<bool> keep_running{true};

  bool ok = Check(recorder.Start(
                      [&first_output](const TraceRecord& record) {
                        first_output.push_back(record);
                      },
                      TestConfig()),
                  "the concurrent lifecycle test could not start");

  std::thread producer([&] {
    std::uint64_t attempt = 0;
    while (keep_running.load(std::memory_order_acquire)) {
      const std::uint64_t current_phase =
          phase.load(std::memory_order_acquire);
      observed_phase.store(current_phase, std::memory_order_release);
      if (current_phase == 0) {
        std::this_thread::yield();
        continue;
      }

      TraceRecord record{};
      record.timestamp_ns = 1 + attempt;
      record.trace_id = current_phase;
      if (recorder.Emit(record)) {
        accepted.fetch_add(1, std::memory_order_relaxed);
        if (current_phase == 1) {
          accepted_in_phase_1.fetch_add(1, std::memory_order_relaxed);
        } else {
          accepted_in_phase_2.fetch_add(1, std::memory_order_relaxed);
        }
      }
      attempts.fetch_add(1, std::memory_order_release);
      ++attempt;
      if ((attempt & 63U) == 0) {
        std::this_thread::yield();
      }
    }
  });

  while (accepted_in_phase_1.load(std::memory_order_acquire) < 32) {
    std::this_thread::yield();
  }
  ok = Check(recorder.StopAndFlush(),
             "concurrent StopAndFlush failed") &&
       ok;
  ok = Check(!first_output.empty() &&
                 CheckSorted(first_output),
             "the producer could not outlive the first StopAndFlush safely") &&
       ok;

  phase.store(0, std::memory_order_release);
  while (observed_phase.load(std::memory_order_acquire) != 0) {
    std::this_thread::yield();
  }

  phase.store(2, std::memory_order_release);
  ok = Check(recorder.Start(
                 [&second_output](const TraceRecord& record) {
                   second_output.push_back(record);
                 },
                 TestConfig()),
             "the recorder could not restart beside the live producer") &&
       ok;
  while (observed_phase.load(std::memory_order_acquire) != 2 ||
         accepted_in_phase_2.load(std::memory_order_acquire) < 32) {
    std::this_thread::yield();
  }
  ok = Check(recorder.StopAndFlush(),
             "StopAndFlush after restart failed") &&
       ok;

  phase.store(0, std::memory_order_release);
  keep_running.store(false, std::memory_order_release);
  producer.join();

  ok = Check(first_output.size() + second_output.size() ==
                 accepted.load(std::memory_order_acquire) &&
                 !second_output.empty() &&
                 CheckSorted(second_output),
             "the live producer emitted outside the restarted run") &&
       Check(attempts.load(std::memory_order_acquire) >
                 accepted.load(std::memory_order_acquire),
             "the producer did not continue calling Emit after StopAndFlush") &&
       Check(!second_output.empty(),
             "the restarted run did not receive phase-2 records") &&
       ok;

  for (const TraceRecord& record : first_output) {
    ok = Check(record.trace_id == 1,
               "the first concurrent run received another phase's record") &&
         ok;
  }
  for (const TraceRecord& record : second_output) {
    ok = Check(record.trace_id == 2,
               "the restarted concurrent run received an old record") &&
         ok;
  }
  return Check(ok, "outliving producer lifecycle test failed");
}

bool TestStopAndFlushFlushFailureIsRecoverable() {
  FlightRecorder recorder;
  RecorderConfig config = TestConfig();
  config.reorder_window_ns = std::numeric_limits<std::uint64_t>::max() / 4;
  std::vector<TraceRecord> output;
  std::atomic<bool> throw_from_sink{true};
  const std::uint32_t initial_active =
      detail::GlobalActiveRecorders().load(std::memory_order_relaxed);

  bool ok = Check(
      recorder.Start(
          [&](const TraceRecord& record) {
            if (throw_from_sink.load(std::memory_order_acquire)) {
              throw std::runtime_error("forced sink failure");
            }
            output.push_back(record);
          },
          config),
      "FlightRecorder could not start the sink-failure test");
  ok = Check(detail::GlobalActiveRecorders().load(std::memory_order_relaxed) ==
                 initial_active + 1,
             "Start did not count the active recorder") &&
       ok;

  TraceRecord record{};
  record.timestamp_ns = 1;
  record.arg0 = 11;
  ok = Check(recorder.Emit(record),
             "FlightRecorder rejected the sink-failure record") &&
       ok;

  bool stop_threw = false;
  try {
    static_cast<void>(recorder.StopAndFlush());
  } catch (const std::runtime_error&) {
    stop_threw = true;
  }

  const te::tracing::RecorderStats failed_stats = recorder.Stats();
  ok = Check(detail::GlobalActiveRecorders().load(std::memory_order_relaxed) ==
                 initial_active,
             "failed StopAndFlush leaked an active recorder count") &&
       ok;
  std::this_thread::sleep_for(std::chrono::milliseconds(10));
  const te::tracing::RecorderStats stable_stats = recorder.Stats();
  ok = Check(stop_threw,
             "StopAndFlush swallowed a sink exception") &&
       Check(!recorder.IsRunning() && !failed_stats.running,
             "the recorder remained active after FlushAll failed") &&
       Check(failed_stats.emitted_count == 0 &&
                 failed_stats.dropped_count == 0 &&
                 failed_stats.buffered_count == 1 &&
                 failed_stats.epoch == 1,
             "failed StopAndFlush statistics were inaccurate") &&
       Check(stable_stats.emitted_count == failed_stats.emitted_count &&
                 stable_stats.dropped_count == failed_stats.dropped_count &&
                 stable_stats.buffered_count == failed_stats.buffered_count &&
                 stable_stats.last_watermark_ns ==
                     failed_stats.last_watermark_ns &&
                 stable_stats.epoch == failed_stats.epoch &&
                 stable_stats.running == failed_stats.running,
             "failed StopAndFlush left the aggregator worker changing stats") &&
       ok;

  throw_from_sink.store(false, std::memory_order_release);
  TraceRecord recovery_record{};
  recovery_record.timestamp_ns = 2;
  recovery_record.arg0 = 22;
  ok = Check(recorder.Start(
                 [&output](const TraceRecord& emitted) {
                   output.push_back(emitted);
                 },
                 config),
             "FlightRecorder could not restart after FlushAll failed") &&
       Check(detail::GlobalActiveRecorders().load(std::memory_order_relaxed) ==
                 initial_active + 1,
             "restart did not count the active recorder") &&
       Check(recorder.Emit(recovery_record),
             "the restarted recorder rejected a recovery record") &&
       Check(recorder.StopAndFlush(),
             "the restarted recorder could not stop cleanly") &&
       Check(detail::GlobalActiveRecorders().load(std::memory_order_relaxed) ==
                 initial_active,
             "clean stop leaked an active recorder count") &&
       ok;

  const te::tracing::RecorderStats recovery_stats = recorder.Stats();
  ok = Check(output.size() == 1 && output.front().arg0 == 22 &&
                 recovery_stats.emitted_count == 1 &&
                 recovery_stats.dropped_count == 0 &&
                 recovery_stats.buffered_count == 0 &&
                 recovery_stats.epoch == 2 && !recovery_stats.running,
             "FlushAll recovery did not complete the next run accurately") &&
       ok;
  return Check(ok, "StopAndFlush sink exception test failed");
}

bool TestConcurrentStatsReaders() {
  constexpr std::size_t kCycles = 4;
  constexpr std::size_t kProducerCount = 2;

  FlightRecorder recorder;
  std::atomic<bool> stop{false};
  std::atomic<std::uint64_t> accepted{0};
  std::atomic<bool> stats_valid{true};
  std::atomic<std::uint64_t> stats_samples{0};
  bool ok = Check(
      recorder.Start([](const TraceRecord&) {}, TestConfig()),
      "the concurrent Stats test could not start");

  std::array<std::thread, kProducerCount> producers;
  for (std::size_t producer = 0; producer < producers.size(); ++producer) {
    producers[producer] = std::thread([&, producer] {
      std::uint64_t attempt = 0;
      while (!stop.load(std::memory_order_acquire)) {
        TraceRecord record{};
        record.timestamp_ns = 1 + attempt;
        record.arg0 = attempt;
        record.arg1 = producer;
        if (recorder.Emit(record)) {
          accepted.fetch_add(1, std::memory_order_relaxed);
        }
        ++attempt;
      }
    });
  }

  std::thread stats_reader([&] {
    while (!stop.load(std::memory_order_acquire)) {
      const te::tracing::RecorderStats stats = recorder.Stats();
      if (stats.epoch == 0) {
        stats_valid.store(false, std::memory_order_release);
      }
      stats_samples.fetch_add(1, std::memory_order_relaxed);
      std::this_thread::yield();
    }
  });

  for (std::size_t cycle = 0; cycle < kCycles; ++cycle) {
    if (cycle != 0) {
      ok = Check(
               recorder.Start([](const TraceRecord&) {}, TestConfig()),
               "the concurrent Stats test could not restart") &&
           ok;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    ok = Check(recorder.StopAndFlush(),
               "the concurrent Stats test could not stop") &&
         ok;

    const te::tracing::RecorderStats stats = recorder.Stats();
    ok = Check(!stats.running && stats.buffered_count == 0 &&
                   stats.emitted_count > 0 && stats.epoch == cycle + 1,
               "a final Stats snapshot was inconsistent across a restart") &&
         ok;
  }

  stop.store(true, std::memory_order_release);
  for (std::thread& producer : producers) {
    producer.join();
  }
  stats_reader.join();

  ok = Check(stats_valid.load(std::memory_order_acquire) &&
                 stats_samples.load(std::memory_order_acquire) > 0,
             "the concurrent Stats reader observed an invalid epoch") &&
       Check(accepted.load(std::memory_order_acquire) > 0,
             "the concurrent Stats producers did not emit during restarts") &&
       ok;
  return Check(ok, "concurrent Stats reader test failed");
}

bool TestGlobalInstanceLifecycle() {
  FlightRecorder& recorder = FlightRecorder::Instance();
  std::vector<TraceRecord> output;

  TraceRecord record{};
  record.timestamp_ns = 456;
  record.arg0 = 789;
  bool ok = Check(&recorder == &FlightRecorder::Instance(),
                  "FlightRecorder::Instance returned different objects") &&
            true;
  ok = Check(recorder.Start(
                 [&output](const TraceRecord& emitted) {
                   output.push_back(emitted);
                 },
                 TestConfig()),
             "the global recorder could not start") &&
       ok;
  ok = Check(recorder.Emit(record),
             "the global recorder rejected an active Emit") &&
       ok;
  ok = Check(recorder.StopAndFlush(),
             "the global recorder could not stop") &&
       ok;

  const auto stats = recorder.Stats();
  ok = Check(output.size() == 1 && output.front().arg0 == 789,
             "the global recorder did not emit its record") &&
       Check(stats.emitted_count == 1 && stats.dropped_count == 0 &&
                 stats.buffered_count == 0 && !stats.running,
             "the global recorder final statistics were incorrect") &&
       ok;
  recorder.Shutdown();
  return Check(ok, "global recorder lifecycle test failed");
}

}  // namespace

int main() {
  bool ok = TestTenLifecycleCycles();
  ok = TestStoppedEmitDoesNotCreateInput() && ok;
  ok = TestProducerOutlivesStopAndRestart() && ok;
  ok = TestStopAndFlushFlushFailureIsRecoverable() && ok;
  ok = TestConcurrentStatsReaders() && ok;
  ok = TestGlobalInstanceLifecycle() && ok;
  if (!ok) {
    std::fprintf(stderr, "F1.4 FlightRecorder tests failed\n");
    return 1;
  }
  return 0;
}
