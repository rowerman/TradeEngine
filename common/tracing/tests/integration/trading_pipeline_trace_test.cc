#include "mmap_ring_file.h"

#include "te/tracing/attribution.h"
#include "te/tracing/config.h"
#include "te/tracing/context.h"
#include "te/tracing/decoder.h"
#include "te/tracing/flight_recorder.h"
#include "te/tracing/id_generator.h"
#include "te/tracing/span.h"
#include "te/tracing/types.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <vector>

static_assert(__cplusplus == 201703L,
              "F4.1 integration test must compile as C++17");

namespace {

using SeqNum = std::uint64_t;

// Read-only structural mirror of trading::TraceAndOrderMeta. Keeping this
// local avoids a reverse dependency from common/tracing to trade_engine.
struct alignas(64) TraceAndOrderMeta {
  SeqNum seq_no{0};
  std::uint64_t term_epoch{0};
  std::uint64_t ts_ingress_ns{0};
  std::uint64_t ts_risk_ns{0};
  std::uint64_t ts_match_ns{0};
  std::uint64_t ts_egress_ns{0};
  std::uint16_t event_type{0};
  std::uint8_t session_phase{0};
  std::uint8_t flags{0};
  std::uint8_t reserved[12]{};
};

using TraceAndOrderMetaSeqNo =
    decltype(std::declval<TraceAndOrderMeta>().seq_no);
static_assert(std::is_same<TraceAndOrderMetaSeqNo, SeqNum>::value,
              "TraceAndOrderMeta::seq_no must remain uint64_t");
static_assert(std::is_standard_layout<TraceAndOrderMeta>::value,
              "TraceAndOrderMeta must remain standard layout");
static_assert(std::is_trivially_copyable<TraceAndOrderMeta>::value,
              "TraceAndOrderMeta must remain trivially copyable");
static_assert(sizeof(TraceAndOrderMeta) == 64,
              "TraceAndOrderMeta must remain 64 bytes");
static_assert(alignof(TraceAndOrderMeta) == 64,
              "TraceAndOrderMeta must remain 64-byte aligned");
static_assert(offsetof(TraceAndOrderMeta, seq_no) == 0,
              "TraceAndOrderMeta::seq_no must remain first");
static_assert(offsetof(TraceAndOrderMeta, event_type) == 48,
              "TraceAndOrderMeta layout drifted");
static_assert(offsetof(TraceAndOrderMeta, reserved) == 52,
              "TraceAndOrderMeta layout drifted");

#if TE_TRACING_ENABLED

using te::tracing::DecodeOptions;
using te::tracing::DecodeStats;
using te::tracing::FlightRecorder;
using te::tracing::kBegin;
using te::tracing::kEnd;
using te::tracing::kTraceContextFlagSampled;
using te::tracing::kTraceContextSerializedSize;
using te::tracing::PackTraceId;
using te::tracing::ReconstructedSpan;
using te::tracing::ReconstructedTrace;
using te::tracing::RecorderConfig;
using te::tracing::RecorderStats;
using te::tracing::ScopedSpan;
using te::tracing::SegmentAttribution;
using te::tracing::SegmentAttributionResult;
using te::tracing::SpanId;
using te::tracing::StageLatencyStats;
using te::tracing::StageTransitionStats;
using te::tracing::TraceContext;
using te::tracing::TraceDecoder;
using te::tracing::TraceId;
using te::tracing::TraceRecord;
using te::tracing::internal::MmapRingFile;

constexpr std::size_t kOrderCount = 10'000;
constexpr std::size_t kStageCount = 4;
constexpr std::size_t kRecordsPerStage = 2;
constexpr std::size_t kTotalSpans = kOrderCount * kStageCount;
constexpr std::size_t kTotalRecords = kTotalSpans * kRecordsPerStage;
constexpr std::size_t kPacingBatchOrders = 256;
constexpr std::uint64_t kTraceFileCapacity = kTotalRecords;
constexpr std::uint16_t kTraceNodeId = 0x00F4;
constexpr std::uint16_t kTraceThreadEpoch = 0x0001;
constexpr std::uint64_t kOrderTermEpoch = 1;

struct StageSpec {
  std::uint8_t module_id;
  std::uint16_t event_id;
  const char* name;
};

constexpr std::array<StageSpec, kStageCount> kStages{{
    {1, 1, "OMS"},
    {2, 2, "Risk"},
    {3, 3, "Match"},
    {4, 4, "Egress"},
}};

bool Check(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "%s\n", message);
  }
  return condition;
}

