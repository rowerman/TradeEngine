#ifndef TE_TRACING_ATTRIBUTION_H
#define TE_TRACING_ATTRIBUTION_H

#include "te/tracing/types.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace te::tracing {

struct LatencyPercentiles {
  std::size_t sample_count = 0;
  std::uint64_t p50_ns = 0;
  std::uint64_t p99_ns = 0;
  std::uint64_t p99_9_ns = 0;
};

struct ReconstructedSpan {
  TraceId trace_id = 0;
  SpanId span_id = 0;
  SpanId parent_span_id = 0;
  std::uint64_t begin_timestamp_ns = 0;
  std::uint64_t end_timestamp_ns = 0;
  std::uint64_t duration_ns = 0;
  std::uint16_t event_id = 0;
  std::uint8_t module_id = 0;
  bool parent_linked = false;
  std::vector<SpanId> child_span_ids;
};

struct ReconstructedTrace {
  TraceId trace_id = 0;
  std::uint64_t start_timestamp_ns = 0;
  std::uint64_t end_timestamp_ns = 0;
  std::uint64_t duration_ns = 0;
  std::size_t instant_count = 0;
  std::vector<ReconstructedSpan> spans;
  std::vector<SpanId> root_span_ids;
};

struct StageLatencyStats {
  std::uint8_t module_id = 0;
  std::uint16_t event_id = 0;
  LatencyPercentiles duration;  // Paired-span end - begin.
};

struct StageTransitionStats {
  std::uint8_t parent_module_id = 0;
  std::uint16_t parent_event_id = 0;
  std::uint8_t child_module_id = 0;
  std::uint16_t child_event_id = 0;
  LatencyPercentiles latency;  // Child begin - parent begin, when nonnegative.
};

struct TraceLatencySummary {
  TraceId trace_id = 0;
  std::uint64_t start_timestamp_ns = 0;
  std::uint64_t duration_ns = 0;  // latest paired End - earliest Begin.
  std::size_t span_count = 0;
};

struct SegmentAttributionOptions {
  std::size_t top_n = 10;
};

struct SegmentAttributionResult {
  std::size_t complete_traces = 0;
  std::size_t incomplete_traces = 0;
  // Counts every kInstant record, including those from incomplete traces.
  std::size_t instant_events = 0;
  std::size_t paired_spans = 0;
  std::vector<ReconstructedTrace> complete_trace_trees;
  std::vector<StageLatencyStats> stage_latencies;
  std::vector<StageTransitionStats> stage_transitions;
  std::vector<TraceLatencySummary> top_slowest_traces;
};

class SegmentAttribution final {
 public:
  SegmentAttribution() = delete;

  // A trace is complete only when every Begin/End span is uniquely paired with
  // matching metadata and end >= begin. Incomplete traces are excluded from
  // trees and statistics. Instant events and instant-only traces are valid but
  // add no duration samples.
  [[nodiscard]] static SegmentAttributionResult Analyze(
      const std::vector<TraceRecord>& records,
      const SegmentAttributionOptions& options = {});

  // Nearest-rank percentiles: sorted sample at ceil(q * N). Empty sets use 0.
  [[nodiscard]] static LatencyPercentiles CalculatePercentiles(
      std::vector<std::uint64_t> samples);
};

}  // namespace te::tracing

#endif  // TE_TRACING_ATTRIBUTION_H
