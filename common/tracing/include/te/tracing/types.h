#ifndef TE_TRACING_TYPES_H
#define TE_TRACING_TYPES_H

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace te::tracing {

using TraceId = std::uint64_t;
using SpanId = std::uint64_t;

enum class Phase : std::uint8_t {
  kBegin = 0,
  kEnd = 1,
  kInstant = 2,
};

inline constexpr std::uint8_t kBegin =
    static_cast<std::uint8_t>(Phase::kBegin);
inline constexpr std::uint8_t kEnd = static_cast<std::uint8_t>(Phase::kEnd);
inline constexpr std::uint8_t kInstant =
    static_cast<std::uint8_t>(Phase::kInstant);

struct alignas(64) TraceRecord {
  std::uint64_t timestamp_ns;
  TraceId trace_id;
  SpanId span_id;
  SpanId parent_span_id;
  std::uint64_t arg0;
  std::uint64_t arg1;
  std::uint32_t thread_id;
  std::uint16_t event_id;
  std::uint8_t phase;
  std::uint8_t module_id;
  std::uint64_t sequence;
};

static_assert(sizeof(TraceRecord) == 64, "TraceRecord must occupy 64 bytes");
static_assert(alignof(TraceRecord) == 64,
              "TraceRecord must be 64-byte aligned");
static_assert(std::is_trivially_copyable<TraceRecord>::value,
              "TraceRecord must be trivially copyable");
static_assert(offsetof(TraceRecord, timestamp_ns) == 0,
              "TraceRecord::timestamp_ns offset changed");
static_assert(offsetof(TraceRecord, trace_id) == 8,
              "TraceRecord::trace_id offset changed");
static_assert(offsetof(TraceRecord, span_id) == 16,
              "TraceRecord::span_id offset changed");
static_assert(offsetof(TraceRecord, parent_span_id) == 24,
              "TraceRecord::parent_span_id offset changed");
static_assert(offsetof(TraceRecord, arg0) == 32,
              "TraceRecord::arg0 offset changed");
static_assert(offsetof(TraceRecord, arg1) == 40,
              "TraceRecord::arg1 offset changed");
static_assert(offsetof(TraceRecord, thread_id) == 48,
              "TraceRecord::thread_id offset changed");
static_assert(offsetof(TraceRecord, event_id) == 52,
              "TraceRecord::event_id offset changed");
static_assert(offsetof(TraceRecord, phase) == 54,
              "TraceRecord::phase offset changed");
static_assert(offsetof(TraceRecord, module_id) == 55,
              "TraceRecord::module_id offset changed");
static_assert(offsetof(TraceRecord, sequence) == 56,
              "TraceRecord::sequence offset changed");

struct alignas(64) RingSlot {
  std::uint64_t slot_gen;
  std::uint32_t checksum;
  std::uint32_t reserved;
  std::uint8_t pad[48];
  TraceRecord record;
};

static_assert(sizeof(RingSlot) == 128, "RingSlot must occupy 128 bytes");
static_assert(alignof(RingSlot) == 64, "RingSlot must be 64-byte aligned");
static_assert(std::is_trivially_copyable<RingSlot>::value,
              "RingSlot must be trivially copyable");
static_assert(offsetof(RingSlot, slot_gen) == 0,
              "RingSlot::slot_gen offset changed");
static_assert(offsetof(RingSlot, checksum) == 8,
              "RingSlot::checksum offset changed");
static_assert(offsetof(RingSlot, reserved) == 12,
              "RingSlot::reserved offset changed");
static_assert(offsetof(RingSlot, pad) == 16,
              "RingSlot::pad offset changed");
static_assert(offsetof(RingSlot, record) == 64,
              "RingSlot::record offset changed");

}  // namespace te::tracing

#endif  // TE_TRACING_TYPES_H
