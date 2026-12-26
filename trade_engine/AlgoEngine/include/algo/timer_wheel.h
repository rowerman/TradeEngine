#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#include "algo/interfaces.h"
#include "algo/types.h"

namespace algo {

using TimerId = std::uint64_t;
inline constexpr TimerId kInvalidTimerId = 0;

using TimerCallback = std::function<void(TimerId)>;

// Three-level hierarchical timer wheel over absolute monotonic milliseconds:
//   L0: 1000 slots x 1 ms   = 1 s
//   L1:   60 slots x 1 s    = 1 min
//   L2: 1440 slots x 1 min  = 24 h
// Slots store 32-bit intrusive list head indices, so the wheel arrays occupy
// 2,500 * 4 = 10,000 bytes. Timers beyond the 24 h horizon are re-inserted on
// cascade using their exact expire_ms, so they fire at the exact tick; the
// practical intended horizon is intraday to multi-day (not multi-decade jumps).
//
// Single-threaded and non-copyable. Callbacks may freely Schedule/Cancel/query
// the wheel, including cancelling other timers due at the same tick.
//
// Semantics:
//   - ScheduleAfter clamps negative delays to 0.
//   - Timers whose expire_ms <= current_ms_ (including delay 0 and past
//     ScheduleAt times) fire on the next AdvanceTo(now_ms) with
//     now_ms >= current_ms_, including AdvanceTo(current_ms_) itself.
//   - Timers scheduled with delay 0 from inside a callback fire within the same
//     AdvanceTo call at the current tick.
//   - AdvanceTo(now_ms) with now_ms < current_ms_ is a no-op returning 0.
//   - Advance() reads the injected IClock; without one it is a no-op.
class HierarchicalTimerWheel {
 public:
  static constexpr std::size_t kL0Slots = 1000;
  static constexpr std::size_t kL1Slots = 60;
  static constexpr std::size_t kL2Slots = 1440;

  // Bytes occupied by the three fixed wheel slot arrays (excludes nodes).
  static constexpr std::size_t WheelMemoryBytes() noexcept {
    return sizeof(std::array<std::uint32_t, kL0Slots>) +
           sizeof(std::array<std::uint32_t, kL1Slots>) +
           sizeof(std::array<std::uint32_t, kL2Slots>);
  }

  explicit HierarchicalTimerWheel(TimestampMs start_ms = 0) noexcept;
  // Stores a raw pointer to clock; the clock must outlive the wheel.
  explicit HierarchicalTimerWheel(const IClock& clock);

  HierarchicalTimerWheel(const HierarchicalTimerWheel&) = delete;
  HierarchicalTimerWheel& operator=(const HierarchicalTimerWheel&) = delete;
  HierarchicalTimerWheel(HierarchicalTimerWheel&&) = delete;
  HierarchicalTimerWheel& operator=(HierarchicalTimerWheel&&) = delete;
  ~HierarchicalTimerWheel() = default;

  // Schedules at current_ms_ + max(0, delay_ms) (saturating at INT64_MAX).
  // Returns a valid TimerId. On allocation failure throws std::length_error
  // (or std::bad_alloc) without mutating wheel state; never returns
  // kInvalidTimerId.
  TimerId ScheduleAfter(TimestampMs delay_ms, TimerCallback cb);

  // Schedules at absolute monotonic expire_ms. A past expire_ms is routed to
  // the due list and fires at current_ms_ on the next AdvanceTo.
  TimerId ScheduleAt(TimestampMs expire_ms, TimerCallback cb);

  // O(1) cancellation. Returns false for unknown, already-cancelled, or
  // already-fired timers. Safe from inside callbacks (including self-cancel).
  bool Cancel(TimerId id) noexcept;

  // Advances through all due timers up to now_ms. Returns callbacks fired.
  // Non-reentrant: do not call AdvanceTo/Advance from inside a callback.
  std::size_t AdvanceTo(TimestampMs now_ms);

  // Advances to clock_.NowMs(). No-op returning 0 if constructed without clock.
  // Non-reentrant: do not call AdvanceTo/Advance from inside a callback.
  std::size_t Advance();

  std::size_t ActiveCount() const noexcept { return active_count_; }
  TimestampMs CurrentMs() const noexcept { return current_ms_; }

 private:
  static constexpr std::uint32_t kNull = 0;
  static constexpr std::uint8_t kLevelL0 = 0;
  static constexpr std::uint8_t kLevelL1 = 1;
  static constexpr std::uint8_t kLevelL2 = 2;
  static constexpr std::uint8_t kLevelDue = 3;

  static constexpr std::size_t kL0SpanMs = kL0Slots;
  static constexpr std::size_t kL1TickMs = 1000;
  static constexpr std::size_t kL1SpanMs = kL1Slots * kL1TickMs;
  static constexpr std::size_t kL2TickMs = 60'000;
  static constexpr std::size_t kL2SpanMs = kL2Slots * kL2TickMs;

  struct Node {
    std::uint32_t next{kNull};
    std::uint32_t prev{kNull};
    TimerId id{kInvalidTimerId};
    TimestampMs expire_ms{0};
    TimerCallback callback;
    std::uint8_t level{kLevelDue};
    std::uint16_t slot{0};
    bool active{false};
  };

  static TimestampMs FloorDiv(TimestampMs value, TimestampMs unit) noexcept;
  static std::size_t FloorMod(TimestampMs value, std::size_t mod) noexcept;

  std::uint32_t& HeadRef(std::uint8_t level, std::uint16_t slot) noexcept;
  void NoteSlotLink(std::uint8_t level) noexcept;
  void NoteSlotUnlink(std::uint8_t level) noexcept;
  void LinkNode(std::uint32_t handle, std::uint8_t level,
                std::uint16_t slot) noexcept;
  void UnlinkNode(std::uint32_t handle) noexcept;
  void RouteDetached(std::uint32_t handle) noexcept;
  std::uint32_t AllocateNode(TimestampMs expire_ms, TimerCallback cb);
  void ReleaseNode(std::uint32_t handle) noexcept;
  void Cascade(std::uint8_t level, std::size_t slot);
  std::size_t ProcessL0Slot(std::size_t slot);
  std::size_t ProcessDueList();
  TimestampMs NextEventTime() const noexcept;

  TimestampMs current_ms_{0};
  const IClock* clock_{nullptr};

  std::array<std::uint32_t, kL0Slots> l0_{};
  std::array<std::uint32_t, kL1Slots> l1_{};
  std::array<std::uint32_t, kL2Slots> l2_{};
  std::uint32_t due_head_{kNull};
  std::size_t l0_used_slots_{0};
  std::size_t l1_used_slots_{0};
  std::size_t l2_used_slots_{0};

  std::vector<Node> nodes_;
  std::uint32_t free_head_{kNull};
  std::uint32_t generation_{0};
  std::size_t active_count_{0};
};

}  // namespace algo
