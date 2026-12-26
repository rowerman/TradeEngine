#include "../src/thread_buffer.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <new>
#include <thread>
#include <vector>

static_assert(__cplusplus == 201703L,
              "F1.2 tests must compile as C++17");

namespace {

using te::tracing::TraceRecord;
using te::tracing::internal::kDefaultThreadBufferCapacity;
using te::tracing::internal::ThreadBufferRegistry;
using te::tracing::internal::ThreadTraceBuffer;

bool Check(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "%s\n", message);
  }
  return condition;
}

TraceRecord MakeRecord(std::uint64_t timestamp,
                       std::uint16_t event_id) {
  TraceRecord record{};
  record.timestamp_ns = timestamp;
  record.event_id = event_id;
  return record;
}

bool TestDropNewestExactness() {
  auto buffer = std::make_shared<ThreadTraceBuffer>(7, 1234);
  const std::size_t usable_capacity = buffer->UsableCapacity();
  bool ok = Check(kDefaultThreadBufferCapacity == 4096 &&
                      usable_capacity == 4095,
                  "default ring capacity or usable capacity changed") &&
              Check(buffer->Capacity() == 4096,
                    "ThreadTraceBuffer reported the wrong capacity");

  for (std::size_t index = 0; index < usable_capacity; ++index) {
    TraceRecord record =
        MakeRecord(1000 + index, static_cast<std::uint16_t>(index + 1));
    record.thread_id = 0xFFFFFFFFu;
    record.sequence = 0xFFFFFFFFFFFFFFFFu;
    ok = Check(buffer->TryPush(record),
               "push failed before the ring reached usable capacity") &&
         ok;
  }

  constexpr std::size_t kFailedPushes = 11;
  for (std::size_t index = 0; index < kFailedPushes; ++index) {
    ok = Check(!buffer->TryPush(MakeRecord(
                   900000 + index, static_cast<std::uint16_t>(4500 + index))),
               "full buffer accepted a drop-newest push") &&
         ok;
  }

  ok = Check(buffer->DroppedCount() == kFailedPushes,
             "dropped count did not exactly match failed full pushes") &&
       Check(buffer->LastProduceNs() ==
                 1000 + usable_capacity - 1,
             "last produce time changed after a dropped push") &&
       ok;

  std::vector<TraceRecord> records;
  const std::size_t drained =
      buffer->Drain(records, usable_capacity + 100);
  ok = Check(drained == usable_capacity && records.size() == usable_capacity,
             "drain did not return exactly usable capacity") &&
       ok;
  for (std::size_t index = 0; index < records.size(); ++index) {
    const TraceRecord& record = records[index];
    ok = Check(record.event_id == static_cast<std::uint16_t>(index + 1) &&
                   record.timestamp_ns == 1000 + index &&
                   record.thread_id == 1234 &&
                   record.sequence == index + 1,
               "drop-newest changed the oldest retained record") &&
         ok;
  }

  TraceRecord unexpected{};
  ok = Check(!buffer->TryPop(unexpected),
             "buffer was not empty after draining every retained record") &&
       ok;

  buffer->MarkRetired();
  ok = Check(buffer->IsRetired() &&
                 !buffer->TryPush(MakeRecord(2000000, 1)) &&
                 buffer->DroppedCount() == kFailedPushes,
             "retired buffer accepted a push or changed dropped count") &&
       ok;
  return Check(ok, "drop-newest exactness test failed");
}

