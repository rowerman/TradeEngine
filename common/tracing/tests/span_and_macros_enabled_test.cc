#include "te/tracing/config.h"
#include "te/tracing/flight_recorder.h"
#include "te/tracing/macros.h"
#include "te/tracing/span.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <utility>
#include <vector>

static_assert(__cplusplus == 201703L,
              "F2.4 enabled tests must compile as C++17");
static_assert(TE_TRACING_ENABLED == 1,
              "the enabled span test must enable tracing");

namespace {

using te::tracing::FlightRecorder;
using te::tracing::RecorderConfig;
using te::tracing::ScopedSpan;
using te::tracing::SetSampleRate;
using te::tracing::ShouldSample;
using te::tracing::SpanId;
using te::tracing::TraceId;
using te::tracing::TraceRecord;

bool Check(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "%s\n", message);
  }
  return condition;
}

RecorderConfig TestConfig() {
  RecorderConfig config;
  config.reorder_window_ns = 1'000'000;
  config.idle_grace_ns = 0;
  config.poll_interval_us = 25;
  config.max_drain_per_buffer = 64;
  config.warm_up_clock = false;
  return config;
}

class SampleRateGuard final {
 public:
  SampleRateGuard() : previous_(te::tracing::SampleRate()) {}
  ~SampleRateGuard() { SetSampleRate(previous_); }

 private:
  std::uint32_t previous_;
};

std::size_t CountPhase(const std::vector<TraceRecord>& records,
                       SpanId span_id,
                       std::uint8_t phase) {
  std::size_t count = 0;
  for (const TraceRecord& record : records) {
    if (record.span_id == span_id && record.phase == phase) {
      ++count;
    }
  }
  return count;
}

bool TestExplicitParentAcrossThreads() {
  FlightRecorder recorder;
  std::vector<TraceRecord> records;
  bool ok = Check(recorder.Start(
                      [&records](const TraceRecord& record) {
                        records.push_back(record);
                      },
                      TestConfig()),
                  "could not start the cross-thread recorder");

  TraceId trace_id = 0;
  SpanId parent_span_id = 0;
  SpanId child_span_id = 0;
  {
    ScopedSpan parent(0, recorder);
    trace_id = parent.trace_id();
    parent_span_id = parent.span_id();
    ok = Check(parent.is_active() && trace_id != 0 && parent_span_id != 0,
               "the root span did not initialize") &&
         ok;

    std::thread child_thread([&] {
      ScopedSpan child(
          trace_id, parent_span_id, 102, 7, 11, 22, recorder);
      child_span_id = child.span_id();
      ok = Check(child.is_active() && child.span_id() != 0,
                 "the child span did not initialize on another thread") &&
           Check(child.trace_id() == trace_id &&
                     child.parent_span_id() == parent_span_id,
                 "the cross-thread child lost its explicit parent") &&
           ok;
    });
    child_thread.join();
  }

  ok = Check(recorder.StopAndFlush(),
             "could not flush the cross-thread recorder") &&
       ok;

  const TraceRecord* parent_begin = nullptr;
  const TraceRecord* child_begin = nullptr;
  bool child_end_matches = false;
  for (const TraceRecord& record : records) {
    if (record.span_id == parent_span_id && record.phase == te::tracing::kBegin) {
      parent_begin = &record;
    }
    if (record.span_id == child_span_id &&
        record.phase == te::tracing::kBegin) {
      child_begin = &record;
    }
    if (record.span_id == child_span_id &&
        record.phase == te::tracing::kEnd) {
      child_end_matches =
          record.trace_id == trace_id &&
          record.parent_span_id == parent_span_id && record.event_id == 102 &&
          record.module_id == 7 && record.arg0 == 11 && record.arg1 == 22;
    }
  }

  ok = Check(parent_begin != nullptr && child_begin != nullptr &&
                 child_end_matches,
             "the cross-thread Begin/End records were incomplete") &&
       Check(parent_begin != nullptr &&
                 parent_begin->parent_span_id == 0 &&
                 parent_begin->trace_id == trace_id,
             "the root span was not recorded as a root") &&
       Check(CountPhase(records, parent_span_id, te::tracing::kBegin) == 1 &&
                 CountPhase(records, parent_span_id, te::tracing::kEnd) == 1,
             "the parent span did not emit exactly one Begin/End pair") &&
       Check(child_begin != nullptr && parent_begin != nullptr &&
                 child_begin->thread_id != parent_begin->thread_id,
             "the parent and child records did not come from different threads") &&
       ok;
  return Check(ok, "explicit-parent cross-thread test failed");
}

