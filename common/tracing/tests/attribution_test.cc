#include "te/tracing/attribution.h"
#include "te/tracing/types.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <utility>
#include <vector>

static_assert(__cplusplus == 201703L,
              "F3.3 attribution tests must use C++17");

namespace {

using te::tracing::kBegin;
using te::tracing::kEnd;
using te::tracing::kInstant;
using te::tracing::LatencyPercentiles;
using te::tracing::ReconstructedSpan;
using te::tracing::ReconstructedTrace;
using te::tracing::SegmentAttribution;
using te::tracing::SegmentAttributionOptions;
using te::tracing::SegmentAttributionResult;
using te::tracing::SpanId;
using te::tracing::StageLatencyStats;
using te::tracing::StageTransitionStats;
using te::tracing::TraceId;
using te::tracing::TraceLatencySummary;
using te::tracing::TraceRecord;

bool Check(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "%s\n", message);
  }
  return condition;
}

TraceRecord MakeRecord(TraceId trace_id,
                       SpanId span_id,
                       SpanId parent_span_id,
                       std::uint16_t event_id,
                       std::uint8_t module_id,
                       std::uint8_t phase,
                       std::uint64_t timestamp_ns) {
  TraceRecord record{};
  record.timestamp_ns = timestamp_ns;
  record.trace_id = trace_id;
  record.span_id = span_id;
  record.parent_span_id = parent_span_id;
  record.event_id = event_id;
  record.module_id = module_id;
  record.phase = phase;
  return record;
}

void AddSpan(std::vector<TraceRecord>& records,
             TraceId trace_id,
             SpanId span_id,
             SpanId parent_span_id,
             std::uint16_t event_id,
             std::uint8_t module_id,
             std::uint64_t begin_ns,
             std::uint64_t end_ns) {
  records.push_back(MakeRecord(trace_id,
                               span_id,
                               parent_span_id,
                               event_id,
                               module_id,
                               kBegin,
                               begin_ns));
  records.push_back(MakeRecord(trace_id,
                               span_id,
                               parent_span_id,
                               event_id,
                               module_id,
                               kEnd,
                               end_ns));
}

bool SamePercentiles(const LatencyPercentiles& left,
                     const LatencyPercentiles& right) {
  return left.sample_count == right.sample_count &&
         left.p50_ns == right.p50_ns &&
         left.p99_ns == right.p99_ns &&
         left.p99_9_ns == right.p99_9_ns;
}

bool SameSpan(const ReconstructedSpan& left,
              const ReconstructedSpan& right) {
  return left.trace_id == right.trace_id &&
         left.span_id == right.span_id &&
         left.parent_span_id == right.parent_span_id &&
         left.begin_timestamp_ns == right.begin_timestamp_ns &&
         left.end_timestamp_ns == right.end_timestamp_ns &&
         left.duration_ns == right.duration_ns &&
         left.event_id == right.event_id &&
         left.module_id == right.module_id &&
         left.parent_linked == right.parent_linked &&
         left.child_span_ids == right.child_span_ids;
}

bool SameTrace(const ReconstructedTrace& left,
               const ReconstructedTrace& right) {
  if (left.trace_id != right.trace_id ||
      left.start_timestamp_ns != right.start_timestamp_ns ||
      left.end_timestamp_ns != right.end_timestamp_ns ||
      left.duration_ns != right.duration_ns ||
      left.instant_count != right.instant_count ||
      left.root_span_ids != right.root_span_ids ||
      left.spans.size() != right.spans.size()) {
    return false;
  }
  for (std::size_t index = 0; index < left.spans.size(); ++index) {
    if (!SameSpan(left.spans[index], right.spans[index])) {
      return false;
    }
  }
  return true;
}

