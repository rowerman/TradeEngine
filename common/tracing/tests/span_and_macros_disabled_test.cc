#include "te/tracing/config.h"
#include "te/tracing/flight_recorder.h"
#include "te/tracing/macros.h"
#include "te/tracing/span.h"

#include <atomic>
#include <cstdint>
#include <cstdio>

static_assert(__cplusplus == 201703L,
              "F2.4 disabled tests must compile as C++17");
static_assert(TE_TRACING_ENABLED == 0,
              "the disabled span test must disable tracing");

[[maybe_unused]] te::tracing::FlightRecorder& RecorderArgument(
    std::atomic<std::size_t>& calls);

namespace {

using te::tracing::FlightRecorder;
using te::tracing::ScopedSpan;
using te::tracing::SpanId;
using te::tracing::TraceId;

[[maybe_unused]] TraceId TraceArgument(std::atomic<std::size_t>& calls) {
  calls.fetch_add(1, std::memory_order_relaxed);
  return 101;
}

[[maybe_unused]] SpanId SpanArgument(std::atomic<std::size_t>& calls) {
  calls.fetch_add(1, std::memory_order_relaxed);
  return 102;
}

[[maybe_unused]] std::uint16_t EventArgument(
    std::atomic<std::size_t>& calls) {
  calls.fetch_add(1, std::memory_order_relaxed);
  return 103;
}

[[maybe_unused]] std::uint8_t ModuleArgument(
    std::atomic<std::size_t>& calls) {
  calls.fetch_add(1, std::memory_order_relaxed);
  return 104;
}

[[maybe_unused]] std::uint64_t Uint64Argument(
    std::atomic<std::size_t>& calls) {
  calls.fetch_add(1, std::memory_order_relaxed);
  return 105;
}

}  // namespace

int main() {
  std::atomic<std::size_t> calls{0};
  {
    TE_TRACE_SCOPE_EX(unused_scope_ex,
                      TraceArgument(calls),
                      SpanArgument(calls),
                      EventArgument(calls),
                      ModuleArgument(calls),
                      Uint64Argument(calls),
                      Uint64Argument(calls));
    TE_TRACE_SCOPE(unused_scope,
                   TraceArgument(calls),
                   SpanArgument(calls),
                   EventArgument(calls),
                   ModuleArgument(calls));
    TE_TRACE_SPAN(TraceArgument(calls),
                  SpanArgument(calls),
                  EventArgument(calls),
                  ModuleArgument(calls));
    TE_TRACE_INSTANT(TraceArgument(calls),
                     SpanArgument(calls),
                     EventArgument(calls),
                     ModuleArgument(calls),
                     Uint64Argument(calls),
                     Uint64Argument(calls));
    TE_TRACE_SPAN_WITH_RECORDER(unused_recorded_span,
                                TraceArgument(calls),
                                SpanArgument(calls),
                                EventArgument(calls),
                                ModuleArgument(calls),
                                Uint64Argument(calls),
                                Uint64Argument(calls),
                                RecorderArgument(calls));
  }

  ScopedSpan span(101, 102, 103, 104, 105, 106);
  ScopedSpan moved(static_cast<ScopedSpan&&>(span));
  moved.SetArgs(107, 108);
  moved.Finish();
  const bool stub_is_empty =
      !span.active() && !span.is_active() && !moved.active() &&
      span.trace_id() == 0 && span.span_id() == 0 &&
      span.parent_span_id() == 0;
  if (!stub_is_empty) {
    std::fprintf(stderr, "the disabled ScopedSpan stub was not inert\n");
    return 1;
  }

  if (calls.load(std::memory_order_relaxed) != 0) {
    std::fprintf(stderr, "a disabled tracing macro evaluated an argument\n");
    return 1;
  }
  return 0;
}