bool TestLifecycleAndInstant() {
  SampleRateGuard sample_guard;
  SetSampleRate(1);

  FlightRecorder recorder;
  std::vector<TraceRecord> records;
  bool ok = Check(recorder.Start(
                      [&records](const TraceRecord& record) {
                        records.push_back(record);
                      },
                      TestConfig()),
                  "could not start the lifecycle recorder");

  constexpr TraceId kTraceId = 0x123456789ABCDEF0ULL;
  SpanId moved_span_id = 0;
  SpanId finished_span_id = 0;
  {
    ScopedSpan original(kTraceId, 0, 201, 3, 4, 5, recorder);
    moved_span_id = original.span_id();
    ScopedSpan moved(std::move(original));
    ok = Check(!original.is_active() && moved.is_active() &&
                   moved.span_id() == moved_span_id,
               "moving a span did not transfer its ownership") &&
         ok;
    moved.SetArgs(6, 7);
    moved.Finish();
    moved.Finish();
    ok = Check(!moved.is_active(),
               "early Finish did not deactivate the span") &&
         ok;

    ScopedSpan finished(kTraceId, 0, 202, 8, 0, 0, recorder);
    finished_span_id = finished.span_id();
    finished.Finish();
  }

  ok = Check(te::tracing::ShouldSample(kTraceId),
             "a 100% sample rate dropped a trace") &&
       ok;
  te::tracing::EmitInstant(kTraceId, moved_span_id, 203, 9, 10, 11, recorder);
  ok = Check(recorder.StopAndFlush(),
             "could not flush the lifecycle recorder") &&
       ok;

  bool moved_end_has_updated_args = false;
  bool instant_matches = false;
  for (const TraceRecord& record : records) {
    if (record.span_id == moved_span_id &&
        record.phase == te::tracing::kEnd) {
      moved_end_has_updated_args =
          record.arg0 == 6 && record.arg1 == 7 &&
          record.event_id == 201 && record.module_id == 3;
    }
    if (record.phase == te::tracing::kInstant) {
      instant_matches =
          record.trace_id == kTraceId &&
          record.parent_span_id == moved_span_id && record.span_id == 0 &&
          record.event_id == 203 && record.module_id == 9 &&
          record.arg0 == 10 && record.arg1 == 11;
    }
  }

  ok = Check(CountPhase(records, moved_span_id, te::tracing::kBegin) == 1 &&
                 CountPhase(records, moved_span_id, te::tracing::kEnd) == 1 &&
                 CountPhase(records, finished_span_id, te::tracing::kBegin) ==
                     1 &&
                 CountPhase(records, finished_span_id, te::tracing::kEnd) == 1,
             "move, Finish, or destruction changed the Begin/End ownership") &&
       Check(moved_end_has_updated_args,
             "SetArgs did not update the matching End record") &&
       Check(instant_matches,
             "EmitInstant did not preserve its explicit metadata") &&
       ok;
  return Check(ok, "span lifecycle and instant test failed");
}

