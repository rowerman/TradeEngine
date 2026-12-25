#ifndef TE_TRACING_INTERNAL_AGGREGATOR_H
#define TE_TRACING_INTERNAL_AGGREGATOR_H

#include "te/tracing/types.h"
#include "thread_buffer.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

namespace te::tracing::internal {

using RecordSink = std::function<void(const TraceRecord&)>;

struct AggregatorConfig {
  std::uint64_t reorder_window_ns = 2'000'000;
  std::uint64_t idle_grace_ns = 10'000'000;
  std::uint64_t poll_interval_us = 200;
  std::size_t max_drain_per_buffer = 1024;
};

class RecorderAggregator final {
 public:
  RecorderAggregator(ThreadBufferRegistry& registry,
                     RecordSink sink,
                     AggregatorConfig config = {});
  ~RecorderAggregator();

  RecorderAggregator(const RecorderAggregator&) = delete;
  RecorderAggregator& operator=(const RecorderAggregator&) = delete;
  RecorderAggregator(RecorderAggregator&&) = delete;
  RecorderAggregator& operator=(RecorderAggregator&&) = delete;

  void Start();
  void Stop();

  // The background worker is the only consumer while it is running.
  // DrainOnce rejects calls made during that time.
  std::size_t DrainOnce(std::uint64_t now_ns);
  // The background worker must be stopped before this final single-consumer
  // drain. It rejects calls made while background processing is active.
  std::size_t FlushAll();

  [[nodiscard]] std::uint64_t EmittedCount() const noexcept;
  [[nodiscard]] std::uint64_t DroppedCount() const noexcept;
  // Counts records currently in the aggregator min-heap, not records still in
  // thread-local ring buffers.
  [[nodiscard]] std::size_t BufferedCount() const noexcept;
  [[nodiscard]] std::uint64_t LastWatermarkNs() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace te::tracing::internal

#endif  // TE_TRACING_INTERNAL_AGGREGATOR_H
