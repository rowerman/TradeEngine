#include "aggregator.h"

#include "te/tracing/clock.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <queue>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace te::tracing::internal {

namespace {

bool RecordComesAfter(const TraceRecord& lhs, const TraceRecord& rhs) noexcept {
  if (lhs.timestamp_ns != rhs.timestamp_ns) {
    return lhs.timestamp_ns > rhs.timestamp_ns;
  }
  if (lhs.thread_id != rhs.thread_id) {
    return lhs.thread_id > rhs.thread_id;
  }
  return lhs.sequence > rhs.sequence;
}

}  // namespace

struct RecorderAggregator::Impl {
  using RecordHeap =
      std::priority_queue<TraceRecord,
                          std::vector<TraceRecord>,
                          decltype(&RecordComesAfter)>;

  struct BufferProgress {
    std::uint64_t observed_producer_ts = 0;
    std::uint64_t observed_dropped = 0;
    std::uint64_t last_record_ts = 0;
    std::uint64_t last_activity_ns = 0;
    bool has_record = false;
    bool has_backlog = false;
  };

  Impl(ThreadBufferRegistry& registry, RecordSink sink, AggregatorConfig config)
      : registry(registry),
        sink(std::move(sink)),
        config(config),
        heap(&RecordComesAfter) {
    scratch_records.reserve(ThreadTraceBuffer::Capacity());
  }

  std::size_t DrainOnce(std::uint64_t now_ns) {
    std::lock_guard<std::mutex> drain_lock(drain_mutex);
    const std::vector<std::shared_ptr<ThreadTraceBuffer>> buffers =
        registry.SnapshotBuffers();
    DrainBuffers(buffers, false);
    const std::uint64_t watermark = ComputeWatermark(buffers, now_ns);
    const std::size_t emitted = EmitThrough(watermark);
    UpdateCounts();
    ReapAndForgetBuffers();
    return emitted;
  }

  std::size_t FlushAll() {
    std::lock_guard<std::mutex> drain_lock(drain_mutex);

    for (;;) {
      const std::vector<std::shared_ptr<ThreadTraceBuffer>> buffers =
          registry.SnapshotBuffers();
      const std::size_t drained = DrainBuffers(buffers, true);
      if (drained == 0) {
        break;
      }
    }

    std::size_t emitted = 0;
    try {
      while (!heap.empty()) {
        const TraceRecord& record = heap.top();
        if (sink) {
          sink(record);
        }
        heap.pop();
        ++emitted;
      }
    } catch (...) {
      FinishEmission(emitted);
      throw;
    }
    FinishEmission(emitted);

    if (has_global_max) {
      const std::uint64_t previous =
          last_watermark_ns.load(std::memory_order_relaxed);
      last_watermark_ns.store(std::max(previous, global_max_ts),
                              std::memory_order_release);
    }
    UpdateCounts();
    ReapAndForgetBuffers();
    return emitted;
  }

  std::size_t DrainBuffers(
      const std::vector<std::shared_ptr<ThreadTraceBuffer>>& buffers,
      bool drain_all) {
    std::size_t drained_this_pass = 0;

    for (const std::shared_ptr<ThreadTraceBuffer>& buffer : buffers) {
      scratch_records.clear();
      const std::size_t limit =
          drain_all ? buffer->UsableCapacity() : config.max_drain_per_buffer;
      const std::size_t drained = buffer->Drain(scratch_records, limit);
      drained_this_pass += drained;

      BufferProgress& progress = buffer_progress[buffer];
      const std::uint64_t dropped = buffer->DroppedCount();
      const std::uint64_t producer_ts = buffer->LastProduceNs();
      const bool producer_activity =
          producer_ts != 0 && producer_ts != progress.observed_producer_ts;
      const bool record_activity = !scratch_records.empty();

      if (dropped > progress.observed_dropped) {
        dropped_count.fetch_add(dropped - progress.observed_dropped,
                                std::memory_order_relaxed);
      }
      progress.observed_dropped = dropped;

      if (record_activity) {
        progress.last_record_ts = scratch_records.back().timestamp_ns;
        progress.has_record = true;
      }
      if (record_activity || producer_activity) {
        std::uint64_t activity_ts = progress.last_activity_ns;
        if (record_activity) {
          activity_ts =
              std::max(activity_ts, scratch_records.back().timestamp_ns);
        }
        if (producer_activity) {
          activity_ts = std::max(activity_ts, producer_ts);
        }
        progress.last_activity_ns = activity_ts;
      }
      progress.has_backlog = limit > 0 && drained == limit;
      progress.observed_producer_ts = producer_ts;

      for (const TraceRecord& record : scratch_records) {
        heap.push(record);
        if (!has_global_max || record.timestamp_ns > global_max_ts) {
          global_max_ts = record.timestamp_ns;
          has_global_max = true;
        }
      }
    }
    return drained_this_pass;
  }

