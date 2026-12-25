#include "../src/aggregator.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <unordered_set>
#include <vector>

static_assert(__cplusplus == 201703L,
              "F1.3 tests must compile as C++17");

namespace {

using te::tracing::TraceRecord;
using te::tracing::internal::AggregatorConfig;
using te::tracing::internal::RecorderAggregator;
using te::tracing::internal::ThreadTraceBuffer;
using te::tracing::internal::ThreadBufferRegistry;

bool Check(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "%s\n", message);
  }
  return condition;
}

TraceRecord MakeRecord(std::uint64_t timestamp, std::uint64_t tag) {
  TraceRecord record{};
  record.timestamp_ns = timestamp;
  record.arg0 = tag;
  return record;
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

void WaitForCount(const std::atomic<std::size_t>& count,
                  std::size_t expected) {
  while (count.load(std::memory_order_acquire) != expected) {
    std::this_thread::yield();
  }
}

bool TestIdleThreadAndInterleavedSort() {
  constexpr std::size_t kProducerCount = 8;
  constexpr std::size_t kRecordsPerProducer = 80;
  constexpr std::uint64_t kBase = 1'000'000;
  constexpr std::uint64_t kReorderWindow = 64;
  constexpr std::uint64_t kIdleGrace = 200;

  ThreadBufferRegistry registry;
  std::vector<TraceRecord> output;
  AggregatorConfig config;
  config.reorder_window_ns = kReorderWindow;
  config.idle_grace_ns = kIdleGrace;
  RecorderAggregator aggregator(
      registry,
      [&output](const TraceRecord& record) {
        output.push_back(record);
      },
      config);

  std::atomic<std::size_t> ready{0};
  std::atomic<bool> release{false};
  std::atomic<bool> pushed_ok{true};
  std::vector<std::thread> producers;
  producers.reserve(kProducerCount + 1);

  for (std::size_t producer = 0; producer < kProducerCount; ++producer) {
    producers.emplace_back([&, producer] {
      const auto buffer = registry.GetOrCreateForCurrentThread();
      for (std::size_t index = 0; index < kRecordsPerProducer; ++index) {
        const std::uint64_t timestamp = kBase + index * 2 + producer;
        const std::uint64_t tag = producer * 1000 + index;
        if (!buffer->TryPush(MakeRecord(timestamp, tag))) {
          pushed_ok.store(false, std::memory_order_relaxed);
        }
      }
      ready.fetch_add(1, std::memory_order_release);
      while (!release.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
    });
  }
  producers.emplace_back([&] {
    const auto buffer = registry.GetOrCreateForCurrentThread();
    if (!buffer->TryPush(MakeRecord(
            kBase, std::numeric_limits<std::uint64_t>::max()))) {
      pushed_ok.store(false, std::memory_order_relaxed);
    }
    ready.fetch_add(1, std::memory_order_release);
    while (!release.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
  });

  WaitForCount(ready, kProducerCount + 1);
  const std::uint64_t first_now = kBase + 200;
  aggregator.DrainOnce(first_now);
  const std::size_t before_grace_expires = output.size();
  bool ok = Check(
      std::all_of(output.begin(), output.end(),
                  [kBase](const TraceRecord& record) {
                    return record.timestamp_ns <= kBase;
                  }),
      "an idle producer advanced the watermark before idle_grace elapsed");

  aggregator.DrainOnce(first_now + kIdleGrace + 1);
  ok = Check(output.size() > before_grace_expires,
             "an idle producer permanently stalled watermark advancement") &&
       Check(output.back().timestamp_ns <=
                 kBase + 165 - kReorderWindow,
             "the watermark exceeded the reorder window") &&
       ok;

  release.store(true, std::memory_order_release);
  for (std::thread& producer : producers) {
    producer.join();
  }

  aggregator.FlushAll();
  const std::size_t expected_count =
      kProducerCount * kRecordsPerProducer + 1;
  std::unordered_set<std::uint64_t> tags;
  for (const TraceRecord& record : output) {
    tags.insert(record.arg0);
  }

  ok = Check(pushed_ok.load(std::memory_order_relaxed),
             "a producer buffer dropped a record below capacity") &&
       Check(output.size() == expected_count,
             "idle-thread test lost or duplicated records") &&
       Check(tags.size() == expected_count,
             "idle-thread test emitted duplicate records") &&
       Check(CheckSorted(output),
             "idle-thread test output was not globally ordered") &&
       Check(aggregator.BufferedCount() == 0 &&
                 aggregator.DroppedCount() == 0 &&
                 aggregator.EmittedCount() == expected_count,
             "idle-thread test statistics did not match emitted records") &&
       ok;
  return Check(ok, "interleaved producer and idle producer test failed");
}

bool TestBackgroundDrainAndFlush() {
  constexpr std::size_t kProducerCount = 8;
  constexpr std::size_t kRecordsPerProducer = 256;

  ThreadBufferRegistry registry;
  std::vector<TraceRecord> output;
  AggregatorConfig config;
  config.reorder_window_ns = 1'000'000;
  config.idle_grace_ns = 1'000'000;
  config.poll_interval_us = 50;
  config.max_drain_per_buffer = 17;
  RecorderAggregator aggregator(
      registry,
      [&output](const TraceRecord& record) {
        output.push_back(record);
      },
      config);

  aggregator.Start();
  std::atomic<std::uint64_t> pushed{0};
  std::vector<std::thread> producers;
  producers.reserve(kProducerCount);
  for (std::size_t producer = 0; producer < kProducerCount; ++producer) {
    producers.emplace_back([&, producer] {
      const auto buffer = registry.GetOrCreateForCurrentThread();
      for (std::size_t index = 0;
           index < kRecordsPerProducer;
           ++index) {
        const std::uint64_t tag =
            producer * kRecordsPerProducer + index;
        if (buffer->TryPush(MakeRecord(tag + 1, tag))) {
          pushed.fetch_add(1, std::memory_order_relaxed);
        }
      }
    });
  }
  for (std::thread& producer : producers) {
    producer.join();
  }

  aggregator.Stop();
  aggregator.Stop();
  static_cast<void>(aggregator.FlushAll());

  const std::uint64_t accepted = pushed.load(std::memory_order_relaxed);
  bool ok =
      Check(output.size() == accepted,
            "background drain did not emit every accepted record") &&
      Check(aggregator.EmittedCount() == output.size(),
            "background drain emitted statistic was incorrect") &&
      Check(CheckSorted(output),
            "background drain emitted records out of order") &&
      Check(aggregator.BufferedCount() == 0,
            "background final drain left buffered records");
  std::unordered_set<std::uint64_t> tags;
  for (const TraceRecord& record : output) {
    tags.insert(record.arg0);
  }
  ok = Check(tags.size() == output.size(),
             "background drain emitted duplicate records") && ok;
  return Check(ok, "background aggregator test failed");
}

bool TestBacklogWatermarkAndGlobalOrder() {
  constexpr std::size_t kBurst = 128;
  constexpr std::size_t kMaxDrain = 8;
  constexpr std::uint64_t kBase = 1'000'000;
  constexpr std::uint64_t kStep = 1'000;

  ThreadBufferRegistry registry;
  std::vector<TraceRecord> output;
  AggregatorConfig config;
  config.reorder_window_ns = kStep;
  config.max_drain_per_buffer = kMaxDrain;
  RecorderAggregator aggregator(
      registry,
      [&output](const TraceRecord& record) {
        output.push_back(record);
      },
      config);

  bool pushed = true;
  std::thread backlog_producer([&] {
    const auto buffer = registry.GetOrCreateForCurrentThread();
    for (std::size_t index = 0; index < kBurst; ++index) {
      if (!buffer->TryPush(
              MakeRecord(kBase + index * kStep, index))) {
        pushed = false;
      }
    }
  });
  backlog_producer.join();

  std::thread high_watermark_producer([&] {
    const auto buffer = registry.GetOrCreateForCurrentThread();
    if (!buffer->TryPush(MakeRecord(kBase + 50'000, 10'001)) ||
        !buffer->TryPush(MakeRecord(kBase + 300'000, 10'002))) {
      pushed = false;
    }
  });
  high_watermark_producer.join();

  const std::size_t first_drain =
      aggregator.DrainOnce(kBase + 300'000);
  bool ok =
      Check(pushed, "backlog test could not push all records") &&
      Check(first_drain == kMaxDrain &&
                aggregator.LastWatermarkNs() <=
                    kBase + (kMaxDrain - 1) * kStep,
            "watermark passed a partially drained backlog");

  for (std::size_t pass = 1; pass < kBurst / kMaxDrain; ++pass) {
    static_cast<void>(aggregator.DrainOnce(kBase + 300'000));
  }
  static_cast<void>(aggregator.FlushAll());

  ok = Check(output.size() == kBurst + 2 &&
                 aggregator.EmittedCount() == output.size(),
             "backlog test lost or duplicated records") &&
       Check(CheckSorted(output),
             "backlog test emitted records out of global timestamp order") &&
       ok;
  return Check(ok, "backlog watermark regression test failed");
}

bool TestEmptyActiveBufferDoesNotStallWatermark() {
  ThreadBufferRegistry registry;
  std::vector<TraceRecord> output;
  AggregatorConfig config;
  config.reorder_window_ns = 0;
  RecorderAggregator aggregator(
      registry,
      [&output](const TraceRecord& record) {
        output.push_back(record);
      },
      config);

  std::atomic<bool> empty_buffer_active{false};
  std::atomic<bool> release_empty_buffer{false};
  std::thread empty_producer([&] {
    static_cast<void>(registry.GetOrCreateForCurrentThread());
    empty_buffer_active.store(true, std::memory_order_release);
    while (!release_empty_buffer.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
  });
  while (!empty_buffer_active.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }

  bool pushed = false;
  std::thread record_producer([&] {
    const auto buffer = registry.GetOrCreateForCurrentThread();
    pushed = buffer->TryPush(MakeRecord(123, 1));
  });
  record_producer.join();

  static_cast<void>(aggregator.DrainOnce(123));
  release_empty_buffer.store(true, std::memory_order_release);
  empty_producer.join();

  return Check(pushed && output.size() == 1 &&
                   output.front().timestamp_ns == 123 &&
                   aggregator.EmittedCount() == 1 &&
                   aggregator.BufferedCount() == 0,
               "an active empty buffer stalled watermark advancement");
}

bool TestSinkExceptionsPreserveCounts() {
  bool ok = true;

  {
    ThreadBufferRegistry registry;
    std::vector<TraceRecord> output;
    int calls = 0;
    bool throw_on_second = true;
    AggregatorConfig config;
    config.reorder_window_ns = 0;
    RecorderAggregator aggregator(
        registry,
        [&](const TraceRecord& record) {
          ++calls;
          if (throw_on_second && calls == 2) {
            throw std::runtime_error("single drain sink failure");
          }
          output.push_back(record);
        },
        config);

    bool pushed = true;
    std::thread producer([&] {
      const auto buffer = registry.GetOrCreateForCurrentThread();
      for (std::uint64_t index = 0; index < 3; ++index) {
        if (!buffer->TryPush(MakeRecord(index + 1, index))) {
          pushed = false;
        }
      }
    });
    producer.join();

    bool threw = false;
    try {
      static_cast<void>(aggregator.DrainOnce(3));
    } catch (const std::runtime_error&) {
      threw = true;
    }
    ok = Check(pushed && threw && output.size() == 1 &&
                   calls == 2 && aggregator.EmittedCount() == 1 &&
                   aggregator.BufferedCount() == 2,
               "DrainOnce exception update lost buffered or emitted counts") &&
         ok;

    throw_on_second = false;
    static_cast<void>(aggregator.DrainOnce(3));
    ok = Check(output.size() == 3 && aggregator.EmittedCount() == 3 &&
                   aggregator.BufferedCount() == 0,
               "DrainOnce could not retry records after a sink failure") &&
         ok;
  }

  {
    ThreadBufferRegistry registry;
    std::vector<TraceRecord> output;
    int calls = 0;
    bool throw_on_second = true;
    AggregatorConfig config;
    config.reorder_window_ns = 0;
    RecorderAggregator aggregator(
        registry,
        [&](const TraceRecord& record) {
          ++calls;
          if (throw_on_second && calls == 2) {
            throw std::runtime_error("flush sink failure");
          }
          output.push_back(record);
        },
        config);

    bool pushed = true;
    std::thread producer([&] {
      const auto buffer = registry.GetOrCreateForCurrentThread();
      for (std::uint64_t index = 0; index < 3; ++index) {
        if (!buffer->TryPush(MakeRecord(index + 1, index))) {
          pushed = false;
        }
      }
    });
    producer.join();

    bool threw = false;
    try {
      static_cast<void>(aggregator.FlushAll());
    } catch (const std::runtime_error&) {
      threw = true;
    }
    ok = Check(pushed && threw && output.size() == 1 &&
                   aggregator.EmittedCount() == 1 &&
                   aggregator.BufferedCount() == 2,
               "FlushAll exception update lost buffered or emitted counts") &&
         ok;

    throw_on_second = false;
    static_cast<void>(aggregator.FlushAll());
    ok = Check(output.size() == 3 && aggregator.EmittedCount() == 3 &&
                   aggregator.BufferedCount() == 0,
               "FlushAll could not retry records after a sink failure") &&
         ok;
  }

  {
    ThreadBufferRegistry registry;
    std::vector<TraceRecord> output;
    std::atomic<bool> throw_sink{true};
    std::atomic<bool> sink_called{false};
    AggregatorConfig config;
    config.reorder_window_ns = 0;
    config.poll_interval_us = 1'000;
    RecorderAggregator aggregator(
        registry,
        [&](const TraceRecord& record) {
          sink_called.store(true, std::memory_order_release);
          if (throw_sink.load(std::memory_order_acquire)) {
            throw std::runtime_error("background sink failure");
          }
          output.push_back(record);
        },
        config);

    bool pushed = true;
    std::thread producer([&] {
      const auto buffer = registry.GetOrCreateForCurrentThread();
      for (std::uint64_t index = 0; index < 3; ++index) {
        if (!buffer->TryPush(MakeRecord(index + 1, index))) {
          pushed = false;
        }
      }
    });
    producer.join();

    aggregator.Start();
    while (!sink_called.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    aggregator.Stop();

    ok = Check(pushed && output.empty() &&
                   aggregator.EmittedCount() == 0 &&
                   aggregator.BufferedCount() == 3,
               "background sink exception did not stop with accurate counts") &&
         ok;

    throw_sink.store(false, std::memory_order_release);
    static_cast<void>(aggregator.FlushAll());
    ok = Check(output.size() == 3 && aggregator.EmittedCount() == 3 &&
                   aggregator.BufferedCount() == 0,
               "background sink failure left final state inconsistent") &&
         ok;
  }

  return Check(ok, "sink exception handling test failed");
}

bool TestShortLivedThreadDropAccounting() {
  constexpr std::size_t kThreadCount = 200;
  constexpr std::size_t kOverflow = 3;
  constexpr std::uint64_t kTimestampStride = 10'000;
  constexpr std::size_t kUsableCapacity =
      ThreadTraceBuffer::UsableCapacity();

  ThreadBufferRegistry registry;
  std::vector<TraceRecord> output;
  output.reserve(kThreadCount * kUsableCapacity);
  AggregatorConfig config;
  config.reorder_window_ns = 0;
  config.max_drain_per_buffer = ThreadTraceBuffer::Capacity();
  RecorderAggregator aggregator(
      registry,
      [&output](const TraceRecord& record) {
        output.push_back(record);
      },
      config);

  bool ok = true;
  for (std::size_t thread_index = 0;
       thread_index < kThreadCount;
       ++thread_index) {
    bool accepted_exact = true;
    bool overflow_dropped = true;
    std::thread producer([&, thread_index] {
      const auto buffer = registry.GetOrCreateForCurrentThread();
      for (std::size_t index = 0;
           index < kUsableCapacity + kOverflow;
           ++index) {
        const bool accepted = buffer->TryPush(MakeRecord(
            thread_index * kTimestampStride + index, index));
        if (index < kUsableCapacity && !accepted) {
          accepted_exact = false;
        }
        if (index >= kUsableCapacity && accepted) {
          overflow_dropped = false;
        }
      }
    });
    producer.join();

    static_cast<void>(aggregator.DrainOnce(0));
    ok = Check(accepted_exact && overflow_dropped,
               "short-lived producer did not report exact ring drops") &&
         Check(registry.SnapshotBuffers().empty(),
               "an empty short-lived producer buffer was not reaped") &&
         ok;
  }

  static_cast<void>(aggregator.FlushAll());
  const std::uint64_t expected_accepted =
      kThreadCount * kUsableCapacity;
  const std::uint64_t expected_dropped =
      kThreadCount * kOverflow;
  ok = Check(output.size() == expected_accepted &&
                 aggregator.EmittedCount() == expected_accepted &&
                 aggregator.DroppedCount() == expected_dropped &&
                 aggregator.BufferedCount() == 0,
             "short-lived producer drop accounting was not exact") &&
       Check(CheckSorted(output),
             "short-lived producer output was not globally ordered") &&
       ok;
  return Check(ok, "short-lived producer stress test failed");
}

bool TestEqualTimestampTieBreaking() {
  constexpr std::size_t kThreadCount = 3;
  constexpr std::size_t kRecordsPerThread = 4;
  constexpr std::uint64_t kTimestamp = 42;

  ThreadBufferRegistry registry;
  std::vector<TraceRecord> output;
  AggregatorConfig config;
  config.reorder_window_ns = 0;
  RecorderAggregator aggregator(
      registry,
      [&output](const TraceRecord& record) {
        output.push_back(record);
      },
      config);

  std::array<std::uint32_t, kThreadCount> thread_ids{};
  std::atomic<std::size_t> ready{0};
  std::atomic<bool> release{false};
  std::atomic<bool> pushed_ok{true};
  std::vector<std::thread> producers;
  producers.reserve(kThreadCount);
  for (std::size_t index = 0; index < kThreadCount; ++index) {
    producers.emplace_back([&, index] {
      const auto buffer = registry.GetOrCreateForCurrentThread();
      thread_ids[index] = buffer->ThreadId();
      for (std::size_t sequence = 0;
           sequence < kRecordsPerThread;
           ++sequence) {
        if (!buffer->TryPush(MakeRecord(
                kTimestamp, index * kRecordsPerThread + sequence))) {
          pushed_ok.store(false, std::memory_order_relaxed);
        }
      }
      ready.fetch_add(1, std::memory_order_release);
      while (!release.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
    });
  }

  WaitForCount(ready, kThreadCount);
  release.store(true, std::memory_order_release);
  for (std::thread& producer : producers) {
    producer.join();
  }
  aggregator.FlushAll();

  std::array<std::uint32_t, kThreadCount> expected_thread_ids = thread_ids;
  std::sort(expected_thread_ids.begin(), expected_thread_ids.end());
  bool ok = Check(pushed_ok.load(std::memory_order_relaxed) &&
                      output.size() ==
                          kThreadCount * kRecordsPerThread,
                  "equal-timestamp test lost a record");
  if (ok) {
    for (std::size_t thread_index = 0;
         thread_index < kThreadCount;
         ++thread_index) {
      for (std::size_t sequence_index = 0;
           sequence_index < kRecordsPerThread;
           ++sequence_index) {
        const TraceRecord& record =
            output[thread_index * kRecordsPerThread + sequence_index];
        ok = Check(record.timestamp_ns == kTimestamp &&
                       record.thread_id ==
                           expected_thread_ids[thread_index] &&
                       record.sequence == sequence_index + 1,
                   "equal timestamps did not use thread/sequence tie-breaking") &&
             ok;
      }
    }
  }
  return Check(ok, "equal-timestamp deterministic tie-breaking test failed");
}

bool TestIdempotentStopAndFinalDrain() {
  ThreadBufferRegistry registry;
  std::vector<TraceRecord> output;
  RecorderAggregator aggregator(
      registry,
      [&output](const TraceRecord& record) {
        output.push_back(record);
      });

  aggregator.Stop();
  aggregator.Stop();
  aggregator.Start();

  bool flush_rejected = false;
  bool drain_rejected = false;
  try {
    static_cast<void>(aggregator.FlushAll());
  } catch (const std::logic_error&) {
    flush_rejected = true;
  }
  try {
    static_cast<void>(aggregator.DrainOnce(0));
  } catch (const std::logic_error&) {
    drain_rejected = true;
  }

  aggregator.Stop();
  aggregator.Stop();

  const auto buffer = registry.GetOrCreateForCurrentThread();
  const bool pushed = buffer->TryPush(MakeRecord(88, 7));
  static_cast<void>(aggregator.FlushAll());
  const std::size_t drained_again = aggregator.FlushAll();
  const bool stop_drain_ok =
      pushed && output.size() == 1 &&
      output.front().timestamp_ns == 88 &&
      drained_again == 0;

  std::size_t usable_capacity = 0;
  bool retained_all = true;
  std::thread retiring_producer([&] {
    const auto retiring_buffer =
        registry.GetOrCreateForCurrentThread();
    usable_capacity = retiring_buffer->UsableCapacity();
    for (std::size_t index = 0;
         index < usable_capacity;
         ++index) {
      if (!retiring_buffer->TryPush(MakeRecord(1000 + index, index))) {
        retained_all = false;
      }
    }
    for (std::size_t index = 0; index < 3; ++index) {
      if (retiring_buffer->TryPush(
              MakeRecord(10'000 + index, usable_capacity + index))) {
        retained_all = false;
      }
    }
  });
  retiring_producer.join();
  static_cast<void>(aggregator.FlushAll());

  return Check(flush_rejected,
               "FlushAll did not reject use while the worker was active") &&
         Check(drain_rejected,
               "DrainOnce did not reject use while the worker was active") &&
         Check(stop_drain_ok,
               "Stop did not join before the final single-consumer drain") &&
         Check(retained_all && usable_capacity + 1 == output.size() &&
                   aggregator.DroppedCount() == 3,
               "reaped-buffer drop statistics were not accumulated exactly") &&
         Check(aggregator.EmittedCount() == usable_capacity + 1 &&
                   aggregator.BufferedCount() == 0,
               "idempotent Stop changed final-drain statistics");
}

}  // namespace

int main() {
  bool ok = true;
  ok = TestIdleThreadAndInterleavedSort() && ok;
  ok = TestBackgroundDrainAndFlush() && ok;
  ok = TestBacklogWatermarkAndGlobalOrder() && ok;
  ok = TestEmptyActiveBufferDoesNotStallWatermark() && ok;
  ok = TestSinkExceptionsPreserveCounts() && ok;
  ok = TestShortLivedThreadDropAccounting() && ok;
  ok = TestEqualTimestampTieBreaking() && ok;
  ok = TestIdempotentStopAndFinalDrain() && ok;
  return ok ? 0 : 1;
}
