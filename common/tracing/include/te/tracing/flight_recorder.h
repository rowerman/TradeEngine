#ifndef TE_TRACING_FLIGHT_RECORDER_H
#define TE_TRACING_FLIGHT_RECORDER_H

#include "te/tracing/types.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

namespace te::tracing {

using RecordSink = std::function<void(const TraceRecord&)>;

struct RecorderConfig {
  std::uint64_t reorder_window_ns = 2'000'000;
  std::uint64_t idle_grace_ns = 10'000'000;
  std::uint64_t poll_interval_us = 200;
  std::size_t max_drain_per_buffer = 1024;
  bool warm_up_clock = true;
};

struct RecorderStats {
  std::uint64_t emitted_count;
  std::uint64_t dropped_count;
  std::size_t buffered_count;
  std::uint64_t last_watermark_ns;
  std::uint64_t epoch;
  bool running;
};

namespace detail {

static_assert(std::atomic<std::uint32_t>::is_always_lock_free,
              "active recorder storage must remain lock-free");

inline std::atomic<std::uint32_t>& GlobalActiveRecorders() noexcept {
  static std::atomic<std::uint32_t> active_recorders{0};
  return active_recorders;
}

inline bool IsAnyRecorderRunning() noexcept {
  return GlobalActiveRecorders().load(std::memory_order_relaxed) != 0;
}

}  // namespace detail

class FlightRecorder final {
 public:
  FlightRecorder();
  ~FlightRecorder();

  FlightRecorder(const FlightRecorder&) = delete;
  FlightRecorder& operator=(const FlightRecorder&) = delete;
  FlightRecorder(FlightRecorder&&) = delete;
  FlightRecorder& operator=(FlightRecorder&&) = delete;

  static FlightRecorder& Instance() noexcept;

  // Returns false when this recorder is already running.
  bool Start(RecordSink sink, RecorderConfig config = {});

  // Joins the aggregator before the final drain. Returns false when already
  // stopped.
  bool StopAndFlush();

  bool Emit(const TraceRecord& record) noexcept;

  [[nodiscard]] bool IsRunning() const noexcept;

  // While running, returns live counters for the current run. After
  // StopAndFlush(), returns the stable final snapshot for the last run.
  [[nodiscard]] RecorderStats Stats() const noexcept;

  void Shutdown();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace te::tracing

#endif  // TE_TRACING_FLIGHT_RECORDER_H