  std::uint64_t ComputeWatermark(
      const std::vector<std::shared_ptr<ThreadTraceBuffer>>& buffers,
      std::uint64_t now_ns) {
    std::uint64_t watermark = 0;
    if (has_global_max) {
      watermark = global_max_ts > config.reorder_window_ns
                      ? global_max_ts - config.reorder_window_ns
                      : 0;
    }

    const std::uint64_t reference_ns =
        has_global_max ? std::max(now_ns, global_max_ts) : now_ns;
    for (const std::shared_ptr<ThreadTraceBuffer>& buffer : buffers) {
      const auto progress_it = buffer_progress.find(buffer);
      if (progress_it == buffer_progress.end()) {
        continue;
      }

      const BufferProgress& progress = progress_it->second;
      if (progress.has_backlog) {
        watermark = std::min(watermark, progress.last_record_ts);
        continue;
      }
      if (buffer->IsRetired() || buffer->IsProducerDetached()) {
        continue;
      }
      if (!progress.has_record) {
        continue;
      }
      const bool idle =
          reference_ns > progress.last_activity_ns &&
          reference_ns - progress.last_activity_ns > config.idle_grace_ns;
      if (!idle && progress.last_record_ts < watermark) {
        watermark = progress.last_record_ts;
      }
    }

    const std::uint64_t previous =
        last_watermark_ns.load(std::memory_order_relaxed);
    watermark = std::max(watermark, previous);
    last_watermark_ns.store(watermark, std::memory_order_release);
    return watermark;
  }

  std::size_t EmitThrough(std::uint64_t watermark) {
    std::size_t emitted = 0;
    try {
      while (!heap.empty() && heap.top().timestamp_ns <= watermark) {
        const TraceRecord& record = heap.top();
        if (sink) {
          sink(record);
        }
        // A failed sink call leaves its record buffered for inspection/retry.
        heap.pop();
        ++emitted;
      }
    } catch (...) {
      FinishEmission(emitted);
      throw;
    }
    FinishEmission(emitted);
    return emitted;
  }

  void FinishEmission(std::size_t emitted) noexcept {
    emitted_count.fetch_add(emitted, std::memory_order_relaxed);
    buffered_count.store(heap.size(), std::memory_order_release);
  }

  void UpdateCounts() noexcept {
    buffered_count.store(heap.size(), std::memory_order_release);
  }

  void ReapAndForgetBuffers() {
    registry.ReapRetiredEmpty();
    const std::vector<std::shared_ptr<ThreadTraceBuffer>> remaining =
        registry.SnapshotBuffers();
    std::unordered_set<const ThreadTraceBuffer*> remaining_buffers;
    remaining_buffers.reserve(remaining.size());
    for (const std::shared_ptr<ThreadTraceBuffer>& buffer : remaining) {
      remaining_buffers.insert(buffer.get());
    }

    for (auto it = buffer_progress.begin(); it != buffer_progress.end();) {
      if (remaining_buffers.find(it->first.get()) ==
          remaining_buffers.end()) {
        const std::uint64_t dropped = it->first->DroppedCount();
        if (dropped > it->second.observed_dropped) {
          dropped_count.fetch_add(dropped - it->second.observed_dropped,
                                  std::memory_order_relaxed);
        }
        it = buffer_progress.erase(it);
      } else {
        ++it;
      }
    }
  }

