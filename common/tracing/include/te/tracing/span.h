#ifndef TE_TRACING_SPAN_H
#define TE_TRACING_SPAN_H

#include "te/tracing/config.h"
#include "te/tracing/flight_recorder.h"
#include "te/tracing/id_generator.h"
#include "te/tracing/types.h"

#include <atomic>
#include <cstdint>

namespace te::tracing {

inline constexpr std::uint32_t kDefaultSampleRate = 1;

namespace detail {

static_assert(std::atomic<std::uint32_t>::is_always_lock_free,
              "sample-rate storage must remain lock-free");

inline std::atomic<std::uint32_t>& SampleRateStorage() noexcept {
  static std::atomic<std::uint32_t> sample_rate{kDefaultSampleRate};
  return sample_rate;
}

inline std::uint64_t MixTraceId(std::uint64_t trace_id) noexcept {
  trace_id += UINT64_C(0x9E3779B97F4A7C15);
  trace_id = (trace_id ^ (trace_id >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
  trace_id = (trace_id ^ (trace_id >> 27)) * UINT64_C(0x94D049BB133111EB);
  return trace_id ^ (trace_id >> 31);
}

}  // namespace detail

inline void SetSampleRate(std::uint32_t rate) noexcept {
  detail::SampleRateStorage().store(rate, std::memory_order_relaxed);
}

[[nodiscard]] inline std::uint32_t SampleRate() noexcept {
  return detail::SampleRateStorage().load(std::memory_order_relaxed);
}

[[nodiscard]] inline bool ShouldSample(TraceId trace_id) noexcept {
  const std::uint32_t rate = SampleRate();
  if (rate == 0) {
    return false;
  }
  if (rate == 1) {
    return true;
  }
  return detail::MixTraceId(trace_id) % rate == 0;
}

#if TE_TRACING_ENABLED

class ScopedSpan final {
 public:
  explicit ScopedSpan(TraceId trace_id = 0) noexcept
      : ScopedSpan(trace_id, 0, 0, 0, 0, 0, nullptr) {}

  explicit ScopedSpan(TraceId trace_id, FlightRecorder& recorder) noexcept
      : ScopedSpan(trace_id, 0, 0, 0, 0, 0, &recorder) {}

  ScopedSpan(TraceId trace_id,
             SpanId parent_span_id,
             std::uint16_t event_id,
             std::uint8_t module_id = 0,
             std::uint64_t arg0 = 0,
             std::uint64_t arg1 = 0) noexcept
      : ScopedSpan(trace_id,
                   parent_span_id,
                   event_id,
                   module_id,
                   arg0,
                   arg1,
                   nullptr) {}

  ScopedSpan(TraceId trace_id,
             SpanId parent_span_id,
             std::uint16_t event_id,
             std::uint8_t module_id,
             std::uint64_t arg0,
             std::uint64_t arg1,
             FlightRecorder& recorder) noexcept
      : ScopedSpan(trace_id,
                   parent_span_id,
                   event_id,
                   module_id,
                   arg0,
                   arg1,
                   &recorder) {}

  ~ScopedSpan() { Finish(); }

  ScopedSpan(const ScopedSpan&) = delete;
  ScopedSpan& operator=(const ScopedSpan&) = delete;

  ScopedSpan(ScopedSpan&& other) noexcept
      : trace_id_(other.trace_id_),
        span_id_(other.span_id_),
        parent_span_id_(other.parent_span_id_),
        event_id_(other.event_id_),
        module_id_(other.module_id_),
        arg0_(other.arg0_),
        arg1_(other.arg1_),
        recorder_(other.recorder_),
        active_(other.active_) {
    other.recorder_ = nullptr;
    other.active_ = false;
  }

  ScopedSpan& operator=(ScopedSpan&& other) noexcept {
    if (this == &other) {
      return *this;
    }

    Finish();
    trace_id_ = other.trace_id_;
    span_id_ = other.span_id_;
    parent_span_id_ = other.parent_span_id_;
    event_id_ = other.event_id_;
    module_id_ = other.module_id_;
    arg0_ = other.arg0_;
    arg1_ = other.arg1_;
    recorder_ = other.recorder_;
    active_ = other.active_;
    other.recorder_ = nullptr;
    other.active_ = false;
    return *this;
  }

  [[nodiscard]] TraceId trace_id() const noexcept { return trace_id_; }
  [[nodiscard]] SpanId span_id() const noexcept { return span_id_; }
  [[nodiscard]] SpanId parent_span_id() const noexcept {
    return parent_span_id_;
  }
  [[nodiscard]] bool is_active() const noexcept { return active_; }
  [[nodiscard]] bool active() const noexcept { return active_; }

  void SetArgs(std::uint64_t arg0, std::uint64_t arg1) noexcept {
    arg0_ = arg0;
    arg1_ = arg1;
  }

  void Finish() noexcept {
    if (!active_) {
      return;
    }

    active_ = false;
    EmitPhase(kEnd);
  }

 private:
  ScopedSpan(TraceId trace_id,
             SpanId parent_span_id,
             std::uint16_t event_id,
             std::uint8_t module_id,
             std::uint64_t arg0,
             std::uint64_t arg1,
             FlightRecorder* recorder) noexcept
      : trace_id_(trace_id),
        parent_span_id_(parent_span_id),
        event_id_(event_id),
        module_id_(module_id),
        arg0_(arg0),
        arg1_(arg1),
        recorder_(recorder) {
    if (!detail::IsAnyRecorderRunning()) {
      return;
    }
    if (recorder_ == nullptr) {
      recorder_ = &FlightRecorder::Instance();
    }
    if (!recorder_->IsRunning() || SampleRate() == 0) {
      return;
    }
    if (trace_id_ == 0) {
      trace_id_ = TraceIdGenerator::NextTraceId();
    }
    if (!ShouldSample(trace_id_)) {
      return;
    }

    span_id_ = TraceIdGenerator::NextSpanId();
    active_ = true;
    EmitPhase(kBegin);
  }

  void EmitPhase(std::uint8_t phase) noexcept {
    TraceRecord record{};
    record.trace_id = trace_id_;
    record.span_id = span_id_;
    record.parent_span_id = parent_span_id_;
    record.arg0 = arg0_;
    record.arg1 = arg1_;
    record.event_id = event_id_;
    record.phase = phase;
    record.module_id = module_id_;
    static_cast<void>(recorder_->Emit(record));
  }

  TraceId trace_id_ = 0;
  SpanId span_id_ = 0;
  SpanId parent_span_id_ = 0;
  std::uint16_t event_id_ = 0;
  std::uint8_t module_id_ = 0;
  std::uint64_t arg0_ = 0;
  std::uint64_t arg1_ = 0;
  FlightRecorder* recorder_ = nullptr;
  bool active_ = false;
};

#else

class ScopedSpan final {
 public:
  constexpr explicit ScopedSpan(TraceId = 0) noexcept {}
  constexpr ScopedSpan(TraceId, FlightRecorder&) noexcept {}

  constexpr ScopedSpan(TraceId,
                       SpanId,
                       std::uint16_t,
                       std::uint8_t = 0,
                       std::uint64_t = 0,
                       std::uint64_t = 0) noexcept {}

  constexpr ScopedSpan(TraceId,
                       SpanId,
                       std::uint16_t,
                       std::uint8_t,
                       std::uint64_t,
                       std::uint64_t,
                       FlightRecorder&) noexcept {}

  ~ScopedSpan() = default;

  ScopedSpan(const ScopedSpan&) = delete;
  ScopedSpan& operator=(const ScopedSpan&) = delete;
  ScopedSpan(ScopedSpan&&) noexcept = default;
  ScopedSpan& operator=(ScopedSpan&&) noexcept = default;

  [[nodiscard]] constexpr TraceId trace_id() const noexcept { return 0; }
  [[nodiscard]] constexpr SpanId span_id() const noexcept { return 0; }
  [[nodiscard]] constexpr SpanId parent_span_id() const noexcept { return 0; }
  [[nodiscard]] constexpr bool is_active() const noexcept { return false; }
  [[nodiscard]] constexpr bool active() const noexcept { return false; }
  constexpr void SetArgs(std::uint64_t, std::uint64_t) noexcept {}
  constexpr void Finish() noexcept {}
};

#endif

#if TE_TRACING_ENABLED
namespace detail {

inline void EmitInstantToRecorder(TraceId trace_id,
                                  SpanId parent_span_id,
                                  std::uint16_t event_id,
                                  std::uint8_t module_id,
                                  std::uint64_t arg0,
                                  std::uint64_t arg1,
                                  FlightRecorder& recorder) noexcept {
  if (!recorder.IsRunning() || !ShouldSample(trace_id)) {
    return;
  }

  TraceRecord record{};
  record.trace_id = trace_id;
  record.parent_span_id = parent_span_id;
  record.arg0 = arg0;
  record.arg1 = arg1;
  record.event_id = event_id;
  record.phase = kInstant;
  record.module_id = module_id;
  static_cast<void>(recorder.Emit(record));
}

}  // namespace detail

inline void EmitInstant(TraceId trace_id,
                        SpanId parent_span_id,
                        std::uint16_t event_id,
                        std::uint8_t module_id = 0,
                        std::uint64_t arg0 = 0,
                        std::uint64_t arg1 = 0) noexcept {
  if (!detail::IsAnyRecorderRunning()) {
    return;
  }
  detail::EmitInstantToRecorder(trace_id,
                                parent_span_id,
                                event_id,
                                module_id,
                                arg0,
                                arg1,
                                FlightRecorder::Instance());
}

inline void EmitInstant(TraceId trace_id,
                        SpanId parent_span_id,
                        std::uint16_t event_id,
                        std::uint8_t module_id,
                        std::uint64_t arg0,
                        std::uint64_t arg1,
                        FlightRecorder& recorder) noexcept {
  if (!detail::IsAnyRecorderRunning()) {
    return;
  }
  detail::EmitInstantToRecorder(trace_id,
                                parent_span_id,
                                event_id,
                                module_id,
                                arg0,
                                arg1,
                                recorder);
}
#else
inline void EmitInstant(TraceId = 0,
                        SpanId = 0,
                        std::uint16_t = 0,
                        std::uint8_t = 0,
                        std::uint64_t = 0,
                        std::uint64_t = 0) noexcept {}

inline void EmitInstant(TraceId,
                        SpanId,
                        std::uint16_t,
                        std::uint8_t,
                        std::uint64_t,
                        std::uint64_t,
                        FlightRecorder&) noexcept {}
#endif

}  // namespace te::tracing

#endif  // TE_TRACING_SPAN_H