class TempPath final {
 public:
  TempPath() : path_("/tmp/te_tracing_pipeline_XXXXXX") {
    const int fd = ::mkstemp(path_.data());
    if (fd >= 0) {
      (void)::close(fd);
      (void)::unlink(path_.c_str());
    } else {
      path_.clear();
    }
  }

  ~TempPath() {
    if (!path_.empty()) {
      (void)::unlink(path_.c_str());
    }
  }

  TempPath(const TempPath&) = delete;
  TempPath& operator=(const TempPath&) = delete;

  const std::string& path() const noexcept { return path_; }

 private:
  std::string path_;
};

TraceId TraceIdForSeqNo(SeqNum seq_no) noexcept {
  return PackTraceId(kTraceNodeId,
                     kTraceThreadEpoch,
                     static_cast<std::uint32_t>(seq_no));
}

TraceAndOrderMeta MakeOrderMeta(SeqNum seq_no) {
  TraceAndOrderMeta meta{};
  meta.seq_no = seq_no;
  meta.term_epoch = kOrderTermEpoch;
  return meta;
}

bool RunStage(
    const StageSpec& stage,
    const std::array<std::uint8_t, kTraceContextSerializedSize>& incoming,
    const TraceAndOrderMeta& meta,
    FlightRecorder& recorder,
    std::array<std::uint8_t, kTraceContextSerializedSize>& outgoing) {
  TraceContext context{};
  if (!te::tracing::Deserialize(incoming, context) ||
      !te::tracing::IsTraceContextValid(context) ||
      !te::tracing::IsTraceContextSampled(context)) {
    return false;
  }

  SpanId span_id = 0;
  {
    ScopedSpan span(context.trace_id,
                    context.parent_span_id,
                    stage.event_id,
                    stage.module_id,
                    meta.seq_no,
                    meta.term_epoch,
                    recorder);
    if (!span.is_active()) {
      return false;
    }
    span_id = span.span_id();
  }

  const TraceContext next_context{
      context.trace_id, span_id, context.flags};
  return te::tracing::Serialize(next_context, outgoing);
}

bool WaitForEmitted(FlightRecorder& recorder, std::uint64_t expected) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (recorder.Stats().emitted_count < expected) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::microseconds(20));
  }
  return true;
}

struct SimulationStats {
  RecorderStats recorder{};
  std::uint64_t sink_records = 0;
  std::uint64_t write_index = 0;
  bool sink_ok = true;
};