bool SameResult(const SegmentAttributionResult& left,
                const SegmentAttributionResult& right) {
  if (left.complete_traces != right.complete_traces ||
      left.incomplete_traces != right.incomplete_traces ||
      left.instant_events != right.instant_events ||
      left.paired_spans != right.paired_spans ||
      left.complete_trace_trees.size() !=
          right.complete_trace_trees.size() ||
      left.stage_latencies.size() != right.stage_latencies.size() ||
      left.stage_transitions.size() != right.stage_transitions.size() ||
      left.top_slowest_traces.size() != right.top_slowest_traces.size()) {
    return false;
  }
  for (std::size_t index = 0;
       index < left.complete_trace_trees.size();
       ++index) {
    if (!SameTrace(left.complete_trace_trees[index],
                   right.complete_trace_trees[index])) {
      return false;
    }
  }
  for (std::size_t index = 0; index < left.stage_latencies.size(); ++index) {
    const StageLatencyStats& lhs = left.stage_latencies[index];
    const StageLatencyStats& rhs = right.stage_latencies[index];
    if (lhs.module_id != rhs.module_id || lhs.event_id != rhs.event_id ||
        !SamePercentiles(lhs.duration, rhs.duration)) {
      return false;
    }
  }
  for (std::size_t index = 0;
       index < left.stage_transitions.size();
       ++index) {
    const StageTransitionStats& lhs = left.stage_transitions[index];
    const StageTransitionStats& rhs = right.stage_transitions[index];
    if (lhs.parent_module_id != rhs.parent_module_id ||
        lhs.parent_event_id != rhs.parent_event_id ||
        lhs.child_module_id != rhs.child_module_id ||
        lhs.child_event_id != rhs.child_event_id ||
        !SamePercentiles(lhs.latency, rhs.latency)) {
      return false;
    }
  }
  for (std::size_t index = 0;
       index < left.top_slowest_traces.size();
       ++index) {
    const TraceLatencySummary& lhs = left.top_slowest_traces[index];
    const TraceLatencySummary& rhs = right.top_slowest_traces[index];
    if (lhs.trace_id != rhs.trace_id ||
        lhs.start_timestamp_ns != rhs.start_timestamp_ns ||
        lhs.duration_ns != rhs.duration_ns ||
        lhs.span_count != rhs.span_count) {
      return false;
    }
  }
  return true;
}

const ReconstructedSpan* FindSpan(const ReconstructedTrace& trace,
                                  SpanId span_id) {
  for (const ReconstructedSpan& span : trace.spans) {
    if (span.span_id == span_id) {
      return &span;
    }
  }
  return nullptr;
}

const StageLatencyStats* FindStage(const SegmentAttributionResult& result,
                                   std::uint8_t module_id,
                                   std::uint16_t event_id) {
  for (const StageLatencyStats& stage : result.stage_latencies) {
    if (stage.module_id == module_id && stage.event_id == event_id) {
      return &stage;
    }
  }
  return nullptr;
}

