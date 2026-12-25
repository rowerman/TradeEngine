#ifndef TE_TRACING_CONTEXT_H
#define TE_TRACING_CONTEXT_H

#include "te/tracing/types.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace te::tracing {

inline constexpr std::size_t kTraceContextSize = 24;
inline constexpr std::size_t kTraceContextSerializedSize = kTraceContextSize;
inline constexpr std::uint64_t kTraceContextFlagNone = 0;
inline constexpr std::uint64_t kTraceContextFlagSampled =
    std::uint64_t{1} << 0;

struct alignas(8) TraceContext {
  TraceId trace_id;
  SpanId parent_span_id;
  std::uint64_t flags;
};

static_assert(sizeof(TraceContext) == kTraceContextSize,
              "TraceContext must occupy 24 bytes");
static_assert(alignof(TraceContext) == 8,
              "TraceContext must be 8-byte aligned");
static_assert(std::is_trivially_copyable<TraceContext>::value,
              "TraceContext must be trivially copyable");
static_assert(std::is_standard_layout<TraceContext>::value,
              "TraceContext must have standard layout");
static_assert(offsetof(TraceContext, trace_id) == 0,
              "TraceContext::trace_id offset changed");
static_assert(offsetof(TraceContext, parent_span_id) == 8,
              "TraceContext::parent_span_id offset changed");
static_assert(offsetof(TraceContext, flags) == 16,
              "TraceContext::flags offset changed");

[[nodiscard]] inline constexpr bool IsTraceContextValid(
    const TraceContext& context) noexcept {
  return context.trace_id != 0;
}

[[nodiscard]] inline constexpr bool IsTraceContextEmpty(
    const TraceContext& context) noexcept {
  return context.trace_id == 0 && context.parent_span_id == 0 &&
         context.flags == 0;
}

[[nodiscard]] inline constexpr bool IsTraceContextSampled(
    const TraceContext& context) noexcept {
  return (context.flags & kTraceContextFlagSampled) != 0;
}

// Writes the explicit 24-byte little-endian wire layout: trace_id at bytes
// 0..7, parent_span_id at bytes 8..15, and flags at bytes 16..23. Returns
// false and writes nothing when buffer is null or buffer_size is less than 24.
[[nodiscard]] inline bool Serialize(const TraceContext& context,
                                    std::uint8_t* buffer,
                                    std::size_t buffer_size) noexcept {
  if (buffer == nullptr || buffer_size < kTraceContextSerializedSize) {
    return false;
  }

  for (std::size_t byte = 0; byte < sizeof(std::uint64_t); ++byte) {
    const std::size_t shift = byte * 8;
    buffer[byte] =
        static_cast<std::uint8_t>(context.trace_id >> shift);
    buffer[8 + byte] =
        static_cast<std::uint8_t>(context.parent_span_id >> shift);
    buffer[16 + byte] =
        static_cast<std::uint8_t>(context.flags >> shift);
  }
  return true;
}

[[nodiscard]] inline bool Serialize(
    const TraceContext& context,
    std::uint8_t (&buffer)[kTraceContextSerializedSize]) noexcept {
  return Serialize(context, buffer, kTraceContextSerializedSize);
}

[[nodiscard]] inline bool Serialize(
    const TraceContext& context,
    std::array<std::uint8_t, kTraceContextSerializedSize>& buffer) noexcept {
  return Serialize(context, buffer.data(), buffer.size());
}

// Reads the explicit 24-byte little-endian wire layout: trace_id at bytes
// 0..7, parent_span_id at bytes 8..15, and flags at bytes 16..23. Returns
// false and leaves context unchanged when buffer is null or buffer_size is
// less than 24.
[[nodiscard]] inline bool Deserialize(const std::uint8_t* buffer,
                                      std::size_t buffer_size,
                                      TraceContext& context) noexcept {
  if (buffer == nullptr || buffer_size < kTraceContextSerializedSize) {
    return false;
  }

  std::uint64_t trace_id = 0;
  std::uint64_t parent_span_id = 0;
  std::uint64_t flags = 0;
  for (std::size_t byte = 0; byte < sizeof(std::uint64_t); ++byte) {
    const std::size_t shift = byte * 8;
    trace_id |= static_cast<std::uint64_t>(buffer[byte]) << shift;
    parent_span_id |=
        static_cast<std::uint64_t>(buffer[8 + byte]) << shift;
    flags |= static_cast<std::uint64_t>(buffer[16 + byte]) << shift;
  }

  context.trace_id = trace_id;
  context.parent_span_id = parent_span_id;
  context.flags = flags;
  return true;
}

[[nodiscard]] inline bool Deserialize(
    const std::uint8_t (&buffer)[kTraceContextSerializedSize],
    TraceContext& context) noexcept {
  return Deserialize(buffer, kTraceContextSerializedSize, context);
}

[[nodiscard]] inline bool Deserialize(
    const std::array<std::uint8_t, kTraceContextSerializedSize>& buffer,
    TraceContext& context) noexcept {
  return Deserialize(buffer.data(), buffer.size(), context);
}

}  // namespace te::tracing

#endif  // TE_TRACING_CONTEXT_H
