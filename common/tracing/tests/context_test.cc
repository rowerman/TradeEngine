#include "common_ds/spsc_ring_buffer.h"
#include "te/tracing/config.h"
#include "te/tracing/context.h"
#include "te/tracing/flight_recorder.h"
#include "te/tracing/span.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <type_traits>
#include <vector>

static_assert(__cplusplus == 201703L, "F3.1 tests must use C++17");
static_assert(sizeof(te::tracing::TraceContext) == 24,
              "TraceContext size contract changed");
static_assert(alignof(te::tracing::TraceContext) == 8,
              "TraceContext alignment contract changed");
static_assert(std::is_trivially_copyable<te::tracing::TraceContext>::value,
              "TraceContext copyability contract changed");
static_assert(offsetof(te::tracing::TraceContext, trace_id) == 0,
              "TraceContext::trace_id offset changed");
static_assert(offsetof(te::tracing::TraceContext, parent_span_id) == 8,
              "TraceContext::parent_span_id offset changed");
static_assert(offsetof(te::tracing::TraceContext, flags) == 16,
              "TraceContext::flags offset changed");

namespace {

using te::tracing::Deserialize;
using te::tracing::IsTraceContextEmpty;
using te::tracing::IsTraceContextSampled;
using te::tracing::IsTraceContextValid;
using te::tracing::kTraceContextFlagNone;
using te::tracing::kTraceContextFlagSampled;
using te::tracing::kTraceContextSerializedSize;
using te::tracing::Serialize;
using te::tracing::TraceContext;

bool Check(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "%s\n", message);
  }
  return condition;
}

#if TE_TRACING_ENABLED
using te::tracing::FlightRecorder;
using te::tracing::RecorderConfig;
using te::tracing::ScopedSpan;
using te::tracing::SetSampleRate;
using te::tracing::SpanId;
using te::tracing::TraceId;
using te::tracing::TraceRecord;

class SampleRateGuard final {
 public:
  SampleRateGuard() : previous_(te::tracing::SampleRate()) {}
  ~SampleRateGuard() { SetSampleRate(previous_); }

 private:
  std::uint32_t previous_;
};

RecorderConfig TestConfig() {
  RecorderConfig config;
  config.reorder_window_ns = 1'000'000;
  config.idle_grace_ns = 0;
  config.poll_interval_us = 25;
  config.max_drain_per_buffer = 64;
  config.warm_up_clock = false;
  return config;
}
#endif

bool TestLayoutAndHelpers() {
  const TraceContext empty{};
  bool ok =
      Check(empty.trace_id == 0 && empty.parent_span_id == 0 &&
                empty.flags == 0 && IsTraceContextEmpty(empty) &&
                !IsTraceContextValid(empty) &&
                !IsTraceContextSampled(empty),
            "zero-initialized TraceContext did not behave as empty");

  const TraceContext root{
      UINT64_C(0x0102030405060708), 0, kTraceContextFlagNone};
  ok = Check(!IsTraceContextEmpty(root) && IsTraceContextValid(root) &&
                 !IsTraceContextSampled(root),
             "root TraceContext validity or flags were wrong") &&
       ok;

  const TraceContext sampled{
      UINT64_MAX, UINT64_C(0x8000000000000000),
      kTraceContextFlagSampled};
  ok = Check(!IsTraceContextEmpty(sampled) &&
                 IsTraceContextValid(sampled) &&
                 IsTraceContextSampled(sampled),
             "sampled TraceContext helpers were wrong") &&
       ok;

  const TraceContext missing_trace{
      0, UINT64_C(0x1122334455667788), kTraceContextFlagSampled};
  ok = Check(!IsTraceContextValid(missing_trace) &&
                 !IsTraceContextEmpty(missing_trace),
             "zero trace_id was not rejected as invalid") &&
       ok;
  return ok;
}

