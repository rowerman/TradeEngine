#include "algo/timer_wheel.h"

#include <limits>
#include <stdexcept>
#include <utility>

namespace algo {

namespace {

constexpr std::uint64_t kLowMask = 0xFFFFFFFFull;

}  // namespace

HierarchicalTimerWheel::HierarchicalTimerWheel(TimestampMs start_ms) noexcept
    : current_ms_(start_ms) {}

HierarchicalTimerWheel::HierarchicalTimerWheel(const IClock& clock)
    : current_ms_(clock.NowMs()), clock_(&clock) {}

TimestampMs HierarchicalTimerWheel::FloorDiv(TimestampMs value,
                                             TimestampMs unit) noexcept {
  TimestampMs q = value / unit;
  const TimestampMs r = value % unit;
  if (r < 0) {
    --q;
  }
  return q;
}

std::size_t HierarchicalTimerWheel::FloorMod(TimestampMs value,
                                             std::size_t mod) noexcept {
  const TimestampMs m = static_cast<TimestampMs>(mod);
  TimestampMs r = value % m;
  if (r < 0) {
    r += m;
  }
  return static_cast<std::size_t>(r);
}

std::uint32_t& HierarchicalTimerWheel::HeadRef(std::uint8_t level,
                                               std::uint16_t slot) noexcept {
  switch (level) {
    case kLevelL0:
      return l0_[slot];
    case kLevelL1:
      return l1_[slot];
    case kLevelL2:
      return l2_[slot];
    default:
      return due_head_;
  }
}

void HierarchicalTimerWheel::NoteSlotLink(std::uint8_t level) noexcept {
  switch (level) {
    case kLevelL0:
      ++l0_used_slots_;
      break;
    case kLevelL1:
      ++l1_used_slots_;
      break;
    case kLevelL2:
      ++l2_used_slots_;
      break;
    default:
      break;
  }
}

void HierarchicalTimerWheel::NoteSlotUnlink(std::uint8_t level) noexcept {
  switch (level) {
    case kLevelL0:
      --l0_used_slots_;
      break;
    case kLevelL1:
      --l1_used_slots_;
      break;
    case kLevelL2:
      --l2_used_slots_;
      break;
    default:
      break;
  }
}

void HierarchicalTimerWheel::LinkNode(std::uint32_t handle,
                                      std::uint8_t level,
                                      std::uint16_t slot) noexcept {
  Node& n = nodes_[static_cast<std::size_t>(handle - 1)];
  n.level = level;
  n.slot = slot;
  n.prev = kNull;
  std::uint32_t& head = HeadRef(level, slot);
  n.next = head;
  if (head != kNull) {
    nodes_[static_cast<std::size_t>(head - 1)].prev = handle;
  } else {
    NoteSlotLink(level);
  }
  head = handle;
}

void HierarchicalTimerWheel::UnlinkNode(std::uint32_t handle) noexcept {
  Node& n = nodes_[static_cast<std::size_t>(handle - 1)];
  std::uint32_t& head = HeadRef(n.level, n.slot);
  if (n.prev != kNull) {
    nodes_[static_cast<std::size_t>(n.prev - 1)].next = n.next;
  } else {
    head = n.next;
    if (n.next == kNull) {
      NoteSlotUnlink(n.level);
    }
  }
  if (n.next != kNull) {
    nodes_[static_cast<std::size_t>(n.next - 1)].prev = n.prev;
  }
  n.next = kNull;
  n.prev = kNull;
}

void HierarchicalTimerWheel::RouteDetached(std::uint32_t handle) noexcept {
  Node& n = nodes_[static_cast<std::size_t>(handle - 1)];
  const TimestampMs expire = n.expire_ms;
  if (expire <= current_ms_) {
    LinkNode(handle, kLevelDue, 0);
    return;
  }
  // Unsigned subtraction yields the exact positive difference without signed
  // overflow even for extreme timestamps.
  const std::uint64_t diff =
      static_cast<std::uint64_t>(expire) -
      static_cast<std::uint64_t>(current_ms_);
  if (diff < static_cast<std::uint64_t>(kL0SpanMs)) {
    const std::size_t slot = FloorMod(expire, kL0Slots);
    LinkNode(handle, kLevelL0, static_cast<std::uint16_t>(slot));
  } else if (diff < static_cast<std::uint64_t>(kL1SpanMs)) {
    const std::size_t slot =
        FloorMod(FloorDiv(expire, static_cast<TimestampMs>(kL1TickMs)),
                 kL1Slots);
    LinkNode(handle, kLevelL1, static_cast<std::uint16_t>(slot));
  } else {
    const std::size_t slot =
        FloorMod(FloorDiv(expire, static_cast<TimestampMs>(kL2TickMs)),
                 kL2Slots);
    LinkNode(handle, kLevelL2, static_cast<std::uint16_t>(slot));
  }
}

std::uint32_t HierarchicalTimerWheel::AllocateNode(TimestampMs expire_ms,
                                                   TimerCallback cb) {
  std::uint32_t handle = kNull;
  if (free_head_ != kNull) {
    handle = free_head_;
    Node& n = nodes_[static_cast<std::size_t>(handle - 1)];
    free_head_ = n.next;
    n.next = kNull;
    n.prev = kNull;
    n.expire_ms = expire_ms;
    n.callback = std::move(cb);
    n.level = kLevelDue;
    n.slot = 0;
    n.active = true;
  } else {
    if (nodes_.size() >=
        static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max())) {
      throw std::length_error("HierarchicalTimerWheel node pool exhausted");
    }
    const std::size_t idx = nodes_.size();
    handle = static_cast<std::uint32_t>(idx + 1);
    nodes_.emplace_back();
    Node& n = nodes_.back();
    n.expire_ms = expire_ms;
    n.callback = std::move(cb);
    n.level = kLevelDue;
    n.slot = 0;
    n.active = true;
  }
  ++generation_;
  if (generation_ == 0) {
    generation_ = 1;
  }
  Node& node = nodes_[static_cast<std::size_t>(handle - 1)];
  node.id = (static_cast<TimerId>(generation_) << 32) |
            static_cast<TimerId>(handle);
  return handle;
}