bool SimulatePipeline(const std::string& path, SimulationStats& simulation) {
  auto writer = MmapRingFile::CreateOrOpen(path, kTraceFileCapacity);
  if (!Check(writer != nullptr,
             "F4.1 could not create the 80,000-slot trace ring file")) {
    return false;
  }

  FlightRecorder recorder;
  RecorderConfig config;
  config.reorder_window_ns = 0;
  config.idle_grace_ns = 0;
  config.poll_interval_us = 20;
  config.max_drain_per_buffer = 4096;
  config.warm_up_clock = false;

  bool sink_ok = true;
  std::uint64_t sink_records = 0;
  const bool started = recorder.Start(
      [&writer, &sink_ok, &sink_records](const TraceRecord& record) {
        if (!writer->Write(record)) {
          sink_ok = false;
          return;
        }
        ++sink_records;
      },
      config);
  if (!Check(started, "F4.1 could not start FlightRecorder")) {
    return false;
  }

  bool run_ok = true;
  for (std::size_t seq_no = 1; seq_no <= kOrderCount; ++seq_no) {
    const TraceAndOrderMeta meta =
        MakeOrderMeta(static_cast<SeqNum>(seq_no));
    const TraceContext root{
        TraceIdForSeqNo(meta.seq_no), 0, kTraceContextFlagSampled};
    std::array<std::uint8_t, kTraceContextSerializedSize> wire{};
    if (!te::tracing::Serialize(root, wire)) {
      run_ok = Check(false, "F4.1 could not serialize the root context");
      break;
    }

    for (const StageSpec& stage : kStages) {
      std::array<std::uint8_t, kTraceContextSerializedSize> next_wire{};
      if (!RunStage(stage, wire, meta, recorder, next_wire)) {
        run_ok = Check(
            false,
            "F4.1 failed to propagate TraceContext across pipeline stages");
        break;
      }
      wire = next_wire;
    }
    if (!run_ok) {
      break;
    }

    if (seq_no % kPacingBatchOrders == 0) {
      const std::uint64_t expected_emitted =
          static_cast<std::uint64_t>(seq_no * kRecordsPerStage * kStageCount);
      if (!Check(WaitForEmitted(recorder, expected_emitted),
                 "F4.1 recorder did not drain a pacing batch in time")) {
        run_ok = false;
        break;
      }
    }
  }

  const bool stopped = recorder.StopAndFlush();
  const RecorderStats final_stats = recorder.Stats();
  simulation.recorder = final_stats;
  simulation.sink_records = sink_records;
  simulation.write_index = writer->WriteIndex();
  simulation.sink_ok = sink_ok;

  bool ok = run_ok;
  ok = Check(stopped, "F4.1 could not stop and flush FlightRecorder") && ok;
  ok = Check(sink_ok &&
                 sink_records ==
                     static_cast<std::uint64_t>(kTotalRecords),
             "F4.1 trace sink rejected one or more records") &&
       ok;
  ok = Check(simulation.write_index == kTraceFileCapacity,
             "F4.1 trace file did not receive exactly 80,000 records") &&
       ok;
  ok = Check(final_stats.emitted_count == kTotalRecords &&
                 final_stats.dropped_count == 0 &&
                 final_stats.buffered_count == 0 &&
                 !final_stats.running,
             "F4.1 FlightRecorder reported drops, backlog, or incomplete "
             "emission") &&
       ok;
  return ok;
}

std::size_t StageIndex(std::uint8_t module_id,
                       std::uint16_t event_id) noexcept {
  for (std::size_t index = 0; index < kStages.size(); ++index) {
    if (kStages[index].module_id == module_id &&
        kStages[index].event_id == event_id) {
      return index;
    }
  }
  return kStages.size();
}

bool VerifyDecodedRecords(const std::vector<TraceRecord>& records) {
  using OrderCounts =
      std::array<std::array<std::size_t, kRecordsPerStage>, kStageCount>;
  std::vector<OrderCounts> counts(kOrderCount, OrderCounts{});

  bool mapping_ok = records.size() == kTotalRecords;
  for (const TraceRecord& record : records) {
    if (!mapping_ok) {
      break;
    }
    const std::size_t stage_index =
        StageIndex(record.module_id, record.event_id);
    if (record.arg0 < 1 ||
        record.arg0 > static_cast<std::uint64_t>(kOrderCount) ||
        record.arg1 != kOrderTermEpoch ||
        record.trace_id != TraceIdForSeqNo(record.arg0) ||
        (record.phase != kBegin && record.phase != kEnd) ||
        stage_index == kStages.size()) {
      mapping_ok = false;
      break;
    }
    const std::size_t phase_index = record.phase == kBegin ? 0 : 1;
    ++counts[static_cast<std::size_t>(record.arg0 - 1)]
            [stage_index][phase_index];
  }

  for (std::size_t order = 0; mapping_ok && order < kOrderCount; ++order) {
    for (std::size_t stage = 0; stage < kStageCount; ++stage) {
      for (std::size_t phase = 0; phase < kRecordsPerStage; ++phase) {
        if (counts[order][stage][phase] != 1) {
          mapping_ok = false;
          break;
        }
      }
      if (!mapping_ok) {
        break;
      }
    }
  }

  return Check(
      mapping_ok,
      "F4.1 decoded records did not preserve seq_no -> trace_id mapping "
      "or four-stage Begin/End pairing");
}

const StageLatencyStats* FindStageLatency(
    const SegmentAttributionResult& result,
    const StageSpec& stage) {
  for (const StageLatencyStats& stats : result.stage_latencies) {
    if (stats.module_id == stage.module_id &&
        stats.event_id == stage.event_id) {
      return &stats;
    }
  }
  return nullptr;
}

