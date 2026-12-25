#ifndef TE_TRACING_ID_GENERATOR_H
#define TE_TRACING_ID_GENERATOR_H

#include <atomic>
#include <cstdint>
#include <unistd.h>

#include "te/tracing/types.h"

namespace te::tracing {

// [node_id: 16 bits | thread_epoch: 16 bits | local_seq: 32 bits]
inline constexpr unsigned kNodeIdShift = 48;
inline constexpr unsigned kThreadEpochShift = 32;
inline constexpr unsigned kLocalSeqShift = 0;

inline constexpr std::uint64_t kNodeIdMask =
    UINT64_C(0xFFFF) << kNodeIdShift;
inline constexpr std::uint64_t kThreadEpochMask =
    UINT64_C(0xFFFF) << kThreadEpochShift;
inline constexpr std::uint64_t kLocalSeqMask =
    UINT64_C(0xFFFFFFFF) << kLocalSeqShift;

constexpr std::uint64_t PackTraceId(std::uint16_t node_id,
                                    std::uint16_t thread_epoch,
                                    std::uint32_t local_seq) noexcept {
  return (static_cast<std::uint64_t>(node_id) << kNodeIdShift) |
         (static_cast<std::uint64_t>(thread_epoch) << kThreadEpochShift) |
         (static_cast<std::uint64_t>(local_seq) << kLocalSeqShift);
}

constexpr std::uint16_t ExtractNodeId(std::uint64_t id) noexcept {
  return static_cast<std::uint16_t>((id & kNodeIdMask) >> kNodeIdShift);
}

constexpr std::uint16_t ExtractThreadEpoch(std::uint64_t id) noexcept {
  return static_cast<std::uint16_t>(
      (id & kThreadEpochMask) >> kThreadEpochShift);
}

constexpr std::uint32_t ExtractLocalSeq(std::uint64_t id) noexcept {
  return static_cast<std::uint32_t>(
      (id & kLocalSeqMask) >> kLocalSeqShift);
}

namespace detail {

static_assert(std::atomic<std::uint16_t>::is_always_lock_free,
              "NodeId storage must remain lock-free");
static_assert(std::atomic<std::uint32_t>::is_always_lock_free,
              "Thread epoch counters must remain lock-free");

struct ThreadIdState {
  std::uint16_t thread_epoch;
  std::uint32_t local_seq;
};

inline std::atomic<std::uint16_t>& NodeIdStorage() noexcept {
  static std::atomic<std::uint16_t> node_id{
      static_cast<std::uint16_t>(static_cast<std::uint32_t>(::getpid()) &
                                 0xFFFFu)};
  return node_id;
}

inline std::atomic<std::uint32_t>& TraceEpochCounter() noexcept {
  static std::atomic<std::uint32_t> counter{0};
  return counter;
}

inline std::atomic<std::uint32_t>& SpanEpochCounter() noexcept {
  static std::atomic<std::uint32_t> counter{0};
  return counter;
}

inline ThreadIdState& TraceThreadState() noexcept {
  thread_local ThreadIdState state{0, 0};
  return state;
}

inline ThreadIdState& SpanThreadState() noexcept {
  thread_local ThreadIdState state{0, 0};
  return state;
}

inline std::uint64_t NextId(ThreadIdState& state, std::uint16_t node_id,
                            std::atomic<std::uint32_t>& epoch_counter) noexcept {
  if (state.local_seq == 0) {
    state.thread_epoch = static_cast<std::uint16_t>(
        epoch_counter.fetch_add(1, std::memory_order_relaxed));
    state.local_seq = 1;
  }

  const std::uint32_t local_seq = state.local_seq;
  ++state.local_seq;
  return PackTraceId(node_id, state.thread_epoch, local_seq);
}

}  // namespace detail

// Call InitNodeId() before spawning worker threads (or establish
// happens-before). After fork(), children must call InitNodeId() explicitly to
// avoid inherited cached node_id/epoch state. Multi-process deployments with
// pid_max > 65536 should also call InitNodeId() explicitly.
inline void InitNodeId(std::uint16_t node_id) noexcept {
  detail::NodeIdStorage().store(node_id, std::memory_order_relaxed);
}

inline std::uint16_t NodeId() noexcept {
  return detail::NodeIdStorage().load(std::memory_order_relaxed);
}

// The epoch is the low 16 bits of a monotonic counter and repeats after every
// 65,536 allocations. Threads sharing a node can collide if the same reused
// epoch is paired with the same local sequence. TraceId and SpanId use separate
// counters.
class TraceIdGenerator final {
 public:
  static TraceId NextTraceId() noexcept {
    return NextTraceIdForNode(NodeId());
  }

  static SpanId NextSpanId() noexcept {
    return NextSpanIdForNode(NodeId());
  }

  static TraceId NextTraceIdForNode(std::uint16_t node_id) noexcept {
    return static_cast<TraceId>(detail::NextId(
        detail::TraceThreadState(), node_id, detail::TraceEpochCounter()));
  }

  static SpanId NextSpanIdForNode(std::uint16_t node_id) noexcept {
    return static_cast<SpanId>(detail::NextId(
        detail::SpanThreadState(), node_id, detail::SpanEpochCounter()));
  }
};

inline TraceId NextTraceId() noexcept {
  return TraceIdGenerator::NextTraceId();
}

inline SpanId NextSpanId() noexcept {
  return TraceIdGenerator::NextSpanId();
}

}  // namespace te::tracing

#endif  // TE_TRACING_ID_GENERATOR_H