bool TestExplicitLittleEndianByteOrder() {
  const TraceContext context{
      UINT64_C(0x0102030405060708),
      UINT64_C(0xA1A2A3A4A5A6A7A8),
      UINT64_C(0x1122334455667788)};
  const std::array<std::uint8_t, kTraceContextSerializedSize> expected{{
      0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01,
      0xA8, 0xA7, 0xA6, 0xA5, 0xA4, 0xA3, 0xA2, 0xA1,
      0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11,
  }};

  std::array<std::uint8_t, kTraceContextSerializedSize> array_bytes{};
  std::uint8_t c_bytes[kTraceContextSerializedSize]{};
  TraceContext array_decoded{};
  TraceContext c_decoded{};
  const bool array_serialized = Serialize(context, array_bytes);
  const bool c_serialized = Serialize(context, c_bytes);
  bool c_bytes_match = true;
  for (std::size_t index = 0; index < kTraceContextSerializedSize; ++index) {
    c_bytes_match = c_bytes_match && c_bytes[index] == expected[index];
  }

  bool ok =
      Check(array_serialized, "std::array serialization failed") &&
      Check(array_bytes == expected,
            "std::array serialization did not use little-endian order") &&
      Check(c_serialized, "C-array serialization failed") &&
      Check(c_bytes_match,
            "C-array and std::array serialization differed") &&
      Check(Deserialize(array_bytes, array_decoded),
            "std::array deserialization failed") &&
      Check(array_decoded.trace_id == context.trace_id &&
                array_decoded.parent_span_id == context.parent_span_id &&
                array_decoded.flags == context.flags,
            "std::array round-trip changed TraceContext fields") &&
      Check(Deserialize(c_bytes, c_decoded), "C-array deserialization failed") &&
      Check(c_decoded.trace_id == context.trace_id &&
                c_decoded.parent_span_id == context.parent_span_id &&
                c_decoded.flags == context.flags,
            "C-array round-trip changed TraceContext fields");
  return ok;
}

bool TestPointerLengthSafety() {
  const TraceContext source{
      UINT64_MAX - 2, UINT64_MAX - 3,
      kTraceContextFlagSampled | (std::uint64_t{1} << 63)};
  std::array<std::uint8_t, kTraceContextSerializedSize + 4> storage{};
  storage.fill(0xA5u);

  const auto all_untouched = [&storage] {
    for (const std::uint8_t byte : storage) {
      if (byte != 0xA5u) {
        return false;
      }
    }
    return true;
  };

  bool ok =
      Check(!Serialize(source, nullptr, kTraceContextSerializedSize),
            "Serialize accepted a null buffer") &&
      Check(all_untouched(), "null-buffer Serialize modified storage") &&
      Check(!Serialize(source, storage.data(),
                       kTraceContextSerializedSize - 1),
            "Serialize accepted a short buffer") &&
      Check(all_untouched(), "short-buffer Serialize modified storage") &&
      Check(Serialize(source, storage.data(), storage.size()),
            "Serialize rejected an oversized pointer-length buffer") &&
      Check(storage[24] == 0xA5u && storage[25] == 0xA5u &&
                storage[26] == 0xA5u && storage[27] == 0xA5u,
            "Serialize modified bytes beyond TraceContext");

  const TraceContext sentinel{
      UINT64_C(0xD1D2D3D4D5D6D7D8),
      UINT64_C(0xE1E2E3E4E5E6E7E8),
      UINT64_C(0xF1F2F3F4F5F6F7F8)};
  TraceContext decoded = sentinel;
  ok = Check(!Deserialize(nullptr, kTraceContextSerializedSize, decoded),
             "Deserialize accepted a null buffer") &&
       Check(decoded.trace_id == sentinel.trace_id &&
                 decoded.parent_span_id == sentinel.parent_span_id &&
                 decoded.flags == sentinel.flags,
             "null-buffer Deserialize modified its output") &&
       Check(!Deserialize(storage.data(), kTraceContextSerializedSize - 1,
                          decoded),
             "Deserialize accepted a short buffer") &&
       Check(decoded.trace_id == sentinel.trace_id &&
                 decoded.parent_span_id == sentinel.parent_span_id &&
                 decoded.flags == sentinel.flags,
             "short-buffer Deserialize modified its output") &&
       Check(Deserialize(storage.data(), storage.size(), decoded),
             "Deserialize rejected an oversized pointer-length buffer") &&
       Check(decoded.trace_id == source.trace_id &&
                 decoded.parent_span_id == source.parent_span_id &&
                 decoded.flags == source.flags,
             "pointer-length round-trip changed TraceContext fields") &&
       ok;
  return ok;
}

