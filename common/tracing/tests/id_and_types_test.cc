#include "te/tracing/id_generator.h"
#include "te/tracing/types.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <vector>

static_assert(__cplusplus == 201703L, "F0.2 tests must use C++17");
static_assert(std::is_same<te::tracing::TraceId, std::uint64_t>::value,
              "TraceId type contract changed");
static_assert(std::is_same<te::tracing::SpanId, std::uint64_t>::value,
              "SpanId type contract changed");
static_assert(sizeof(te::tracing::TraceRecord) == 64,
              "TraceRecord size contract changed");
static_assert(alignof(te::tracing::TraceRecord) == 64,
              "TraceRecord alignment contract changed");
static_assert(std::is_trivially_copyable<te::tracing::TraceRecord>::value,
              "TraceRecord copyability contract changed");
static_assert(std::is_standard_layout<te::tracing::TraceRecord>::value,
              "TraceRecord layout contract changed");
static_assert(sizeof(te::tracing::RingSlot) == 128,
              "RingSlot size contract changed");
static_assert(alignof(te::tracing::RingSlot) == 64,
              "RingSlot alignment contract changed");
static_assert(std::is_trivially_copyable<te::tracing::RingSlot>::value,
              "RingSlot copyability contract changed");
static_assert(std::is_standard_layout<te::tracing::RingSlot>::value,
              "RingSlot layout contract changed");

namespace te::tracing::test {

std::uint16_t TuHelperNodeId() noexcept;
TraceId TuHelperNextTraceId() noexcept;
SpanId TuHelperNextSpanId() noexcept;

}  // namespace te::tracing::test

namespace {

using te::tracing::ExtractLocalSeq;
using te::tracing::ExtractNodeId;
using te::tracing::ExtractThreadEpoch;
using te::tracing::SpanId;
using te::tracing::NodeId;
using te::tracing::RingSlot;
using te::tracing::TraceId;
using te::tracing::TraceIdGenerator;
using te::tracing::TraceRecord;
using te::tracing::test::TuHelperNextSpanId;
using te::tracing::test::TuHelperNextTraceId;
using te::tracing::test::TuHelperNodeId;

bool Check(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "%s\n", message);
  }
  return condition;
}

bool TestTypes() {
  const TraceRecord record{};
  bool ok = Check(record.timestamp_ns == 0 && record.trace_id == 0 &&
                      record.span_id == 0 && record.parent_span_id == 0 &&
                      record.arg0 == 0 && record.arg1 == 0 &&
                      record.thread_id == 0 && record.event_id == 0 &&
                      record.phase == 0 && record.module_id == 0 &&
                      record.sequence == 0,
                  "TraceRecord zero initialization failed");

  TraceRecord populated{};
  populated.timestamp_ns = UINT64_C(0x0102030405060708);
  populated.trace_id = UINT64_C(0x1112131415161718);
  populated.span_id = UINT64_C(0x2122232425262728);
  populated.parent_span_id = UINT64_C(0x3132333435363738);
  populated.arg0 = UINT64_C(0x4142434445464748);
  populated.arg1 = UINT64_C(0x5152535455565758);
  populated.thread_id = 0x61626364u;
  populated.event_id = 0x7172u;
  populated.phase = te::tracing::kInstant;
  populated.module_id = 0x81u;
  populated.sequence = UINT64_C(0x9192939495969798);
  const TraceRecord record_copy = populated;
  ok = Check(std::memcmp(&populated, &record_copy, sizeof(TraceRecord)) == 0,
             "TraceRecord copy changed its representation") &&
       ok;

  const RingSlot slot{};
  bool pad_zero = true;
  for (const std::uint8_t byte : slot.pad) {
    pad_zero = pad_zero && byte == 0;
  }
  ok = Check(slot.slot_gen == 0 && slot.checksum == 0 &&
                 slot.reserved == 0 && pad_zero &&
                 std::memcmp(&slot.record, &record, sizeof(TraceRecord)) == 0,
             "RingSlot zero initialization failed") &&
       ok;

  RingSlot populated_slot{};
  populated_slot.slot_gen = UINT64_C(0xA1A2A3A4A5A6A7A8);
  populated_slot.checksum = 0xB1B2B3B4u;
  populated_slot.reserved = 0xC1C2C3C4u;
  populated_slot.pad[0] = 0xD1u;
  populated_slot.pad[47] = 0xE1u;
  populated_slot.record = populated;
  const RingSlot slot_copy = populated_slot;
  ok = Check(std::memcmp(&populated_slot, &slot_copy, sizeof(RingSlot)) == 0,
             "RingSlot copy changed its representation") &&
       ok;

  return ok && Check(te::tracing::kBegin == 0 && te::tracing::kEnd == 1 &&
                         te::tracing::kInstant == 2,
                     "Phase constants changed");
}

