#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <queue>
#include <utility>
#include <vector>

#include "backtest/events.h"

namespace backtest {

// Total-order min-heap event queue ordered by (ts_ns, priority, seq).
// Sequence numbers are assigned internally starting at 0 so callers cannot
// inject out-of-order or duplicate sequence numbers.
class EventQueue {
 public:
  // Assigns the next monotonic seq and enqueues.
  void Push(TimestampNs ts_ns, EventPriority priority, EventPayload payload) {
    Event event{};
    event.ts_ns = ts_ns;
    event.priority = priority;
    event.seq = next_seq_++;
    event.payload = std::move(payload);
    queue_.push(std::move(event));
  }

  // Enqueues event with a freshly assigned monotonic seq. Any caller-supplied
  // event.seq is overwritten to preserve causal monotonicity.
  void Push(Event event) {
    event.seq = next_seq_++;
    queue_.push(std::move(event));
  }

  // Returns the smallest-key event without removing it, or nullptr if empty.
  // The returned pointer is invalidated by Push, Pop, or Clear.
  const Event* Top() const noexcept {
    return queue_.empty() ? nullptr : &queue_.top();
  }

  // Removes and returns the smallest-key event, or std::nullopt if empty.
  std::optional<Event> Pop() {
    if (queue_.empty()) {
      return std::nullopt;
    }
    Event event = queue_.top();
    queue_.pop();
    return event;
  }

  // Removes all pending events and resets the sequence counter to 0.
  void Clear() {
    queue_ = MinHeap{};
    next_seq_ = 0;
  }

  bool Empty() const noexcept { return queue_.empty(); }
  std::size_t Size() const noexcept { return queue_.size(); }

  // Sequence number that the next Push will assign.
  std::uint64_t NextSeq() const noexcept { return next_seq_; }

 private:
  using MinHeap =
      std::priority_queue<Event, std::vector<Event>, EventGreater>;
  MinHeap queue_{};
  std::uint64_t next_seq_{0};
};

}  // namespace backtest