const StageTransitionStats* FindStageTransition(
    const SegmentAttributionResult& result,
    const StageSpec& parent,
    const StageSpec& child) {
  for (const StageTransitionStats& stats : result.stage_transitions) {
    if (stats.parent_module_id == parent.module_id &&
        stats.parent_event_id == parent.event_id &&
        stats.child_module_id == child.module_id &&
        stats.child_event_id == child.event_id) {
      return &stats;
    }
  }
  return nullptr;
}

const ReconstructedSpan* FindSpan(
    const ReconstructedTrace& trace,
    const StageSpec& stage) {
  for (const ReconstructedSpan& span : trace.spans) {
    if (span.module_id == stage.module_id &&
        span.event_id == stage.event_id) {
      return &span;
    }
  }
  return nullptr;
}

bool VerifyAttribution(const SegmentAttributionResult& result) {
  bool ok = Check(result.complete_traces == kOrderCount &&
                      result.incomplete_traces == 0 &&
                      result.paired_spans == kTotalSpans &&
                      result.instant_events == 0 &&
                      result.complete_trace_trees.size() == kOrderCount,
                  "F4.1 attribution did not reconstruct 10,000 complete "
                  "four-stage traces");

  bool stages_ok = result.stage_latencies.size() == kStageCount;
  for (const StageSpec& stage : kStages) {
    const StageLatencyStats* stats = FindStageLatency(result, stage);
    if (stats == nullptr ||
        stats->duration.sample_count != kOrderCount) {
      stages_ok = false;
    }
  }
  ok = Check(stages_ok,
             "F4.1 every stage latency stat did not contain 10,000 samples") &&
       ok;

  bool transitions_ok =
      result.stage_transitions.size() == kStageCount - 1;
  for (std::size_t index = 0;
       transitions_ok && index + 1 < kStageCount;
       ++index) {
    const StageTransitionStats* stats =
        FindStageTransition(result, kStages[index], kStages[index + 1]);
    if (stats == nullptr ||
        stats->latency.sample_count != kOrderCount) {
      transitions_ok = false;
    }
  }
  ok = Check(
           transitions_ok,
           "F4.1 all three adjacent stage transitions did not contain "
           "10,000 samples") &&
       ok;

  bool trees_ok = result.complete_trace_trees.size() == kOrderCount;
  std::vector<bool> seen_seq_nos(kOrderCount, false);
  for (std::size_t tree_index = 0;
       trees_ok && tree_index < result.complete_trace_trees.size();
       ++tree_index) {
    const ReconstructedTrace& trace =
        result.complete_trace_trees[tree_index];
    const std::uint32_t seq_no = te::tracing::ExtractLocalSeq(trace.trace_id);
    if (seq_no == 0 ||
        static_cast<std::size_t>(seq_no) > kOrderCount ||
        trace.trace_id !=
            TraceIdForSeqNo(static_cast<SeqNum>(seq_no)) ||
        seen_seq_nos[seq_no - 1] ||
        trace.spans.size() != kStageCount ||
        trace.root_span_ids.size() != 1) {
      trees_ok = false;
      break;
    }
    seen_seq_nos[seq_no - 1] = true;

    std::array<const ReconstructedSpan*, kStageCount> ordered{};
    for (std::size_t stage = 0; stage < kStageCount; ++stage) {
      ordered[stage] = FindSpan(trace, kStages[stage]);
      if (ordered[stage] == nullptr ||
          ordered[stage]->trace_id != trace.trace_id) {
        trees_ok = false;
        break;
      }
    }
    if (!trees_ok ||
        trace.root_span_ids[0] != ordered[0]->span_id ||
        ordered[0]->parent_span_id != 0 ||
        ordered[0]->parent_linked) {
      trees_ok = false;
      break;
    }

    for (std::size_t stage = 0; stage < kStageCount; ++stage) {
      const ReconstructedSpan* span = ordered[stage];
      if (stage + 1 < kStageCount) {
        const ReconstructedSpan* child = ordered[stage + 1];
        if (child->parent_span_id != span->span_id ||
            !child->parent_linked ||
            span->child_span_ids.size() != 1 ||
            span->child_span_ids[0] != child->span_id) {
          trees_ok = false;
          break;
        }
      } else if (!span->child_span_ids.empty()) {
        trees_ok = false;
        break;
      }
    }
  }
  return Check(
             trees_ok,
             "F4.1 one or more traces broke the OMS -> Risk -> Match -> "
             "Egress parent-child waterfall") &&
         ok;
}