bool TestBitLayout() {
  constexpr std::uint16_t node_id = 0x1234u;
  constexpr std::uint16_t thread_epoch = 0x5678u;
  constexpr std::uint32_t local_seq = 0x9ABCDEF0u;
  constexpr auto id = te::tracing::PackTraceId(node_id, thread_epoch, local_seq);

  static_assert(id == UINT64_C(0x123456789ABCDEF0));
  return Check(ExtractNodeId(id) == node_id &&
                   ExtractThreadEpoch(id) == thread_epoch &&
                   ExtractLocalSeq(id) == local_seq,
               "ID bit allocation accessors do not match the layout");
}

bool TestNodeIsolation() {
  constexpr std::uint16_t first_node = 0x1248u;
  constexpr std::uint16_t second_node = 0xA5C3u;
  const auto first =
      TraceIdGenerator::NextTraceIdForNode(first_node);
  const auto second =
      TraceIdGenerator::NextTraceIdForNode(second_node);
  const auto another_first =
      TraceIdGenerator::NextTraceIdForNode(first_node);

  return Check(first != 0 && second != 0 && another_first != 0 &&
                   first != second && first != another_first &&
                   second != another_first &&
                   ExtractNodeId(first) == first_node &&
                   ExtractNodeId(second) == second_node &&
                   ExtractNodeId(another_first) == first_node,
               "Explicit node IDs did not isolate generated IDs");
}

bool TestDefaultNodeAndStreamIndependence() {
  const auto default_node = NodeId();
  bool ok = Check(
      default_node ==
          static_cast<std::uint16_t>(
              static_cast<std::uint32_t>(::getpid()) & 0xFFFFu),
      "Default node ID did not use the low 16 bits of the process ID");

  const std::uint16_t original_node = default_node;
  te::tracing::InitNodeId(0x2468u);
  const auto node_id = TraceIdGenerator::NextTraceId();
  ok =
      Check(ExtractNodeId(node_id) == 0x2468u,
            "InitNodeId did not configure the default node ID");

  te::tracing::InitNodeId(0);
  const auto zero_node_id = TraceIdGenerator::NextTraceId();
  ok = Check(zero_node_id != 0 && ExtractNodeId(zero_node_id) == 0 &&
                 ExtractLocalSeq(zero_node_id) != 0,
             "Node zero did not produce a non-zero ID") &&
       ok;
  te::tracing::InitNodeId(original_node);

  te::tracing::InitNodeId(0x1357u);
  bool thread_ok = true;
  std::thread worker([&thread_ok] {
    const auto trace_first = TraceIdGenerator::NextTraceId();
    const auto trace_second = TraceIdGenerator::NextTraceId();
    const auto span_first = TraceIdGenerator::NextSpanId();
    const auto span_second = TraceIdGenerator::NextSpanId();

    thread_ok =
        trace_first != 0 && trace_second != 0 && span_first != 0 &&
        span_second != 0 &&
        ExtractNodeId(trace_first) == 0x1357u &&
        ExtractNodeId(span_first) == 0x1357u &&
        ExtractLocalSeq(trace_first) == 1 &&
        ExtractLocalSeq(trace_second) == 2 &&
        ExtractLocalSeq(span_first) == 1 &&
        ExtractLocalSeq(span_second) == 2 &&
        ExtractThreadEpoch(trace_first) ==
            ExtractThreadEpoch(trace_second) &&
        ExtractThreadEpoch(span_first) == ExtractThreadEpoch(span_second);
  });
  worker.join();
  te::tracing::InitNodeId(original_node);
  ok = Check(thread_ok,
             "TraceId and SpanId streams interfered or did not start at one");
  return ok;
}

bool TestSharedStateAcrossTranslationUnits() {
  const std::uint16_t original_node = NodeId();
  constexpr std::uint16_t kNodeId = 0x3456u;
  te::tracing::InitNodeId(kNodeId);

  bool ok = Check(NodeId() == kNodeId && TuHelperNodeId() == kNodeId,
                  "Translation units observed different InitNodeId values");
  bool worker_ok = true;
  std::thread worker([&worker_ok] {
    const auto trace_first = TraceIdGenerator::NextTraceId();
    const auto trace_second = TuHelperNextTraceId();
    const auto span_first = TuHelperNextSpanId();
    const auto span_second = TraceIdGenerator::NextSpanId();

    worker_ok =
        trace_first != 0 && trace_second != 0 && span_first != 0 &&
        span_second != 0 &&
        ExtractNodeId(trace_first) == kNodeId &&
        ExtractNodeId(trace_second) == kNodeId &&
        ExtractNodeId(span_first) == kNodeId &&
        ExtractNodeId(span_second) == kNodeId &&
        ExtractLocalSeq(trace_first) == 1 &&
        ExtractLocalSeq(trace_second) == 2 &&
        ExtractThreadEpoch(trace_first) ==
            ExtractThreadEpoch(trace_second) &&
        ExtractLocalSeq(span_first) == 1 &&
        ExtractLocalSeq(span_second) == 2 &&
        ExtractThreadEpoch(span_first) == ExtractThreadEpoch(span_second);
  });
  worker.join();
  te::tracing::InitNodeId(original_node);
  return Check(
             worker_ok,
             "Translation units did not share thread epoch and local sequence "
             "state") &&
         ok;
}