bool TestAcceptanceSpikesAndOrphans() {
  std::vector<TraceRecord> records;
  constexpr std::size_t kNormalTraceCount = 20;
  for (std::size_t index = 0; index < kNormalTraceCount; ++index) {
    const TraceId trace_id = 1000u + index;
    const std::uint64_t base = 10'000u + index * 10'000u;
    AddSpan(records, trace_id, 1, 0, 1, 1, base,
            base + 100'000u + index * 1'000u);
    AddSpan(records, trace_id, 2, 1, 2, 2, base + 5'000u,
            base + 50'000u);
  }

  const std::uint64_t spike_ids[] = {900, 700, 800};
  for (const TraceId spike_id : spike_ids) {
    AddSpan(records, spike_id, 1, 0, 3, 3, 5'000'000u,
            10'000'000u);
  }

  // Ten incomplete traces covering every rejected Begin/End shape.
  records.push_back(
      MakeRecord(2001, 1, 0, 999, 9, kBegin, 10'000u));  // Begin-only.
  records.push_back(
      MakeRecord(2002, 1, 0, 999, 9, kEnd, 10'000u));  // End-only.

  records.push_back(MakeRecord(2003, 1, 0, 999, 9, kBegin, 10'000u));
  records.push_back(MakeRecord(2003, 1, 0, 999, 9, kBegin, 10'001u));
  records.push_back(MakeRecord(2003, 1, 0, 999, 9, kEnd, 10'100u));

  records.push_back(MakeRecord(2004, 1, 0, 999, 9, kBegin, 10'000u));
  records.push_back(MakeRecord(2004, 1, 0, 999, 9, kEnd, 10'100u));
  records.push_back(MakeRecord(2004, 1, 0, 999, 9, kEnd, 10'101u));

  records.push_back(MakeRecord(2005, 1, 0, 999, 9, kBegin, 20'000u));
  records.push_back(MakeRecord(2005, 1, 0, 999, 9, kEnd, 19'999u));

  records.push_back(MakeRecord(2006, 1, 0, 999, 9, kBegin, 10'000u));
  records.push_back(MakeRecord(2006, 1, 0, 998, 9, kInstant, 10'000u));

  AddSpan(records, 2007, 1, 0, 1, 1, 1'000u, 2'000u);
  records.push_back(
      MakeRecord(2007, 2, 0, 999, 9, kBegin, 1'500u));

  const TraceRecord duplicate_begin =
      MakeRecord(2008, 1, 0, 999, 9, kBegin, 10'000u);
  records.push_back(duplicate_begin);
  records.push_back(duplicate_begin);

  const TraceRecord duplicate_end =
      MakeRecord(2009, 1, 0, 999, 9, kEnd, 10'000u);
  records.push_back(
      MakeRecord(2009, 1, 0, 999, 9, kBegin, 9'000u));
  records.push_back(duplicate_end);
  records.push_back(duplicate_end);

  records.push_back(MakeRecord(2010, 1, 0, 999, 9, kBegin, 10'000u));
  records.push_back(MakeRecord(2010, 2, 0, 999, 9, kBegin, 10'000u));
  records.push_back(MakeRecord(2010, 2, 0, 999, 9, kEnd, 9'999u));
  records.push_back(MakeRecord(2010, 3, 0, 999, 9, kEnd, 10'000u));

  std::reverse(records.begin(), records.end());
  SegmentAttributionOptions options;
  options.top_n = 3;
  const SegmentAttributionResult result =
      SegmentAttribution::Analyze(records, options);

  bool ok =
      Check(result.incomplete_traces == 10,
            "incomplete traces were not counted exactly once") &&
      Check(result.complete_traces == kNormalTraceCount + 3,
            "unexpected complete trace count") &&
      Check(result.paired_spans == kNormalTraceCount * 2 + 3,
            "incomplete trace spans leaked into paired span count") &&
      Check(result.top_slowest_traces.size() == 3,
            "Top-N did not return exactly three traces") &&
      Check(result.complete_trace_trees.size() ==
                kNormalTraceCount + 3,
            "incomplete traces were retained in reconstructed trees") &&
      Check(FindStage(result, 9, 999) == nullptr,
            "incomplete trace events produced stage latency samples");

  if (result.top_slowest_traces.size() == 3) {
    ok = Check(result.top_slowest_traces[0].trace_id == 700 &&
                   result.top_slowest_traces[1].trace_id == 800 &&
                   result.top_slowest_traces[2].trace_id == 900,
               "Top-3 spikes were not ordered by duration then trace_id") &&
         Check(result.top_slowest_traces[0].duration_ns == 5'000'000u &&
                   result.top_slowest_traces[1].duration_ns ==
                       5'000'000u &&
                   result.top_slowest_traces[2].duration_ns ==
                       5'000'000u,
               "synthetic spike durations were not preserved") &&
         ok;
  } else {
    ok = false;
  }
  return ok;
}

bool TestTreeReconstructionAndTransitions() {
  std::vector<TraceRecord> records;
  AddSpan(records, 42, 10, 0, 1, 1, 1'000u, 2'000u);
  AddSpan(records, 42, 20, 10, 2, 1, 1'200u, 2'200u);
  AddSpan(records, 42, 30, 20, 3, 2, 1'500u, 2'000u);
  AddSpan(records, 42, 40, 10, 4, 1, 1'400u, 2'600u);
  AddSpan(records, 42, 50, 0, 5, 1, 2'100u, 2'300u);
  std::reverse(records.begin(), records.end());

  const SegmentAttributionResult result =
      SegmentAttribution::Analyze(records);
  bool ok =
      Check(result.complete_traces == 1 && result.incomplete_traces == 0 &&
                result.paired_spans == 5,
            "complete trace tree counters were wrong") &&
      Check(result.complete_trace_trees.size() == 1,
            "reconstructed tree was not emitted");
  if (result.complete_trace_trees.size() != 1) {
    return false;
  }

  const ReconstructedTrace& trace = result.complete_trace_trees[0];
  ok = Check(trace.trace_id == 42 && trace.start_timestamp_ns == 1'000u &&
                 trace.end_timestamp_ns == 2'600u &&
                 trace.duration_ns == 1'600u && trace.spans.size() == 5,
             "trace envelope was not reconstructed correctly") &&
       Check(trace.root_span_ids == std::vector<SpanId>({10, 50}),
             "root spans were not reconstructed deterministically") &&
       Check(trace.spans.size() == 5 &&
                 trace.spans[0].span_id == 10 &&
                 trace.spans[1].span_id == 20 &&
                 trace.spans[2].span_id == 40 &&
                 trace.spans[3].span_id == 30 &&
                 trace.spans[4].span_id == 50,
             "spans were not ordered deterministically") &&
       ok;

  const ReconstructedSpan* root = FindSpan(trace, 10);
  const ReconstructedSpan* child = FindSpan(trace, 20);
  const ReconstructedSpan* grandchild = FindSpan(trace, 30);
  const ReconstructedSpan* sibling = FindSpan(trace, 40);
  const ReconstructedSpan* second_root = FindSpan(trace, 50);
  ok = Check(root != nullptr && child != nullptr &&
                 grandchild != nullptr && sibling != nullptr &&
                 second_root != nullptr,
             "reconstructed spans were missing") &&
       Check(root != nullptr && root->duration_ns == 1'000u &&
                 !root->parent_linked &&
                 root->child_span_ids ==
                     std::vector<SpanId>({20, 40}),
             "root span duration or children were wrong") &&
       Check(child != nullptr && child->parent_linked &&
                 child->child_span_ids ==
                     std::vector<SpanId>({30}),
             "child span parent link was wrong") &&
       Check(grandchild != nullptr && grandchild->parent_linked &&
                 grandchild->duration_ns == 500u,
             "grandchild span relationship or duration was wrong") &&
       Check(sibling != nullptr && sibling->parent_linked &&
                 sibling->duration_ns == 1'200u,
             "sibling span relationship or duration was wrong") &&
       Check(second_root != nullptr && !second_root->parent_linked,
             "second root span was incorrectly linked") &&
       ok;

  ok = Check(result.stage_transitions.size() == 3,
             "unexpected adjacent-stage transition count") && ok;
  if (result.stage_transitions.size() == 3) {
    ok = Check(result.stage_transitions[0].parent_event_id == 1 &&
                   result.stage_transitions[0].child_event_id == 2 &&
                   result.stage_transitions[0].latency.p50_ns == 200u &&
                   result.stage_transitions[0].latency.sample_count == 1,
               "parent stage 1 -> child stage 2 transition was wrong") &&
         Check(result.stage_transitions[1].parent_event_id == 1 &&
                   result.stage_transitions[1].child_event_id == 4 &&
                   result.stage_transitions[1].latency.p50_ns == 400u,
               "parent stage 1 -> child stage 4 transition was wrong") &&
         Check(result.stage_transitions[2].parent_event_id == 2 &&
                   result.stage_transitions[2].child_event_id == 3 &&
                   result.stage_transitions[2].latency.p50_ns == 300u,
               "parent stage 2 -> child stage 3 transition was wrong") &&
         ok;
  }
  return ok;
}

bool TestStageAndTransitionPercentiles() {
  std::vector<TraceRecord> records;
  records.reserve(4'000);
  for (std::uint64_t index = 0; index < 1'000u; ++index) {
    const TraceId trace_id = 50'000u + index;
    const SpanId root_span = 1;
    const SpanId child_span = 2;
    const std::uint64_t base = 1'000'000u + index * 10'000u;
    AddSpan(records, trace_id, root_span, 0, 10, 1, base,
            base + 1'001u + index);
    AddSpan(records, trace_id, child_span, root_span, 20, 2,
            base + index + 1u, base + index + 501u);
  }

  const SegmentAttributionResult result =
      SegmentAttribution::Analyze(records);
  const StageLatencyStats* parent_stage = FindStage(result, 1, 10);
  const StageLatencyStats* child_stage = FindStage(result, 2, 20);
  bool ok =
      Check(result.complete_traces == 1'000u &&
                result.incomplete_traces == 0 &&
                result.paired_spans == 2'000u,
            "percentile fixture counters were wrong") &&
      Check(parent_stage != nullptr && child_stage != nullptr,
            "stage latency groups were missing") &&
      Check(result.stage_transitions.size() == 1,
            "stage transition group was missing");

  if (parent_stage != nullptr) {
    ok = Check(parent_stage->duration.sample_count == 1'000u &&
                   parent_stage->duration.p50_ns == 1'500u &&
                   parent_stage->duration.p99_ns == 1'990u &&
                   parent_stage->duration.p99_9_ns == 1'999u,
               "parent stage P50/P99/P99.9 was wrong") &&
         ok;
  }
  if (child_stage != nullptr) {
    ok = Check(child_stage->duration.sample_count == 1'000u &&
                   child_stage->duration.p50_ns == 500u &&
                   child_stage->duration.p99_ns == 500u &&
                   child_stage->duration.p99_9_ns == 500u,
               "child stage P50/P99/P99.9 was wrong") &&
         ok;
  }
  if (result.stage_transitions.size() == 1) {
    const LatencyPercentiles& latency =
        result.stage_transitions[0].latency;
    ok = Check(result.stage_transitions[0].parent_module_id == 1 &&
                   result.stage_transitions[0].parent_event_id == 10 &&
                   result.stage_transitions[0].child_module_id == 2 &&
                   result.stage_transitions[0].child_event_id == 20 &&
                   latency.sample_count == 1'000u &&
                   latency.p50_ns == 500u &&
                   latency.p99_ns == 990u &&
                   latency.p99_9_ns == 999u,
               "adjacent-stage P50/P99/P99.9 was wrong") &&
         ok;
  }
  return ok;
}

bool TestEmptySingleAndInstantHandling() {
  const SegmentAttributionResult empty =
      SegmentAttribution::Analyze({});
  bool ok =
      Check(empty.complete_traces == 0 &&
                empty.incomplete_traces == 0 &&
                empty.instant_events == 0 && empty.paired_spans == 0 &&
                empty.complete_trace_trees.empty() &&
                empty.stage_latencies.empty() &&
                empty.stage_transitions.empty() &&
                empty.top_slowest_traces.empty(),
            "empty input produced non-empty attribution") &&
      Check(SamePercentiles(SegmentAttribution::CalculatePercentiles({}),
                            LatencyPercentiles{}),
            "empty percentile set was not zero") &&
      Check(SamePercentiles(
                SegmentAttribution::CalculatePercentiles({42}),
                LatencyPercentiles{1, 42, 42, 42}),
            "single-sample percentiles were wrong");

  std::vector<TraceRecord> records;
  records.push_back(
      MakeRecord(77, 0, 0, 901, 9, kInstant, 100u));
  records.push_back(
      MakeRecord(77, 0, 0, 902, 9, kInstant, 50u));
  records.push_back(MakeRecord(78, 1, 0, 10, 1, kBegin, 1'000u));
  records.push_back(MakeRecord(78, 1, 0, 10, 1, kEnd, 1'000u));
  records.push_back(
      MakeRecord(78, 1, 0, 903, 9, kInstant, 1'000u));

  const SegmentAttributionResult result =
      SegmentAttribution::Analyze(records);
  ok = Check(result.complete_traces == 2 &&
                 result.incomplete_traces == 0 &&
                 result.instant_events == 3 && result.paired_spans == 1,
             "instant events affected pairing or trace completeness") &&
       Check(result.complete_trace_trees.size() == 2,
             "instant trace trees were not emitted") &&
       Check(result.stage_latencies.size() == 1 &&
                 result.stage_latencies[0].duration.sample_count == 1 &&
                 result.stage_latencies[0].duration.p50_ns == 0 &&
                 result.stage_latencies[0].duration.p99_9_ns == 0,
             "zero-duration paired span did not produce a valid sample") &&
       Check(result.stage_transitions.empty(),
             "instant events produced stage transitions") &&
       ok;

  if (result.complete_trace_trees.size() == 2) {
    const ReconstructedTrace& instant_only =
        result.complete_trace_trees[0];
    const ReconstructedTrace& zero_duration =
        result.complete_trace_trees[1];
    ok = Check(instant_only.trace_id == 77 &&
                   instant_only.instant_count == 2 &&
                   instant_only.spans.empty() &&
                   instant_only.root_span_ids.empty() &&
                   instant_only.duration_ns == 0,
               "instant-only trace was not represented correctly") &&
         Check(zero_duration.trace_id == 78 &&
                   zero_duration.instant_count == 1 &&
                   zero_duration.spans.size() == 1 &&
                   zero_duration.duration_ns == 0,
               "instant record altered its containing trace") &&
         ok;
  }
  if (result.top_slowest_traces.size() == 2) {
    ok = Check(result.top_slowest_traces[0].trace_id == 77 &&
                   result.top_slowest_traces[1].trace_id == 78,
               "zero-duration top traces were not tie-broken by trace_id") &&
         ok;
  } else {
    ok = false;
  }
  return ok;
}

bool TestBeginEndMetadataMismatches() {
  std::vector<TraceRecord> records;
  records.reserve(6);
  records.push_back(MakeRecord(501, 1, 0, 10, 1, kBegin, 1'000u));
  records.push_back(MakeRecord(501, 1, 0, 10, 2, kEnd, 2'000u));

  records.push_back(MakeRecord(502, 1, 0, 10, 1, kBegin, 1'000u));
  records.push_back(MakeRecord(502, 1, 0, 11, 1, kEnd, 2'000u));

  records.push_back(MakeRecord(503, 1, 0, 10, 1, kBegin, 1'000u));
  records.push_back(MakeRecord(503, 1, 9, 10, 1, kEnd, 2'000u));

  const SegmentAttributionResult result =
      SegmentAttribution::Analyze(records);
  return Check(result.complete_traces == 0 &&
                   result.incomplete_traces == 3 &&
                   result.paired_spans == 0,
               "Begin/End metadata mismatch did not invalidate each trace") &&
         Check(result.complete_trace_trees.empty() &&
                   result.stage_latencies.empty() &&
                   result.stage_transitions.empty() &&
                   result.top_slowest_traces.empty(),
               "metadata-mismatched traces leaked into attribution output");
}

bool TestUnknownPhaseMarksTraceIncomplete() {
  std::vector<TraceRecord> records;
  records.push_back(MakeRecord(601, 1, 0, 10, 1, kBegin, 1'000u));
  records.push_back(MakeRecord(601, 1, 0, 10, 1, kEnd, 2'000u));
  records.push_back(MakeRecord(601, 2, 0, 11, 1, 99, 1'500u));
  records.push_back(MakeRecord(601, 3, 0, 12, 1, 99, 1'600u));

  const SegmentAttributionResult result =
      SegmentAttribution::Analyze(records);
  return Check(result.complete_traces == 0 &&
                   result.incomplete_traces == 1 &&
                   result.paired_spans == 0 &&
                   result.instant_events == 0,
               "unknown phase did not invalidate its trace exactly once") &&
         Check(result.complete_trace_trees.empty() &&
                   result.stage_latencies.empty() &&
                   result.stage_transitions.empty() &&
                   result.top_slowest_traces.empty(),
               "unknown-phase trace leaked into attribution output");
}

bool TestTopNBoundaries() {
  std::vector<TraceRecord> records;
  AddSpan(records, 701, 1, 0, 10, 1, 1'000u, 1'100u);
  AddSpan(records, 702, 1, 0, 10, 1, 1'000u, 1'300u);

  SegmentAttributionOptions zero_options;
  zero_options.top_n = 0;
  const SegmentAttributionResult zero_result =
      SegmentAttribution::Analyze(records, zero_options);

  SegmentAttributionOptions large_options;
  large_options.top_n = 10;
  const SegmentAttributionResult large_result =
      SegmentAttribution::Analyze(records, large_options);

  return Check(zero_result.complete_traces == 2 &&
                   zero_result.top_slowest_traces.empty(),
               "top_n == 0 did not suppress Top-N output") &&
         Check(large_result.top_slowest_traces.size() == 2 &&
                   large_result.top_slowest_traces[0].trace_id == 702 &&
                   large_result.top_slowest_traces[1].trace_id == 701,
               "top_n above complete_traces did not return all traces");
}

bool TestChildBeginBeforeParentSkipsTransition() {
  std::vector<TraceRecord> records;
  AddSpan(records, 801, 1, 0, 10, 1, 5'000u, 10'000u);
  AddSpan(records, 801, 2, 1, 20, 2, 4'000u, 9'000u);

  const SegmentAttributionResult result =
      SegmentAttribution::Analyze(records);
  const ReconstructedSpan* child =
      result.complete_trace_trees.size() == 1
          ? FindSpan(result.complete_trace_trees[0], 2)
          : nullptr;
  return Check(result.complete_traces == 1 &&
                   result.incomplete_traces == 0 &&
                   result.paired_spans == 2,
               "child-before-parent trace was not reconstructed") &&
         Check(child != nullptr && child->parent_linked,
               "child-before-parent span was not linked to its parent") &&
         Check(result.stage_transitions.empty(),
               "child-before-parent transition was not skipped");
}

bool TestNonRoundPercentileSizes() {
  const auto percentiles = [](std::size_t count) {
    std::vector<std::uint64_t> samples(count);
    for (std::size_t index = 0; index < count; ++index) {
      samples[index] = index + 1u;
    }
    return SegmentAttribution::CalculatePercentiles(std::move(samples));
  };

  const LatencyPercentiles p101 = percentiles(101);
  const LatencyPercentiles p999 = percentiles(999);
  const LatencyPercentiles p1001 = percentiles(1'001);
  return Check(p101.sample_count == 101 && p101.p50_ns == 51 &&
                   p101.p99_ns == 100 && p101.p99_9_ns == 101,
               "N = 101 nearest-rank percentiles were wrong") &&
         Check(p999.sample_count == 999 && p999.p50_ns == 500 &&
                   p999.p99_ns == 990 && p999.p99_9_ns == 999,
               "N = 999 nearest-rank percentiles were wrong") &&
         Check(p1001.sample_count == 1'001 && p1001.p50_ns == 501 &&
                   p1001.p99_ns == 991 && p1001.p99_9_ns == 1'000,
               "N = 1001 nearest-rank percentiles were wrong");
}

bool TestOutOfOrderDeterminism() {
  std::vector<TraceRecord> sorted_records;
  AddSpan(sorted_records, 300, 2, 0, 20, 2, 1'000u, 2'000u);
  AddSpan(sorted_records, 300, 3, 2, 30, 3, 1'100u, 2'200u);
  AddSpan(sorted_records, 200, 1, 0, 10, 1, 500u, 1'000u);
  AddSpan(sorted_records, 400, 4, 0, 40, 4, 2'000u, 3'000u);

  std::vector<TraceRecord> scrambled = {
      sorted_records[7], sorted_records[2], sorted_records[5],
      sorted_records[0], sorted_records[3], sorted_records[6],
      sorted_records[1], sorted_records[4]};

  const SegmentAttributionResult expected =
      SegmentAttribution::Analyze(sorted_records);
  const SegmentAttributionResult actual =
      SegmentAttribution::Analyze(scrambled);
  return Check(SameResult(expected, actual),
               "out-of-order input changed attribution output") &&
         Check(actual.top_slowest_traces.size() == 3 &&
                   actual.top_slowest_traces[0].trace_id == 300 &&
                   actual.top_slowest_traces[1].trace_id == 400 &&
                   actual.top_slowest_traces[2].trace_id == 200,
               "out-of-order Top-N ordering was non-deterministic");
}

bool TestUint64MaxAndTimestampBoundary() {
  std::vector<TraceRecord> records;
  constexpr TraceId kTraceId = UINT64_MAX;
  constexpr SpanId kRootSpan = UINT64_MAX;
  constexpr SpanId kChildSpan = UINT64_MAX - 1u;
  AddSpan(records, kTraceId, kRootSpan, 0, 1, 1, 0, UINT64_MAX);
  AddSpan(records, kTraceId, kChildSpan, kRootSpan, 2, 2, 1,
          UINT64_MAX);
  std::reverse(records.begin(), records.end());

  const SegmentAttributionResult result =
      SegmentAttribution::Analyze(records);
  bool ok =
      Check(result.complete_traces == 1 &&
                result.incomplete_traces == 0 &&
                result.paired_spans == 2,
            "UINT64_MAX identifiers were rejected or misgrouped") &&
      Check(result.complete_trace_trees.size() == 1,
            "UINT64_MAX trace tree was missing");
  if (result.complete_trace_trees.size() != 1) {
    return false;
  }

  const ReconstructedTrace& trace = result.complete_trace_trees[0];
  const ReconstructedSpan* root = FindSpan(trace, kRootSpan);
  const ReconstructedSpan* child = FindSpan(trace, kChildSpan);
  ok = Check(trace.trace_id == kTraceId &&
                 trace.start_timestamp_ns == 0 &&
                 trace.end_timestamp_ns == UINT64_MAX &&
                 trace.duration_ns == UINT64_MAX &&
                 trace.root_span_ids ==
                     std::vector<SpanId>({kRootSpan}),
             "UINT64_MAX timestamp envelope overflowed") &&
       Check(root != nullptr && root->duration_ns == UINT64_MAX &&
                 root->child_span_ids ==
                     std::vector<SpanId>({kChildSpan}),
             "UINT64_MAX root span was corrupted") &&
       Check(child != nullptr && child->parent_span_id == kRootSpan &&
                 child->parent_linked &&
                 child->duration_ns == UINT64_MAX - 1u,
             "UINT64_MAX child span was corrupted") &&
       Check(result.stage_transitions.size() == 1 &&
                 result.stage_transitions[0].latency.p50_ns == 1u,
             "UINT64_MAX parent-child transition was corrupted") &&
       Check(result.top_slowest_traces.size() == 1 &&
                 result.top_slowest_traces[0].trace_id == kTraceId,
             "UINT64_MAX trace_id was lost in Top-N") &&
       ok;
  return ok;
}

}  // namespace

int main() {
  bool ok = TestAcceptanceSpikesAndOrphans();
  ok = TestTreeReconstructionAndTransitions() && ok;
  ok = TestStageAndTransitionPercentiles() && ok;
  ok = TestEmptySingleAndInstantHandling() && ok;
  ok = TestBeginEndMetadataMismatches() && ok;
  ok = TestUnknownPhaseMarksTraceIncomplete() && ok;
  ok = TestTopNBoundaries() && ok;
  ok = TestChildBeginBeforeParentSkipsTransition() && ok;
  ok = TestNonRoundPercentileSizes() && ok;
  ok = TestOutOfOrderDeterminism() && ok;
  ok = TestUint64MaxAndTimestampBoundary() && ok;
  if (!ok) {
    std::fprintf(stderr, "F3.3 attribution tests failed\n");
    return 1;
  }
  return 0;
}