bool TestQueueAndByteStreamRoundTrip() {
  const TraceContext first{
      UINT64_MAX, UINT64_MAX - 1,
      kTraceContextFlagSampled | (std::uint64_t{1} << 63)};
  const TraceContext second{
      UINT64_C(0x8877665544332211), 0, kTraceContextFlagNone};

  common_ds::SpscRingBuffer<TraceContext, 4> queue;
  bool pushed = false;
  std::thread producer([&] { pushed = queue.TryPush(first); });
  producer.join();

  TraceContext queued{};
  const bool popped = queue.TryPop(queued);
  bool ok =
      Check(pushed && popped, "TraceContext queue round-trip failed") &&
      Check(queued.trace_id == first.trace_id &&
                queued.parent_span_id == first.parent_span_id &&
                queued.flags == first.flags,
            "queue round-trip changed TraceContext fields");

  std::vector<std::uint8_t> stream(kTraceContextSerializedSize * 2, 0xC3u);
  TraceContext first_decoded{};
  TraceContext second_decoded{};
  ok =
      Check(Serialize(queued, stream.data(), stream.size()),
            "stream serialization failed for the first context") &&
      Check(Serialize(second, stream.data() + kTraceContextSerializedSize,
                      stream.size() - kTraceContextSerializedSize),
            "stream serialization failed for the second context") &&
      Check(Deserialize(stream.data(), stream.size(), first_decoded),
            "stream deserialization failed for the first context") &&
      Check(Deserialize(stream.data() + kTraceContextSerializedSize,
                        stream.size() - kTraceContextSerializedSize,
                        second_decoded),
            "stream deserialization failed for the second context") &&
      Check(first_decoded.trace_id == UINT64_MAX &&
                first_decoded.parent_span_id == UINT64_MAX - 1 &&
                first_decoded.flags == first.flags,
            "max-value context changed across stream round-trip") &&
      Check(second_decoded.trace_id == second.trace_id &&
                second_decoded.parent_span_id == second.parent_span_id &&
                second_decoded.flags == second.flags,
            "second context changed across stream round-trip") &&
      ok;

  std::array<std::uint8_t, kTraceContextSerializedSize> max_bytes{};
  bool all_max_bytes = Serialize(
      TraceContext{UINT64_MAX, UINT64_MAX, UINT64_MAX}, max_bytes);
  for (const std::uint8_t byte : max_bytes) {
    all_max_bytes = all_max_bytes && byte == 0xFFu;
  }
  ok = Check(all_max_bytes,
             "UINT64_MAX context was not encoded as 24 little-endian FF bytes") &&
       ok;
  return ok;
}