bool TestThreadExitAndReapCycles() {
  constexpr std::size_t kCycles = 200;
  ThreadBufferRegistry registry;
  bool ok = true;

  for (std::size_t cycle = 0; cycle < kCycles; ++cycle) {
    bool thread_ok = false;
    std::thread worker([&thread_ok, &registry, cycle] {
      std::shared_ptr<ThreadTraceBuffer> buffer =
          registry.GetOrCreateForCurrentThread();
      thread_ok =
          buffer && buffer->Epoch() == 1 &&
          buffer->TryPush(MakeRecord(
              cycle + 1, static_cast<std::uint16_t>(cycle + 1)));
    });
    worker.join();

    ok = Check(thread_ok, "worker did not create and write its slot") && ok;
    const auto buffers = registry.SnapshotBuffers();
    ok = Check(buffers.size() == 1 && buffers.front()->IsRetired(),
               "thread exit did not retire its registered slot") &&
         ok;

    std::vector<TraceRecord> records;
    if (!buffers.empty()) {
      buffers.front()->Drain(records, 1);
    }
    ok = Check(records.size() == 1 && records.front().sequence == 1,
               "cycle record was lost during thread exit") &&
         ok;
    ok = Check(registry.ReapRetiredEmpty() == 1 &&
                   registry.SnapshotBuffers().empty(),
               "retired empty slot was not reaped exactly once") &&
         ok;
  }

  return Check(ok, "200 thread exit/reap cycles failed");
}

