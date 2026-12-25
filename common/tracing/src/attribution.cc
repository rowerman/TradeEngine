#include "te/tracing/attribution.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <utility>
#include <vector>

namespace te::tracing {
namespace {

struct SpanAggregate {
  std::size_t begin_count = 0;
  std::size_t end_count = 0;
  TraceRecord begin{};
  TraceRecord end{};
};

struct TraceAggregate {
  std::map<SpanId, SpanAggregate> spans;
  std::size_t instant_count = 0;
  bool has_unknown_phase = false;
};

struct StageKey {
  std::uint8_t module_id = 0;
  std::uint16_t event_id = 0;

  bool operator<(const StageKey& other) const noexcept {
    if (module_id != other.module_id) {
      return module_id < other.module_id;
    }
    return event_id < other.event_id;
  }
};

struct TransitionKey {
  StageKey parent;
  StageKey child;

  bool operator<(const TransitionKey& other) const noexcept {
    if (parent < other.parent) {
      return true;
    }
    if (other.parent < parent) {
      return false;
    }
    return child < other.child;
  }
};

}  // namespace

LatencyPercentiles SegmentAttribution::CalculatePercentiles(
    std::vector<std::uint64_t> samples) {
  LatencyPercentiles result;
  result.sample_count = samples.size();
  if (samples.empty()) {
    return result;
  }

  std::sort(samples.begin(), samples.end());
  const std::size_t count = samples.size();
  const std::size_t p50_rank = count / 2u + count % 2u;
  const std::size_t p99_rank = count - count / 100u;
  const std::size_t p999_rank = count - count / 1000u;
  result.p50_ns = samples[p50_rank - 1u];
  result.p99_ns = samples[p99_rank - 1u];
  result.p99_9_ns = samples[p999_rank - 1u];
  return result;
}

SegmentAttributionResult SegmentAttribution::Analyze(
    const std::vector<TraceRecord>& records,
    const SegmentAttributionOptions& options) {
  SegmentAttributionResult result;
  std::map<TraceId, TraceAggregate> traces;

  for (const TraceRecord& record : records) {
    switch (record.phase) {
      case kBegin: {
        SpanAggregate& span = traces[record.trace_id].spans[record.span_id];
        if (span.begin_count == 0) {
          span.begin = record;
        }
        ++span.begin_count;
        break;
      }
      case kEnd: {
        SpanAggregate& span = traces[record.trace_id].spans[record.span_id];
        if (span.end_count == 0) {
          span.end = record;
        }
        ++span.end_count;
        break;
      }
      case kInstant:
        ++traces[record.trace_id].instant_count;
        ++result.instant_events;
        break;
      default:
        traces[record.trace_id].has_unknown_phase = true;
        break;
    }
  }

  std::map<StageKey, std::vector<std::uint64_t>> stage_samples;
  std::map<TransitionKey, std::vector<std::uint64_t>> transition_samples;
  std::vector<TraceLatencySummary> trace_summaries;
  trace_summaries.reserve(traces.size());

  for (auto& trace_entry : traces) {
    const TraceId trace_id = trace_entry.first;
    TraceAggregate& trace = trace_entry.second;

    bool incomplete = trace.has_unknown_phase;
    for (const auto& span_entry : trace.spans) {
      const SpanAggregate& span = span_entry.second;
      if (span.begin_count != 1u || span.end_count != 1u ||
          span.begin.module_id != span.end.module_id ||
          span.begin.event_id != span.end.event_id ||
          span.begin.parent_span_id != span.end.parent_span_id ||
          span.end.timestamp_ns < span.begin.timestamp_ns) {
        incomplete = true;
        break;
      }
    }
    if (incomplete) {
      ++result.incomplete_traces;
      continue;
    }

    ReconstructedTrace reconstructed;
    reconstructed.trace_id = trace_id;
    reconstructed.instant_count = trace.instant_count;
    reconstructed.spans.reserve(trace.spans.size());

    for (const auto& span_entry : trace.spans) {
      const SpanAggregate& aggregate = span_entry.second;
      ReconstructedSpan span;
      span.trace_id = trace_id;
      span.span_id = span_entry.first;
      span.parent_span_id = aggregate.begin.parent_span_id;
      span.begin_timestamp_ns = aggregate.begin.timestamp_ns;
      span.end_timestamp_ns = aggregate.end.timestamp_ns;
      span.duration_ns =
          aggregate.end.timestamp_ns - aggregate.begin.timestamp_ns;
      span.event_id = aggregate.begin.event_id;
      span.module_id = aggregate.begin.module_id;
      reconstructed.spans.push_back(span);
    }

    std::sort(reconstructed.spans.begin(),
              reconstructed.spans.end(),
              [](const ReconstructedSpan& left,
                 const ReconstructedSpan& right) {
                if (left.begin_timestamp_ns != right.begin_timestamp_ns) {
                  return left.begin_timestamp_ns < right.begin_timestamp_ns;
                }
                return left.span_id < right.span_id;
              });

    std::map<SpanId, std::size_t> span_indices;
    for (std::size_t index = 0; index < reconstructed.spans.size(); ++index) {
      span_indices.emplace(reconstructed.spans[index].span_id, index);
    }

    for (std::size_t index = 0; index < reconstructed.spans.size(); ++index) {
      ReconstructedSpan& span = reconstructed.spans[index];
      if (span.parent_span_id != 0 &&
          span.parent_span_id != span.span_id) {
        const auto parent = span_indices.find(span.parent_span_id);
        if (parent != span_indices.end()) {
          span.parent_linked = true;
          reconstructed.spans[parent->second].child_span_ids.push_back(
              span.span_id);
        }
      }
    }

    for (ReconstructedSpan& span : reconstructed.spans) {
      std::sort(span.child_span_ids.begin(), span.child_span_ids.end());
      if (!span.parent_linked) {
        reconstructed.root_span_ids.push_back(span.span_id);
      }
      const StageKey stage{span.module_id, span.event_id};
      stage_samples[stage].push_back(span.duration_ns);
    }
    std::sort(reconstructed.root_span_ids.begin(),
              reconstructed.root_span_ids.end());

    for (std::size_t index = 0; index < reconstructed.spans.size(); ++index) {
      const ReconstructedSpan& span = reconstructed.spans[index];
      if (!span.parent_linked) {
        continue;
      }
      const ReconstructedSpan& parent =
          reconstructed.spans[span_indices.at(span.parent_span_id)];
      if (span.begin_timestamp_ns < parent.begin_timestamp_ns) {
        continue;
      }
      const TransitionKey transition{
          StageKey{parent.module_id, parent.event_id},
          StageKey{span.module_id, span.event_id}};
      transition_samples[transition].push_back(
          span.begin_timestamp_ns - parent.begin_timestamp_ns);
    }

    if (!reconstructed.spans.empty()) {
      reconstructed.start_timestamp_ns =
          reconstructed.spans.front().begin_timestamp_ns;
      reconstructed.end_timestamp_ns =
          reconstructed.spans.front().end_timestamp_ns;
      for (const ReconstructedSpan& span : reconstructed.spans) {
        reconstructed.start_timestamp_ns =
            std::min(reconstructed.start_timestamp_ns,
                     span.begin_timestamp_ns);
        reconstructed.end_timestamp_ns =
            std::max(reconstructed.end_timestamp_ns, span.end_timestamp_ns);
      }
      reconstructed.duration_ns =
          reconstructed.end_timestamp_ns -
          reconstructed.start_timestamp_ns;
    }

    result.paired_spans += reconstructed.spans.size();
    ++result.complete_traces;
    trace_summaries.push_back(TraceLatencySummary{
        trace_id,
        reconstructed.start_timestamp_ns,
        reconstructed.duration_ns,
        reconstructed.spans.size()});
    result.complete_trace_trees.push_back(std::move(reconstructed));
  }

  for (auto& entry : stage_samples) {
    result.stage_latencies.push_back(StageLatencyStats{
        entry.first.module_id,
        entry.first.event_id,
        CalculatePercentiles(std::move(entry.second))});
  }
  for (auto& entry : transition_samples) {
    result.stage_transitions.push_back(StageTransitionStats{
        entry.first.parent.module_id,
        entry.first.parent.event_id,
        entry.first.child.module_id,
        entry.first.child.event_id,
        CalculatePercentiles(std::move(entry.second))});
  }

  std::sort(trace_summaries.begin(),
            trace_summaries.end(),
            [](const TraceLatencySummary& left,
               const TraceLatencySummary& right) {
              if (left.duration_ns != right.duration_ns) {
                return left.duration_ns > right.duration_ns;
              }
              return left.trace_id < right.trace_id;
            });
  if (trace_summaries.size() > options.top_n) {
    trace_summaries.resize(options.top_n);
  }
  result.top_slowest_traces = std::move(trace_summaries);
  return result;
}

}  // namespace te::tracing