bool TestMoveAssignment() {
  SampleRateGuard sample_guard;
  SetSampleRate(1);

  FlightRecorder recorder;
  std::vector<TraceRecord> records;
  bool ok = Check(recorder.Start(
                      [&records](const TraceRecord& record) {
                        records.push_back(record);
                      },
                      TestConfig()),
                  "could not start the move-assignment recorder");

  constexpr TraceId kTraceId = 0x4444;
  SpanId overwritten_span_id = 0;
  SpanId replacement_span_id = 0;
  {
    ScopedSpan target(kTraceId, 0, 210, 1, 2, 3, recorder);
    overwritten_span_id = target.span_id();
    ScopedSpan source(kTraceId, 0, 211, 4, 5, 6, recorder);
    replacement_span_id = source.span_id();

    target = std::move(source);
    ok = Check(target.is_active() && !source.is_active() &&
                   target.span_id() == replacement_span_id,
               "move assignment did not transfer span ownership") &&
         ok;
  }

  ok = Check(recorder.StopAndFlush(),
             "could not flush the move-assignment recorder") &&
       Check(CountPhase(records, overwritten_span_id, te::tracing::kEnd) == 1,
             "move assignment did not emit exactly one End for the overwritten "
             "span") &&
       Check(CountPhase(records, replacement_span_id, te::tracing::kEnd) == 1,
             "the move-assigned span did not emit exactly one End") &&
       ok;
  return Check(ok, "move-assignment test failed");
}

bool TestStoppedRecorder() {
  SampleRateGuard sample_guard;
  SetSampleRate(1);

  FlightRecorder recorder;
  std::vector<TraceRecord> records;
  bool ok = Check(recorder.Start(
                      [&records](const TraceRecord& record) {
                        records.push_back(record);
                      },
                      TestConfig()),
                  "could not start the stopped-recorder test") &&
       Check(recorder.StopAndFlush(),
             "could not stop the stopped-recorder test");

  {
    ScopedSpan span(0, recorder);
    ok = Check(!span.is_active() && span.span_id() == 0 &&
                   span.trace_id() == 0,
               "a stopped recorder activated or assigned an ID to a span") &&
         ok;
  }
  te::tracing::EmitInstant(0x5555, 0, 212, 1, 2, 3, recorder);

  ok = Check(records.empty(),
             "the stopped recorder emitted a span or instant record") &&
       Check(recorder.Stats().emitted_count == 0,
             "the stopped recorder reported emitted records") &&
       ok;
  return Check(ok, "stopped-recorder test failed");
}

bool TestMacros() {
  SampleRateGuard sample_guard;
  SetSampleRate(1);

  FlightRecorder& instance = FlightRecorder::Instance();
  std::vector<TraceRecord> instance_records;
  bool ok = Check(instance.Start(
                      [&instance_records](const TraceRecord& record) {
                        instance_records.push_back(record);
                      },
                      TestConfig()),
                  "could not start the instance recorder");
  constexpr TraceId kTraceId = 0x2222;
  constexpr SpanId kParentId = 0x3333;

  {
    TE_TRACE_SCOPE_EX(scope_ex, kTraceId, kParentId, 300, 1, 2, 3);
    TE_TRACE_SCOPE(named_scope, kTraceId, kParentId, 301, 2);
    TE_TRACE_SPAN(kTraceId, kParentId, 302, 3);
    TE_TRACE_INSTANT(kTraceId, kParentId, 303, 4, 5, 6);
    ok = Check(scope_ex.active() && named_scope.is_active(),
               "the named enabled macros did not create spans") &&
         ok;
  }

  ok = Check(instance.StopAndFlush(),
             "could not flush the instance recorder") &&
       ok;
  ok = Check(instance_records.size() == 7,
             "the enabled scope/instant macros emitted the wrong record count") &&
       ok;

  std::size_t begin_count = 0;
  std::size_t end_count = 0;
  std::size_t instant_count = 0;
  for (const TraceRecord& record : instance_records) {
    if (record.phase == te::tracing::kBegin) {
      ++begin_count;
    } else if (record.phase == te::tracing::kEnd) {
      ++end_count;
    } else if (record.phase == te::tracing::kInstant) {
      ++instant_count;
    }
    ok = Check(record.trace_id == kTraceId &&
                   record.parent_span_id == kParentId,
               "an enabled macro lost its trace or parent metadata") &&
         ok;
  }
  ok = Check(begin_count == 3 && end_count == 3 && instant_count == 1,
             "the enabled macro record phases were incorrect") &&
       ok;

  FlightRecorder recorder;
  std::vector<TraceRecord> recorder_records;
  ok = Check(recorder.Start(
                 [&recorder_records](const TraceRecord& record) {
                   recorder_records.push_back(record);
                 },
                 TestConfig()),
             "could not start the explicit-recorder test") &&
       ok;
  {
    TE_TRACE_SPAN_WITH_RECORDER(with_recorder,
                                kTraceId,
                                kParentId,
                                304,
                                5,
                                7,
                                8,
                                recorder);
    ok = Check(with_recorder.active(),
               "the explicit-recorder macro did not create a span") &&
         ok;
  }
  ok = Check(recorder.StopAndFlush(),
             "could not flush the explicit-recorder test") &&
       ok;
  ok = Check(recorder_records.size() == 2,
             "the explicit-recorder macro emitted the wrong record count") &&
       Check(recorder_records[0].phase == te::tracing::kBegin &&
                 recorder_records[1].phase == te::tracing::kEnd &&
                 recorder_records[0].event_id == 304 &&
                 recorder_records[0].module_id == 5 &&
                 recorder_records[0].arg0 == 7 &&
                 recorder_records[0].arg1 == 8,
             "the explicit-recorder macro did not preserve its fields") &&
       ok;
  return Check(ok, "enabled macro test failed");
}