std::size_t CountOccurrences(std::string_view text,
                             std::string_view needle) noexcept {
  if (needle.empty()) {
    return 0;
  }
  std::size_t count = 0;
  std::size_t position = 0;
  while ((position = text.find(needle, position)) !=
         std::string_view::npos) {
    ++count;
    position += needle.size();
  }
  return count;
}

bool VerifyPerfettoJson(const std::vector<TraceRecord>& records) {
  DecodeOptions options;
  options.event_name_lookup = [](std::uint16_t event_id) {
    for (const StageSpec& stage : kStages) {
      if (stage.event_id == event_id) {
        return std::string(stage.name);
      }
    }
    return std::string("Unknown");
  };
  options.module_name_lookup = [](std::uint8_t module_id) {
    switch (module_id) {
      case 1:
        return std::string("oms");
      case 2:
        return std::string("risk");
      case 3:
        return std::string("match");
      case 4:
        return std::string("egress");
      default:
        return std::string("unknown");
    }
  };

  const std::string json =
      TraceDecoder::ExportPerfettoJson(records, options);
  const std::string_view view(json);
  constexpr std::string_view kPrefix = "{\"traceEvents\":[";
  constexpr std::string_view kSuffix = "]}";
  const bool shell_valid =
      view.size() >= kPrefix.size() + kSuffix.size() &&
      view.substr(0, kPrefix.size()) == kPrefix &&
      view.substr(view.size() - kSuffix.size()) == kSuffix;
  const bool counts_valid =
      CountOccurrences(view, "\"name\":\"") == kTotalRecords &&
      CountOccurrences(view, "\"ph\":\"B\"") == kTotalSpans &&
      CountOccurrences(view, "\"ph\":\"E\"") == kTotalSpans &&
      view.find("\"name\":\"Egress\"") != std::string_view::npos;
  return Check(
      shell_valid && counts_valid,
      "F4.1 Perfetto JSON export shell or event count was invalid");
}

bool VerifyTraceFile(const std::string& path) {
  std::vector<TraceRecord> records;
  DecodeStats stats;
  std::string error;
  if (!Check(TraceDecoder::DecodeFile(path, records, {}, &stats, &error),
             "F4.1 failed to decode the trace file offline")) {
    if (!error.empty()) {
      std::fprintf(stderr, "%s\n", error.c_str());
    }
    return false;
  }

  bool ok = Check(error.empty() &&
                      stats.valid_count == kTotalRecords &&
                      stats.matched_count == kTotalRecords &&
                      stats.filtered_count == 0 &&
                      stats.total_skipped() == 0 &&
                      records.size() == kTotalRecords,
                  "F4.1 offline decode did not recover all 80,000 records "
                  "cleanly");
  if (!ok) {
    return false;
  }

  ok = VerifyDecodedRecords(records) && ok;
  const SegmentAttributionResult attribution =
      SegmentAttribution::Analyze(records);
  ok = VerifyAttribution(attribution) && ok;
  ok = VerifyPerfettoJson(records) && ok;
  return ok;
}

#endif

}  // namespace

int main() {
#if TE_TRACING_ENABLED
  TempPath path;
  if (!Check(!path.path().empty(),
             "F4.1 could not create a temporary trace path")) {
    return 1;
  }

  SimulationStats simulation;
  bool ok = SimulatePipeline(path.path(), simulation);
  if (ok) {
    ok = VerifyTraceFile(path.path());
  }
  if (!ok) {
    std::fprintf(stderr, "F4.1 trading pipeline trace test failed\n");
    return 1;
  }
  return 0;
#else
  static_assert(TE_TRACING_ENABLED == 0,
                "F4.1 disabled build must define TE_TRACING_ENABLED=0");
  return 0;
#endif
}