void HierarchicalTimerWheel::ReleaseNode(std::uint32_t handle) noexcept {
  Node& n = nodes_[static_cast<std::size_t>(handle - 1)];
  n.active = false;
  n.callback = nullptr;
  n.prev = kNull;
  n.next = free_head_;
  free_head_ = handle;
}

TimerId HierarchicalTimerWheel::ScheduleAfter(TimestampMs delay_ms,
                                              TimerCallback cb) {
  const TimestampMs delay = delay_ms < 0 ? 0 : delay_ms;
  const TimestampMs max_ts = std::numeric_limits<TimestampMs>::max();
  TimestampMs expire = 0;
  if (current_ms_ > max_ts - delay) {
    expire = max_ts;
  } else {
    expire = current_ms_ + delay;
  }
  return ScheduleAt(expire, std::move(cb));
}

TimerId HierarchicalTimerWheel::ScheduleAt(TimestampMs expire_ms,
                                           TimerCallback cb) {
  const std::uint32_t handle = AllocateNode(expire_ms, std::move(cb));
  RouteDetached(handle);
  ++active_count_;
  return nodes_[static_cast<std::size_t>(handle - 1)].id;
}

bool HierarchicalTimerWheel::Cancel(TimerId id) noexcept {
  if (id == kInvalidTimerId) {
    return false;
  }
  const std::uint64_t low = id & kLowMask;
  if (low == 0) {
    return false;
  }
  const std::uint32_t handle = static_cast<std::uint32_t>(low);
  const std::size_t idx = static_cast<std::size_t>(handle - 1);
  if (idx >= nodes_.size()) {
    return false;
  }
  Node& n = nodes_[idx];
  if (!n.active || n.id != id) {
    return false;
  }
  UnlinkNode(handle);
  n.callback = nullptr;
  ReleaseNode(handle);
  --active_count_;
  return true;
}

void HierarchicalTimerWheel::Cascade(std::uint8_t level, std::size_t slot) {
  std::uint32_t& head_ref = HeadRef(level, static_cast<std::uint16_t>(slot));
  std::uint32_t handle = head_ref;
  if (handle == kNull) {
    return;
  }
  head_ref = kNull;
  NoteSlotUnlink(level);
  while (handle != kNull) {
    Node& n = nodes_[static_cast<std::size_t>(handle - 1)];
    const std::uint32_t next_handle = n.next;
    n.next = kNull;
    n.prev = kNull;
    RouteDetached(handle);
    handle = next_handle;
  }
}

std::size_t HierarchicalTimerWheel::ProcessL0Slot(std::size_t slot) {
  // Drain the slot into the due list before firing any callbacks so a throwing
  // callback cannot strand the remaining same-tick timers in the L0 slot.
  // Walk tail-to-head so the due list fires in the slot's original head order.
  std::uint32_t handle = l0_[slot];
  if (handle != kNull) {
    while (nodes_[static_cast<std::size_t>(handle - 1)].next != kNull) {
      handle = nodes_[static_cast<std::size_t>(handle - 1)].next;
    }
    while (handle != kNull) {
      Node& n = nodes_[static_cast<std::size_t>(handle - 1)];
      const std::uint32_t prev = n.prev;
      const TimestampMs expire = n.expire_ms;
      UnlinkNode(handle);
      if (expire > current_ms_) {
        RouteDetached(handle);
      } else {
        LinkNode(handle, kLevelDue, 0);
      }
      handle = prev;
    }
  }
  return ProcessDueList();
}

