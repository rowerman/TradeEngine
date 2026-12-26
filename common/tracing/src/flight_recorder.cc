#include "te/tracing/flight_recorder.h"

#include "aggregator.h"
#include "te/tracing/clock.h"
#include "thread_buffer.h"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace te::tracing {

namespace {

constexpr std::uint64_t kActiveBit = 1;

struct EmitterGuard {
  explicit EmitterGuard(std::atomic<std::uint64_t>& count) noexcept
      : count(count) {}

  ~EmitterGuard() {
    count.fetch_sub(1, std::memory_order_release);
  }

  std::atomic<std::uint64_t>& count;
};

RecorderStats SnapshotAggregator(
    const std::shared_ptr<internal::RecorderAggregator>& aggregator,
    bool running,
    std::uint64_t epoch) noexcept {
  if (!aggregator) {
    return RecorderStats{0, 0, 0, 0, epoch, running};
  }
  return RecorderStats{
      aggregator->EmittedCount(),
      aggregator->DroppedCount(),
      aggregator->BufferedCount(),
      aggregator->LastWatermarkNs(),
      epoch,
      running};
}

}  // namespace

struct FlightRecorder::Impl {
  std::shared_ptr<internal::RecorderAggregator> GetAggregator() const {
    std::lock_guard<std::mutex> lock(aggregate_mutex);
    return aggregator;
  }

  void PublishAggregator(
      std::shared_ptr<internal::RecorderAggregator> next_aggregator,
      std::uint64_t next_epoch) {
    {
      std::lock_guard<std::mutex> lock(aggregate_mutex);
      aggregator = std::move(next_aggregator);
      last_stats = RecorderStats{0, 0, 0, 0, next_epoch, false};
    }
    epoch.store(next_epoch, std::memory_order_release);
  }

  void PublishFinalStats(
      const std::shared_ptr<internal::RecorderAggregator>& finished,
      const RecorderStats& stats) {
    std::lock_guard<std::mutex> lock(aggregate_mutex);
    last_stats = stats;
    if (aggregator == finished) {
      aggregator.reset();
    }
  }

  std::mutex lifecycle_mutex;
  // The low bit is the active flag and the high bits are the run generation.
  // Packing them lets stopped emitters reject with one atomic load.
  std::atomic<std::uint64_t> active_generation{0};
  std::atomic<std::uint64_t> emitters{0};
  std::atomic<std::uint64_t> epoch{0};

  internal::ThreadBufferRegistry registry;

  mutable std::mutex aggregate_mutex;
  std::shared_ptr<internal::RecorderAggregator> aggregator;
  RecorderStats last_stats{0, 0, 0, 0, 0, false};
};

FlightRecorder::FlightRecorder() : impl_(std::make_unique<Impl>()) {}

FlightRecorder::~FlightRecorder() {
  try {
    static_cast<void>(StopAndFlush());
  } catch (...) {
  }
}

FlightRecorder& FlightRecorder::Instance() noexcept {
  static FlightRecorder* instance = [] {
    auto* recorder = new FlightRecorder();
    std::atexit([] {
      try {
        FlightRecorder::Instance().Shutdown();
      } catch (...) {
      }
    });
    return recorder;
  }();
  return *instance;
}

bool FlightRecorder::Start(RecordSink sink, RecorderConfig config) {
  std::lock_guard<std::mutex> lock(impl_->lifecycle_mutex);
  if ((impl_->active_generation.load(std::memory_order_acquire) &
       kActiveBit) != 0 ||
      impl_->GetAggregator()) {
    return false;
  }

  if (config.warm_up_clock) {
    static_cast<void>(TraceClock::Info());
  }

  internal::AggregatorConfig aggregator_config;
  aggregator_config.reorder_window_ns = config.reorder_window_ns;
  aggregator_config.idle_grace_ns = config.idle_grace_ns;
  aggregator_config.poll_interval_us = config.poll_interval_us;
  aggregator_config.max_drain_per_buffer = config.max_drain_per_buffer;

  auto aggregator = std::make_shared<internal::RecorderAggregator>(
      impl_->registry, std::move(sink), aggregator_config);
  aggregator->Start();

  const std::uint64_t epoch = impl_->registry.CurrentEpoch();
  const std::uint64_t generation =
      (impl_->active_generation.load(std::memory_order_relaxed) >> 1) + 1;
  impl_->PublishAggregator(std::move(aggregator), epoch);
  detail::GlobalActiveRecorders().fetch_add(1, std::memory_order_relaxed);
  impl_->active_generation.store(
      (generation << 1) | kActiveBit, std::memory_order_release);
  return true;
}