bool TestDecodedContextLinksChildSpan() {
#if !TE_TRACING_ENABLED
  return true;
#else
  SampleRateGuard sample_rate_guard;
  SetSampleRate(1);

  FlightRecorder recorder;
  std::vector<TraceRecord> records;
  bool ok = Check(recorder.Start(
                      [&records](const TraceRecord& record) {
                        records.push_back(record);
                      },
                      TestConfig()),
                  "could not start the TraceContext linkage recorder");

  constexpr std::uint16_t kParentEvent = 301;
  constexpr std::uint16_t kChildEvent = 302;
  SpanId parent_span_id = 0;
  SpanId child_span_id = 0;
  TraceId child_trace_id = 0;
  SpanId child_parent_span_id = 0;
  bool parent_active = false;
  bool child_active = false;

  {
    ScopedSpan parent(UINT64_MAX, 0, kParentEvent, 2, 3, 4, recorder);
    parent_span_id = parent.span_id();
    parent_active = parent.is_active();
    const TraceContext propagated{
        parent.trace_id(), parent_span_id, kTraceContextFlagSampled};

    common_ds::SpscRingBuffer<TraceContext, 4> queue;
    bool queued = false;
    std::thread producer([&] { queued = queue.TryPush(propagated); });
    producer.join();

    TraceContext received{};
    const bool dequeued = queue.TryPop(received);
    std::array<std::uint8_t, kTraceContextSerializedSize> wire{};
    TraceContext decoded{};
    ok = Check(queued && dequeued,
               "could not transfer TraceContext across the queue") &&
         Check(Serialize(received, wire) && Deserialize(wire, decoded),
               "could not round-trip TraceContext through bytes") &&
         Check(decoded.trace_id == propagated.trace_id &&
                   decoded.parent_span_id == propagated.parent_span_id &&
                   IsTraceContextSampled(decoded),
               "decoded TraceContext did not preserve parent linkage") &&
         ok;

    std::thread child_thread([&] {
      ScopedSpan child(decoded.trace_id, decoded.parent_span_id, kChildEvent,
                       5, 6, 7, recorder);
      child_span_id = child.span_id();
      child_trace_id = child.trace_id();
      child_parent_span_id = child.parent_span_id();
      child_active = child.is_active();
    });
    child_thread.join();
  }

  ok = Check(recorder.StopAndFlush(),
             "could not flush the TraceContext linkage recorder") &&
       ok;

  bool parent_begin_matches = false;
  bool parent_end_matches = false;
  bool child_begin_matches = false;
  bool child_end_matches = false;
  std::size_t parent_begin_count = 0;
  std::size_t parent_end_count = 0;
  std::size_t child_begin_count = 0;
  std::size_t child_end_count = 0;
  for (const TraceRecord& record : records) {
    if (record.span_id == parent_span_id) {
      if (record.phase == te::tracing::kBegin) {
        ++parent_begin_count;
        parent_begin_matches = record.trace_id == UINT64_MAX &&
                               record.event_id == kParentEvent;
      }
      if (record.phase == te::tracing::kEnd) {
        ++parent_end_count;
        parent_end_matches = record.trace_id == UINT64_MAX &&
                             record.event_id == kParentEvent;
      }
      continue;
    }
    if (record.span_id != child_span_id) {
      continue;
    }
    if (record.phase == te::tracing::kBegin) {
      ++child_begin_count;
      child_begin_matches =
          record.trace_id == UINT64_MAX &&
          record.parent_span_id == parent_span_id &&
          record.event_id == kChildEvent && record.module_id == 5 &&
          record.arg0 == 6 && record.arg1 == 7;
    }
    if (record.phase == te::tracing::kEnd) {
      ++child_end_count;
      child_end_matches =
          record.trace_id == UINT64_MAX &&
          record.parent_span_id == parent_span_id &&
          record.event_id == kChildEvent && record.module_id == 5 &&
          record.arg0 == 6 && record.arg1 == 7;
    }
  }

  ok = Check(parent_active && parent_span_id != 0, "parent span was inactive") &&
       Check(child_active && child_span_id != 0 &&
                 child_span_id != parent_span_id &&
                 child_trace_id == UINT64_MAX &&
                 child_parent_span_id == parent_span_id,
             "decoded context did not link the child span to its parent") &&
       Check(parent_begin_count == 1 && parent_end_count == 1 &&
                 parent_begin_matches && parent_end_matches,
             "parent Span records did not preserve trace and event IDs") &&
       Check(child_begin_count == 1 && child_end_count == 1 &&
                 child_begin_matches && child_end_matches,
             "child Span records did not preserve trace and parent IDs") &&
       ok;
  return ok;
#endif
}

}  // namespace

int main() {
  bool ok = TestLayoutAndHelpers();
  ok = TestExplicitLittleEndianByteOrder() && ok;
  ok = TestPointerLengthSafety() && ok;
  ok = TestQueueAndByteStreamRoundTrip() && ok;
  ok = TestDecodedContextLinksChildSpan() && ok;
  return ok ? 0 : 1;
}