bool TestSamplingRate() {
  SampleRateGuard sample_guard;
  FlightRecorder recorder;

  SetSampleRate(0);
  std::vector<TraceRecord> disabled_records;
  bool ok = Check(recorder.Start(
                      [&disabled_records](const TraceRecord& record) {
                        disabled_records.push_back(record);
                      },
                      TestConfig()),
                  "could not start the zero-rate recorder");
  {
    ScopedSpan span(91, 0, 400, 0, 0, 0, recorder);
    ok = Check(!span.is_active() && !span.active(),
               "a zero sample rate kept a span active") &&
         ok;
  }
  te::tracing::EmitInstant(91, 0, 401, 0, 0, 0, recorder);
  ok = Check(!ShouldSample(91),
             "a zero sample rate reported a trace as sampled") &&
       Check(recorder.StopAndFlush(),
             "could not flush the zero-rate recorder") &&
       Check(disabled_records.empty(),
             "a zero sample rate emitted a record") &&
       ok;

  SetSampleRate(1);
  std::vector<TraceRecord> all_records;
  ok = Check(recorder.Start(
                 [&all_records](const TraceRecord& record) {
                   all_records.push_back(record);
                 },
                 TestConfig()),
             "could not start the all-rate recorder") &&
       ok;
  {
    ScopedSpan span(92, 0, 402, 0, 0, 0, recorder);
    ok = Check(span.is_active(), "the 100% sample rate dropped a span") && ok;
  }
  te::tracing::EmitInstant(92, 0, 403, 0, 0, 0, recorder);
  ok = Check(recorder.StopAndFlush(),
             "could not flush the all-rate recorder") &&
       Check(all_records.size() == 3,
             "the 100% sample rate did not emit Begin, End, and Instant") &&
       ok;

  constexpr std::uint32_t kRate = 7;
  constexpr std::uint64_t kCandidateCount = 8192;
  SetSampleRate(kRate);
  std::uint64_t sampled_count = 0;
  TraceId sampled_trace = 0;
  TraceId dropped_trace = 0;
  for (TraceId trace_id = 1; trace_id <= kCandidateCount; ++trace_id) {
    if (ShouldSample(trace_id)) {
      ++sampled_count;
      if (sampled_trace == 0) {
        sampled_trace = trace_id;
      }
    } else if (dropped_trace == 0) {
      dropped_trace = trace_id;
    }
  }
  ok = Check(sampled_count > 950 && sampled_count < 1450,
             "the deterministic sampler deviated too far from 1/7") &&
       Check(sampled_trace != 0 && dropped_trace != 0,
             "the sampler did not produce both decisions") &&
       ok;

  std::vector<TraceRecord> coherent_records;
  ok = Check(recorder.Start(
                 [&coherent_records](const TraceRecord& record) {
                   coherent_records.push_back(record);
                 },
                 TestConfig()),
             "could not start the coherent-sampling recorder") &&
       ok;
  {
    ScopedSpan parent(sampled_trace, 0, 404, 0, 0, 0, recorder);
    ScopedSpan child(
        sampled_trace, parent.span_id(), 405, 0, 0, 0, recorder);
    ScopedSpan dropped_parent(dropped_trace, 0, 406, 0, 0, 0, recorder);
    ScopedSpan dropped_child(
        dropped_trace, dropped_parent.span_id(), 407, 0, 0, 0, recorder);

    ok = Check(parent.active() && child.active() && !dropped_parent.active() &&
                   !dropped_child.active(),
               "parent and child spans disagreed on their trace sampling") &&
         ok;
  }
  ok = Check(recorder.StopAndFlush(),
             "could not flush the coherent-sampling recorder") &&
       Check(coherent_records.size() == 4,
             "coherent sampling emitted the wrong record count") &&
       ok;
  for (const TraceRecord& record : coherent_records) {
    ok = Check(record.trace_id == sampled_trace,
               "coherent sampling leaked a dropped trace") &&
         ok;
  }
  return Check(ok, "sampling rate test failed");
}