bool TestEpochSwitchAcrossSurvivingThreads() {
  constexpr std::size_t kThreadCount = 3;
  ThreadBufferRegistry registry;
  std::array<std::shared_ptr<ThreadTraceBuffer>, kThreadCount>
      first_buffers;
  std::array<std::shared_ptr<ThreadTraceBuffer>, kThreadCount>
      second_buffers;
  std::array<bool, kThreadCount> workers_ok{};
  std::atomic<std::size_t> first_ready{0};
  std::atomic<bool> advance{false};
  std::atomic<std::size_t> second_ready{0};
  std::atomic<bool> finish{false};
  std::array<std::thread, kThreadCount> workers;

  for (std::size_t index = 0; index < workers.size(); ++index) {
    workers[index] = std::thread([&, index] {
      const std::shared_ptr<ThreadTraceBuffer> first =
          registry.GetOrCreateForCurrentThread();
      const bool first_pushed =
          first && first->Epoch() == 1 &&
          first->TryPush(MakeRecord(100 + index,
                                    static_cast<std::uint16_t>(index + 1)));
      first_buffers[index] = first;
      first_ready.fetch_add(1, std::memory_order_release);

      while (!advance.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }

      const std::shared_ptr<ThreadTraceBuffer> second =
          registry.GetOrCreateForCurrentThread();
      const bool switched =
          second && second != first && second->Epoch() == 2 &&
          first->IsRetired() &&
          second->TryPush(MakeRecord(
              200 + index, static_cast<std::uint16_t>(10 + index)));
      second_buffers[index] = second;
      workers_ok[index] = first_pushed && switched;
      second_ready.fetch_add(1, std::memory_order_release);

      while (!finish.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
    });
  }

  while (first_ready.load(std::memory_order_acquire) != kThreadCount) {
    std::this_thread::yield();
  }
  const bool epoch_ok = registry.CurrentEpoch() == 1 &&
                        registry.AdvanceEpoch() == 2 &&
                        registry.CurrentEpoch() == 2;
  {
    const auto old_buffers = registry.SnapshotBuffers();
    if (old_buffers.size() != kThreadCount) {
      workers_ok.fill(false);
    }
    for (const std::shared_ptr<ThreadTraceBuffer>& buffer : old_buffers) {
      if (buffer->Epoch() != 1 || !buffer->IsRetired()) {
        workers_ok.fill(false);
      }
    }
  }
  advance.store(true, std::memory_order_release);

  while (second_ready.load(std::memory_order_acquire) != kThreadCount) {
    std::this_thread::yield();
  }

  bool ok = Check(epoch_ok, "registry epoch did not advance from 1 to 2");
  for (std::size_t index = 0; index < kThreadCount; ++index) {
    ok = Check(workers_ok[index],
               "surviving worker did not switch and write the new epoch") &&
         Check(second_buffers[index] &&
                   second_buffers[index] != first_buffers[index] &&
                   second_buffers[index]->Epoch() == 2,
               "surviving worker reused its retired epoch slot") &&
         ok;
  }

  const auto all_buffers = registry.SnapshotBuffers();
  ok = Check(all_buffers.size() == kThreadCount * 2,
             "epoch switch did not register one new slot per worker") &&
       ok;
  for (const std::shared_ptr<ThreadTraceBuffer>& buffer : all_buffers) {
    std::vector<TraceRecord> records;
    ok = Check(buffer->Drain(records, 2) == 1 && records.size() == 1 &&
                   records.front().sequence == 1 &&
                   ((buffer->Epoch() == 1 &&
                     records.front().timestamp_ns >= 100 &&
                     records.front().timestamp_ns < 200) ||
                    (buffer->Epoch() == 2 &&
                     records.front().timestamp_ns >= 200 &&
                     records.front().timestamp_ns < 300)),
               "a worker wrote its second record to the retired slot") &&
         ok;
  }

  finish.store(true, std::memory_order_release);
  for (std::thread& worker : workers) {
    worker.join();
  }
  ok = Check(registry.ReapRetiredEmpty() == kThreadCount * 2,
             "cross-epoch empty slots were not all reaped") &&
       ok;
  return Check(ok, "surviving-thread epoch switch test failed");
}

bool TestConcurrentProducerAndConsumer() {
  constexpr std::size_t kAttempts = 100000;
  auto buffer = std::make_shared<ThreadTraceBuffer>(1, 999);
  std::atomic<bool> producer_done{false};

  std::thread producer([buffer, &producer_done] {
    for (std::size_t index = 0; index < kAttempts; ++index) {
      static_cast<void>(buffer->TryPush(MakeRecord(
          index + 1, static_cast<std::uint16_t>(index & 0xFFFFu))));
    }
    producer_done.store(true, std::memory_order_release);
  });

  std::vector<TraceRecord> records;
  bool ok = true;
  while (!producer_done.load(std::memory_order_acquire) ||
         buffer->ApproxSize() != 0) {
    const std::size_t drained = buffer->Drain(records, 512);
    if (drained == 0) {
      std::this_thread::yield();
    }
  }
  producer.join();
  buffer->Drain(records, kAttempts);

  ok = Check(records.size() + buffer->DroppedCount() == kAttempts,
             "concurrent push/drain lost records without counting drops") &&
       ok;
  std::uint64_t expected_sequence = 0;
  for (const TraceRecord& record : records) {
    ++expected_sequence;
    ok = Check(record.sequence == expected_sequence &&
                   record.thread_id == 999,
               "single-consumer drain changed accepted sequence order") &&
         ok;
  }
  return Check(ok, "concurrent producer/consumer test failed");
}

bool TestReapRequiresDetachedAndEmpty() {
  bool ok = true;
  {
    ThreadBufferRegistry registry;
    std::shared_ptr<ThreadTraceBuffer> buffer;
    bool worker_ok = false;
    std::thread worker([&] {
      buffer = registry.GetOrCreateForCurrentThread();
      worker_ok =
          buffer &&
          buffer->TryPush(MakeRecord(301, 1));
    });
    worker.join();

    ok = Check(worker_ok, "producer failed to leave an unread record") && ok;
    const auto before_reap = registry.SnapshotBuffers();
    ok = Check(before_reap.size() == 1 && buffer &&
                   buffer->IsRetired() && buffer->IsProducerDetached() &&
                   buffer->ApproxSize() == 1,
               "exited producer did not retire and detach its nonempty buffer") &&
         ok;
    ok = Check(registry.ReapRetiredEmpty() == 0 &&
                   registry.SnapshotBuffers().size() == 1 &&
                   buffer->ApproxSize() == 1,
               "reaper removed unread records from a detached buffer") &&
         ok;

    std::vector<TraceRecord> records;
    ok = Check(buffer->Drain(records, 1) == 1 && records.size() == 1 &&
                   records.front().timestamp_ns == 301,
               "unread record changed while reaping was blocked") &&
         ok;
    ok = Check(registry.ReapRetiredEmpty() == 1 &&
                   registry.SnapshotBuffers().empty(),
               "drained detached buffer was not reaped") &&
         ok;
  }

  {
    ThreadBufferRegistry registry;
    std::shared_ptr<ThreadTraceBuffer> buffer;
    std::atomic<bool> ready{false};
    std::atomic<bool> exit_requested{false};
    bool worker_ok = false;
    std::thread worker([&] {
      buffer = registry.GetOrCreateForCurrentThread();
      worker_ok =
          buffer && buffer->TryPush(MakeRecord(302, 2));
      ready.store(true, std::memory_order_release);
      while (!exit_requested.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
    });
    while (!ready.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }

    const bool epoch_ok = registry.AdvanceEpoch() == 2;
    std::vector<TraceRecord> records;
    const bool drained =
        buffer && buffer->Drain(records, 2) == 1 &&
        records.front().timestamp_ns == 302;
    const bool blocked_while_attached =
        buffer && !buffer->IsProducerDetached() &&
        registry.ReapRetiredEmpty() == 0 &&
        registry.SnapshotBuffers().size() == 1;
    ok = Check(worker_ok, "surviving producer failed to write its slot") &&
         Check(epoch_ok, "epoch retirement failed before reaping") &&
         Check(drained, "retired buffer could not be drained") &&
         Check(blocked_while_attached,
               "reaper removed a retired buffer while its producer was attached") &&
         ok;

    exit_requested.store(true, std::memory_order_release);
    worker.join();
    ok = Check(buffer && buffer->IsProducerDetached() &&
                   registry.ReapRetiredEmpty() == 1,
               "detached empty buffer was not reaped after producer exit") &&
         ok;
  }

  return Check(ok, "detach-aware reaping test failed");
}

bool TestProducerExitAfterRegistryDestruction() {
  auto registry = std::make_unique<ThreadBufferRegistry>();
  std::atomic<bool> ready{false};
  std::atomic<bool> exit_requested{false};
  std::weak_ptr<ThreadTraceBuffer> buffer_weak;
  bool worker_ok = false;

  std::thread worker([&] {
    std::shared_ptr<ThreadTraceBuffer> buffer =
        registry->GetOrCreateForCurrentThread();
    buffer_weak = buffer;
    ready.store(true, std::memory_order_release);
    while (!exit_requested.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    worker_ok =
        buffer && buffer->IsRetired() &&
        !buffer->IsProducerDetached() &&
        !buffer->TryPush(MakeRecord(401, 1));
  });
  while (!ready.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }

  registry.reset();
  exit_requested.store(true, std::memory_order_release);
  worker.join();

  return Check(worker_ok,
               "producer did not observe retirement after registry destruction") &&
         Check(buffer_weak.expired(),
               "buffer outlived the producer that exited after registry destruction");
}

bool TestSameThreadSwitchAcrossDestroyedRegistry() {
  alignas(ThreadBufferRegistry)
      std::byte registry_storage[sizeof(ThreadBufferRegistry)];
  ThreadBufferRegistry* registry =
      ::new (static_cast<void*>(registry_storage)) ThreadBufferRegistry();
  std::shared_ptr<ThreadTraceBuffer> first =
      registry->GetOrCreateForCurrentThread();
  bool ok =
      Check(first && first->Epoch() == 1 &&
                first->TryPush(MakeRecord(501, 1)),
            "first registry did not create and receive an epoch-one record");

  registry->~ThreadBufferRegistry();
  registry =
      ::new (static_cast<void*>(registry_storage)) ThreadBufferRegistry();
  const std::uint64_t second_epoch = registry->AdvanceEpoch();
  std::shared_ptr<ThreadTraceBuffer> second =
      registry->GetOrCreateForCurrentThread();
  ok = Check(second_epoch == 2 && second && second != first &&
                 second->Epoch() == 2 && !second->IsRetired() &&
                 first->IsRetired() && first->IsProducerDetached(),
             "registry address reuse caused a stale buffer binding") &&
       ok;
  ok = Check(!first->TryPush(MakeRecord(502, 2)) &&
                 second->TryPush(MakeRecord(503, 3)),
             "same-thread switch reused or mixed the old epoch buffer") &&
       ok;

  const auto registered = registry->SnapshotBuffers();
  std::vector<TraceRecord> first_records;
  std::vector<TraceRecord> second_records;
  const std::size_t first_drained =
      first->Drain(first_records, 2);
  const std::size_t second_drained =
      second->Drain(second_records, 2);
  ok = Check(registered.size() == 1 && registered.front() == second &&
                 first_drained == 1 && first_records.front().timestamp_ns == 501 &&
                 second_drained == 1 &&
                 second_records.front().timestamp_ns == 503 &&
                 second_records.front().sequence == 1,
             "regA and regB buffers mixed records or epochs") &&
       ok;

  registry->~ThreadBufferRegistry();
  return Check(ok, "same-thread registry switch test failed");
}

bool TestRawBufferFastPath() {
  ThreadBufferRegistry registry;
  std::shared_ptr<ThreadTraceBuffer> owner =
      registry.GetOrCreateForCurrentThread();
  const long references = owner.use_count();
  ThreadTraceBuffer* raw = registry.GetOrCreateRawForCurrentThread();
  bool ok =
      Check(raw != nullptr && raw == owner.get(),
            "raw fast path did not return the owned buffer") &&
      Check(owner.use_count() == references,
            "raw fast path changed the shared_ptr reference count") &&
      Check(raw != nullptr && raw->TryPush(MakeRecord(601, 1)),
            "raw fast path could not push to its buffer");

  const auto registered = registry.SnapshotBuffers();
  ok = Check(registered.size() == 1 && registered.front().get() == raw,
             "raw fast path returned a buffer outside the registry") &&
       ok;

  const std::uint64_t next_epoch = registry.AdvanceEpoch();
  ThreadTraceBuffer* next_raw = registry.GetOrCreateRawForCurrentThread();
  ok = Check(next_epoch == 2 && next_raw != nullptr && next_raw != raw &&
                 next_raw->Epoch() == 2 && !next_raw->IsRetired() &&
                 raw->IsRetired() && raw->IsProducerDetached(),
             "raw fast path did not switch cleanly across an epoch") &&
       Check(next_raw != nullptr && next_raw->TryPush(MakeRecord(602, 2)),
             "raw fast path could not push to the new epoch buffer") &&
       ok;

  std::vector<TraceRecord> old_records;
  std::vector<TraceRecord> new_records;
  if (raw != nullptr) {
    raw->Drain(old_records, 2);
  }
  if (next_raw != nullptr) {
    next_raw->Drain(new_records, 2);
  }
  ok = Check(old_records.size() == 1 &&
                 old_records.front().timestamp_ns == 601 &&
                 new_records.size() == 1 &&
                 new_records.front().timestamp_ns == 602,
             "raw fast path mixed or lost epoch records") &&
       ok;
  return Check(ok, "raw buffer fast-path test failed");
}

}  // namespace

int main() {
  const bool ok = TestDropNewestExactness() &&
                  TestThreadExitAndReapCycles() &&
                  TestEpochSwitchAcrossSurvivingThreads() &&
                  TestConcurrentProducerAndConsumer() &&
                  TestReapRequiresDetachedAndEmpty() &&
                  TestProducerExitAfterRegistryDestruction() &&
                  TestSameThreadSwitchAcrossDestroyedRegistry() &&
                  TestRawBufferFastPath();
  return ok ? 0 : 1;
}