template <typename Id>
bool HasUniqueNonZeroIds(std::vector<Id>& ids, const char* message) {
  for (const Id id : ids) {
    if (id == 0) {
      return Check(false, message);
    }
  }
  std::sort(ids.begin(), ids.end());
  for (std::size_t i = 1; i < ids.size(); ++i) {
    if (ids[i] == ids[i - 1]) {
      return Check(false, message);
    }
  }
  return true;
}

bool TestShortLivedThreads() {
  constexpr std::size_t kBatchCount = 50;
  constexpr std::size_t kThreadsPerBatch = 10;
  constexpr std::size_t kThreadCount = kBatchCount * kThreadsPerBatch;
  constexpr std::size_t kIdsPerThread = 2000;
  constexpr std::size_t kIdCount = kThreadCount * kIdsPerThread;

  std::vector<std::uint64_t> trace_ids(kIdCount);
  std::vector<std::uint64_t> span_ids(kIdCount);
  std::vector<std::uint64_t> first_trace_ids(kThreadCount);
  std::vector<std::uint64_t> first_span_ids(kThreadCount);

  for (std::size_t batch_index = 0; batch_index < kBatchCount;
       ++batch_index) {
    std::vector<std::thread> workers;
    workers.reserve(kThreadsPerBatch);
    for (std::size_t batch_thread_index = 0;
         batch_thread_index < kThreadsPerBatch; ++batch_thread_index) {
      const std::size_t thread_index =
          batch_index * kThreadsPerBatch + batch_thread_index;
      workers.emplace_back([&, thread_index] {
        const std::size_t offset = thread_index * kIdsPerThread;
        for (std::size_t id_index = 0; id_index < kIdsPerThread; ++id_index) {
          trace_ids[offset + id_index] = TraceIdGenerator::NextTraceId();
          span_ids[offset + id_index] = TraceIdGenerator::NextSpanId();
        }
        first_trace_ids[thread_index] = trace_ids[offset];
        first_span_ids[thread_index] = span_ids[offset];
      });
    }
    for (std::thread& worker : workers) {
      worker.join();
    }
  }

  bool ok = true;
  for (std::size_t i = 0; i < kThreadCount; ++i) {
    ok = Check(ExtractLocalSeq(first_trace_ids[i]) == 1 &&
                   ExtractLocalSeq(first_span_ids[i]) == 1,
               "A fresh thread did not start its local sequences at one") &&
         ok;
  }

  std::vector<std::uint16_t> trace_epochs;
  std::vector<std::uint16_t> span_epochs;
  trace_epochs.reserve(kThreadCount);
  span_epochs.reserve(kThreadCount);
  for (std::size_t i = 0; i < kThreadCount; ++i) {
    trace_epochs.push_back(ExtractThreadEpoch(first_trace_ids[i]));
    span_epochs.push_back(ExtractThreadEpoch(first_span_ids[i]));
  }
  std::sort(trace_epochs.begin(), trace_epochs.end());
  std::sort(span_epochs.begin(), span_epochs.end());
  for (std::size_t i = 1; i < kThreadCount; ++i) {
    ok = Check(trace_epochs[i] != trace_epochs[i - 1] &&
                   span_epochs[i] != span_epochs[i - 1],
               "Sequentially joined threads reused a thread epoch") &&
         ok;
  }

  ok = HasUniqueNonZeroIds(trace_ids,
                           "TraceId stress test produced zero or duplicate IDs") &&
       ok;
  ok = HasUniqueNonZeroIds(span_ids,
                           "SpanId stress test produced zero or duplicate IDs") &&
       ok;
  return ok;
}

}  // namespace

int main() {
  return TestTypes() && TestBitLayout() && TestNodeIsolation() &&
                 TestDefaultNodeAndStreamIndependence() &&
                 TestSharedStateAcrossTranslationUnits() &&
                 TestShortLivedThreads()
             ? 0
             : 1;
}