bool TestActiveRecorderFastPath() {
  SampleRateGuard sample_guard;
  SetSampleRate(1);

  using te::tracing::detail::GlobalActiveRecorders;
  const std::uint32_t initial_active =
      GlobalActiveRecorders().load(std::memory_order_relaxed);
  FlightRecorder first;
  FlightRecorder second;
  std::size_t first_records = 0;
  std::size_t second_records = 0;

  bool ok =
      Check(first.Start(
                [&first_records](const TraceRecord&) { ++first_records; },
                TestConfig()),
            "could not start the first active-count recorder") &&
      Check(GlobalActiveRecorders().load(std::memory_order_relaxed) ==
                initial_active + 1,
            "the first running recorder was not counted") &&
      Check(second.Start(
                [&second_records](const TraceRecord&) { ++second_records; },
                TestConfig()),
            "could not start the second active-count recorder") &&
      Check(GlobalActiveRecorders().load(std::memory_order_relaxed) ==
                initial_active + 2,
            "the second running recorder was not counted");

  {
    ScopedSpan first_span(0x7101, 0, 701, 1, 2, 3, first);
    ScopedSpan second_span(0x7102, 0, 702, 1, 2, 3, second);
    ok = Check(first_span.active() && second_span.active(),
               "an explicit custom recorder was skipped by the fast path") &&
         ok;
    te::tracing::EmitInstant(0x7103, 0, 703, 1, 2, 3, first);
    te::tracing::EmitInstant(0x7104, 0, 704, 1, 2, 3, second);
  }

  ok = Check(first.StopAndFlush(),
             "could not stop the first active-count recorder") &&
       Check(GlobalActiveRecorders().load(std::memory_order_relaxed) ==
                 initial_active + 1,
             "stopping the first recorder corrupted the active count") &&
       Check(second.StopAndFlush(),
             "could not stop the second active-count recorder") &&
       Check(GlobalActiveRecorders().load(std::memory_order_relaxed) ==
                 initial_active,
             "stopping the second recorder corrupted the active count") &&
       ok;

  {
    ScopedSpan stopped_span(0x7105, 0, 705, 0, 0, 0, first);
    ScopedSpan unrecorded_span(0x7106, 0, 706);
    te::tracing::EmitInstant(0x7107, 0, 707, 0, 0, 0, first);
    te::tracing::EmitInstant(0x7108, 0, 708, 0, 0, 0);
    ok = Check(!stopped_span.active() && !unrecorded_span.active(),
               "the stopped fast path activated a span") &&
         ok;
  }

  ok = Check(first_records == 3 && second_records == 3,
             "the active-count recorder emitted the wrong record counts") &&
       ok;
  return Check(ok, "active-recorder fast-path test failed");
}

}  // namespace

int main() {
  bool ok = TestExplicitParentAcrossThreads();
  ok = TestLifecycleAndInstant() && ok;
  ok = TestMoveAssignment() && ok;
  ok = TestStoppedRecorder() && ok;
  ok = TestMacros() && ok;
  ok = TestSamplingRate() && ok;
  ok = TestActiveRecorderFastPath() && ok;
  return ok ? 0 : 1;
}