bool FlightRecorder::StopAndFlush() {
  std::lock_guard<std::mutex> lock(impl_->lifecycle_mutex);
  const std::uint64_t active_generation =
      impl_->active_generation.load(std::memory_order_acquire);
  if ((active_generation & kActiveBit) == 0) {
    return false;
  }

  impl_->active_generation.store(
      active_generation & ~kActiveBit, std::memory_order_seq_cst);
  detail::GlobalActiveRecorders().fetch_sub(1, std::memory_order_relaxed);
  const std::shared_ptr<internal::RecorderAggregator> aggregator =
      impl_->GetAggregator();
  const std::uint64_t run_epoch =
      impl_->epoch.load(std::memory_order_acquire);

  std::exception_ptr failure;
  try {
    static_cast<void>(impl_->registry.AdvanceEpoch());
    while (impl_->emitters.load(std::memory_order_seq_cst) != 0) {
      std::this_thread::yield();
    }
  } catch (...) {
    failure = std::current_exception();
  }

  bool worker_stopped = !aggregator;
  if (aggregator) {
    try {
      aggregator->Stop();
      worker_stopped = true;
      if (!failure) {
        static_cast<void>(aggregator->FlushAll());
      }
    } catch (...) {
      if (!failure) {
        failure = std::current_exception();
      }
    }

    if (!worker_stopped) {
      try {
        aggregator->Stop();
      } catch (...) {
        if (!failure) {
          failure = std::current_exception();
        }
      }
    }

    const RecorderStats final_stats = SnapshotAggregator(
        aggregator, false, run_epoch);
    impl_->PublishFinalStats(aggregator, final_stats);
  }

  if (failure) {
    std::rethrow_exception(failure);
  }
  return static_cast<bool>(aggregator);
}

bool FlightRecorder::Emit(const TraceRecord& record) noexcept {
  const std::uint64_t expected =
      impl_->active_generation.load(std::memory_order_acquire);
  if ((expected & kActiveBit) == 0) {
    return false;
  }

  impl_->emitters.fetch_add(1, std::memory_order_seq_cst);
  EmitterGuard guard(impl_->emitters);
  if (impl_->active_generation.load(std::memory_order_seq_cst) != expected) {
    return false;
  }

  TraceRecord queued = record;
  if (queued.timestamp_ns == 0) {
    queued.timestamp_ns = TraceClock::NowNs();
  }

  try {
    internal::ThreadTraceBuffer* buffer =
        impl_->registry.GetOrCreateRawForCurrentThread();
    return buffer && buffer->TryPush(queued);
  } catch (...) {
    return false;
  }
}

bool FlightRecorder::IsRunning() const noexcept {
  return (impl_->active_generation.load(std::memory_order_acquire) &
          kActiveBit) != 0;
}

RecorderStats FlightRecorder::Stats() const noexcept {
  std::shared_ptr<internal::RecorderAggregator> aggregator;
  RecorderStats last_stats{};
  {
    std::lock_guard<std::mutex> lock(impl_->aggregate_mutex);
    aggregator = impl_->aggregator;
    last_stats = impl_->last_stats;
  }

  if (!aggregator) {
    return last_stats;
  }
  return SnapshotAggregator(
      aggregator,
      (impl_->active_generation.load(std::memory_order_acquire) &
       kActiveBit) != 0,
      impl_->epoch.load(std::memory_order_acquire));
}

void FlightRecorder::Shutdown() {
  static_cast<void>(StopAndFlush());
}

}  // namespace te::tracing