std::size_t HierarchicalTimerWheel::ProcessDueList() {
  std::size_t fired = 0;
  while (due_head_ != kNull) {
    const std::uint32_t handle = due_head_;
    Node& n = nodes_[static_cast<std::size_t>(handle - 1)];
    UnlinkNode(handle);
    const TimerId id = n.id;
    TimerCallback cb = std::move(n.callback);
    n.callback = nullptr;
    n.active = false;
    ReleaseNode(handle);
    --active_count_;
    ++fired;
    if (cb) {
      cb(id);
    }
  }
  return fired;
}

TimestampMs HierarchicalTimerWheel::NextEventTime() const noexcept {
  TimestampMs best = std::numeric_limits<TimestampMs>::max();
  if (l0_used_slots_ > 0) {
    const TimestampMs base = current_ms_ + 1;
    const std::size_t start = FloorMod(base, kL0Slots);
    for (std::size_t d = 0; d < kL0Slots; ++d) {
      std::size_t s = start + d;
      if (s >= kL0Slots) {
        s -= kL0Slots;
      }
      if (l0_[s] != kNull) {
        const TimestampMs t = base + static_cast<TimestampMs>(d);
        if (t < best) {
          best = t;
        }
        break;
      }
    }
  }
  if (l1_used_slots_ > 0) {
    const TimestampMs next_sec =
        FloorDiv(current_ms_, static_cast<TimestampMs>(kL1TickMs)) + 1;
    const std::size_t start = FloorMod(next_sec, kL1Slots);
    for (std::size_t d = 0; d < kL1Slots; ++d) {
      std::size_t s = start + d;
      if (s >= kL1Slots) {
        s -= kL1Slots;
      }
      if (l1_[s] != kNull) {
        const TimestampMs t =
            (next_sec + static_cast<TimestampMs>(d)) *
            static_cast<TimestampMs>(kL1TickMs);
        if (t < best) {
          best = t;
        }
        break;
      }
    }
  }
  if (l2_used_slots_ > 0) {
    const TimestampMs next_min =
        FloorDiv(current_ms_, static_cast<TimestampMs>(kL2TickMs)) + 1;
    const std::size_t start = FloorMod(next_min, kL2Slots);
    for (std::size_t d = 0; d < kL2Slots; ++d) {
      std::size_t s = start + d;
      if (s >= kL2Slots) {
        s -= kL2Slots;
      }
      if (l2_[s] != kNull) {
        const TimestampMs t =
            (next_min + static_cast<TimestampMs>(d)) *
            static_cast<TimestampMs>(kL2TickMs);
        if (t < best) {
          best = t;
        }
        break;
      }
    }
  }
  return best;
}

std::size_t HierarchicalTimerWheel::AdvanceTo(TimestampMs now_ms) {
  if (now_ms < current_ms_) {
    return 0;
  }
  std::size_t fired = 0;
  fired += ProcessDueList();
  while (current_ms_ < now_ms) {
    const TimestampMs t = NextEventTime();
    if (t > now_ms) {
      break;
    }
    current_ms_ = t;
    if (FloorMod(t, static_cast<std::size_t>(kL2TickMs)) == 0) {
      const std::size_t slot =
          FloorMod(FloorDiv(t, static_cast<TimestampMs>(kL2TickMs)), kL2Slots);
      Cascade(kLevelL2, slot);
    }
    if (FloorMod(t, static_cast<std::size_t>(kL1TickMs)) == 0) {
      const std::size_t slot =
          FloorMod(FloorDiv(t, static_cast<TimestampMs>(kL1TickMs)), kL1Slots);
      Cascade(kLevelL1, slot);
    }
    const std::size_t slot0 = FloorMod(t, kL0Slots);
    if (l0_[slot0] != kNull) {
      fired += ProcessL0Slot(slot0);
    }
    fired += ProcessDueList();
  }
  current_ms_ = now_ms;
  return fired;
}

std::size_t HierarchicalTimerWheel::Advance() {
  if (clock_ == nullptr) {
    return 0;
  }
  return AdvanceTo(clock_->NowMs());
}

}  // namespace algo