  void Run() {
    for (;;) {
      {
        std::lock_guard<std::mutex> lock(wake_mutex);
        if (stop_requested) {
          break;
        }
      }
      try {
        static_cast<void>(DrainOnce(TraceClock::NowNs()));
      } catch (...) {
        std::lock_guard<std::mutex> lock(wake_mutex);
        stop_requested = true;
        break;
      }

      std::unique_lock<std::mutex> lock(wake_mutex);
      if (stop_requested) {
        break;
      }

      constexpr std::uint64_t kMaxWaitUs = 24ULL * 60 * 60 * 1'000'000;
      const std::uint64_t wait_us =
          std::min(config.poll_interval_us, kMaxWaitUs);
      const auto interval =
          std::chrono::microseconds(static_cast<std::chrono::microseconds::rep>(
              wait_us));
      if (wake.wait_for(lock, interval, [this] {
            return stop_requested;
          })) {
        break;
      }
    }
  }

  ThreadBufferRegistry& registry;
  const RecordSink sink;
  const AggregatorConfig config;

  std::mutex drain_mutex;
  RecordHeap heap;
  std::vector<TraceRecord> scratch_records;
  std::unordered_map<std::shared_ptr<ThreadTraceBuffer>, BufferProgress>
      buffer_progress;
  std::uint64_t global_max_ts = 0;
  bool has_global_max = false;

  std::mutex lifecycle_mutex;
  std::mutex wake_mutex;
  std::condition_variable wake;
  std::thread worker;
  bool stop_requested = false;
  std::atomic<bool> running{false};

  std::atomic<std::uint64_t> emitted_count{0};
  std::atomic<std::uint64_t> dropped_count{0};
  std::atomic<std::size_t> buffered_count{0};
  std::atomic<std::uint64_t> last_watermark_ns{0};
};

RecorderAggregator::RecorderAggregator(ThreadBufferRegistry& registry,
                                       RecordSink sink,
                                       AggregatorConfig config)
    : impl_(std::make_unique<Impl>(
          registry, std::move(sink), config)) {}

RecorderAggregator::~RecorderAggregator() {
  Stop();
}

void RecorderAggregator::Start() {
  std::lock_guard<std::mutex> lifecycle_lock(
      impl_->lifecycle_mutex);
  if (impl_->running.load(std::memory_order_acquire)) {
    return;
  }
  {
    std::lock_guard<std::mutex> wake_lock(impl_->wake_mutex);
    impl_->stop_requested = false;
  }
  impl_->running.store(true, std::memory_order_release);
  try {
    impl_->worker = std::thread([this] {
      impl_->Run();
    });
  } catch (...) {
    impl_->running.store(false, std::memory_order_release);
    throw;
  }
}

void RecorderAggregator::Stop() {
  std::lock_guard<std::mutex> lifecycle_lock(
      impl_->lifecycle_mutex);
  if (!impl_->worker.joinable()) {
    impl_->running.store(false, std::memory_order_release);
    return;
  }

  {
    std::lock_guard<std::mutex> wake_lock(impl_->wake_mutex);
    impl_->stop_requested = true;
  }
  impl_->wake.notify_all();
  impl_->worker.join();
  impl_->running.store(false, std::memory_order_release);
}

std::size_t RecorderAggregator::DrainOnce(std::uint64_t now_ns) {
  std::lock_guard<std::mutex> lifecycle_lock(
      impl_->lifecycle_mutex);
  if (impl_->running.load(std::memory_order_acquire)) {
    throw std::logic_error(
        "DrainOnce cannot run while RecorderAggregator is active");
  }
  return impl_->DrainOnce(now_ns);
}

std::size_t RecorderAggregator::FlushAll() {
  std::lock_guard<std::mutex> lifecycle_lock(
      impl_->lifecycle_mutex);
  if (impl_->running.load(std::memory_order_acquire)) {
    throw std::logic_error(
        "FlushAll cannot run while RecorderAggregator is active");
  }
  return impl_->FlushAll();
}

std::uint64_t RecorderAggregator::EmittedCount() const noexcept {
  return impl_->emitted_count.load(std::memory_order_acquire);
}

std::uint64_t RecorderAggregator::DroppedCount() const noexcept {
  return impl_->dropped_count.load(std::memory_order_acquire);
}

std::size_t RecorderAggregator::BufferedCount() const noexcept {
  return impl_->buffered_count.load(std::memory_order_acquire);
}

std::uint64_t RecorderAggregator::LastWatermarkNs() const noexcept {
  return impl_->last_watermark_ns.load(std::memory_order_acquire);
}

}  // namespace te::tracing::internal
