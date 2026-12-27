#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <optional>

namespace surveillance {

// Deterministic, event-timestamp-driven sliding window with O(1) amortized
// push/evict for monotonically non-decreasing event timestamps.
//
// Semantics:
//   - The watermark `latest_ts_ns_` only ever moves forward (monotonic).
//   - An entry is retained while `latest_ts_ns_ - entry.ts_ns <= window_ns_`.
//   - Timestamps are stored as raw uint64 nanoseconds; no wall/monotonic clocks
//     are consulted anywhere.
//   - Late (out-of-order) events that are already older than the window are
//     ignored. Late events still inside the window are inserted in timestamp
//     order so the oldest entry always sits at the front and front eviction
//     remains correct.
//   - Subtraction is always performed as watermark - entry_ts, and the
//     watermark is maintained as the maximum observed timestamp, so the
//     difference never underflows regardless of how close timestamps are to
//     UINT64_MAX.
//   - `max_entries == 0` means unlimited (distinct from BoundedLruMap where
//     0 disables storage).
//   - Monotonic append/expire is O(1) amortized. Late in-window inserts scan
//     the deque to preserve timestamp order and are O(N), where N is the
//     current entry count.
//   - Not thread-safe: single-threaded or externally synchronized.
class EventTimeWindow {
 public:
  struct Entry {
    std::uint64_t ts_ns{0};
    std::uint64_t value{0};
  };

  EventTimeWindow() = default;

  explicit EventTimeWindow(std::uint64_t window_ns,
                           std::size_t max_entries = 0) noexcept
      : window_ns_(window_ns), max_entries_(max_entries) {}

  // Records an event at `event_ts_ns`. A timestamp that advances the watermark
  // may immediately expire older entries. If `max_entries_ != 0`, the oldest
  // entry is dropped before insertion once the cap is reached; a late event
  // older than the retained oldest is ignored rather than displacing a live
  // entry.
  void Push(std::uint64_t event_ts_ns, std::uint64_t value = 1) {
    if (event_ts_ns > latest_ts_ns_) {
      latest_ts_ns_ = event_ts_ns;
    }
    // Watermark >= event_ts_ns by construction; no underflow possible.
    if (latest_ts_ns_ - event_ts_ns > window_ns_) {
      return;
    }

    // Expire stale entries before touching the cap or the sum so an expired
    // saturated window cannot poison the remaining live entries.
    EvictExpiredFromFront();

    if (max_entries_ != 0 && entries_.size() >= max_entries_) {
      if (!entries_.empty() && event_ts_ns < entries_.front().ts_ns) {
        return;
      }
      if (!entries_.empty()) {
        RemoveFront();
      }
    }

    InsertSorted(event_ts_ns, value);
    AddToSum(value);
  }

  // Advances the watermark if `now_ts_ns` is newer and evicts all expired
  // entries from the front.
  void EvictExpired(std::uint64_t now_ts_ns) {
    if (now_ts_ns > latest_ts_ns_) {
      latest_ts_ns_ = now_ts_ns;
    }
    EvictExpiredFromFront();
  }

  [[nodiscard]] std::size_t Count() const noexcept { return entries_.size(); }

  // Sum of retained entry values. Saturates at UINT64_MAX if the running total
  // would overflow; saturation is sticky until Clear()/Reset() or until the
  // window becomes empty (no subtract-after-saturation drift).
  [[nodiscard]] std::uint64_t Sum() const noexcept { return sum_; }

  [[nodiscard]] bool Empty() const noexcept { return entries_.empty(); }

  [[nodiscard]] std::uint64_t window_ns() const noexcept { return window_ns_; }

  [[nodiscard]] std::uint64_t latest_ts_ns() const noexcept {
    return latest_ts_ns_;
  }

  [[nodiscard]] std::optional<std::uint64_t> OldestTs() const noexcept {
    if (entries_.empty()) {
      return std::nullopt;
    }
    return entries_.front().ts_ns;
  }

  void Clear() noexcept {
    entries_.clear();
    sum_ = 0;
    sum_saturated_ = false;
    latest_ts_ns_ = 0;
  }

  // Clears retained entries and resets the window configuration. The backing
  // deque is reused in place where the allocator allows, avoiding repeated
  // destroy/reallocate churn when a window state is recycled.
  void Reset(std::uint64_t window_ns, std::size_t max_entries = 0) noexcept {
    entries_.clear();
    sum_ = 0;
    sum_saturated_ = false;
    latest_ts_ns_ = 0;
    window_ns_ = window_ns;
    max_entries_ = max_entries;
  }

 private:
  void InsertSorted(std::uint64_t ts_ns, std::uint64_t value) {
    if (entries_.empty() || entries_.back().ts_ns <= ts_ns) {
      entries_.push_back(Entry{ts_ns, value});
      return;
    }
    auto it = entries_.end();
    while (it != entries_.begin()) {
      auto prev = it;
      --prev;
      if (prev->ts_ns <= ts_ns) {
        break;
      }
      it = prev;
    }
    entries_.insert(it, Entry{ts_ns, value});
  }

  void EvictExpiredFromFront() {
    while (!entries_.empty() &&
           latest_ts_ns_ - entries_.front().ts_ns > window_ns_) {
      RemoveFront();
    }
    if (entries_.empty()) {
      sum_ = 0;
      sum_saturated_ = false;
    }
  }

  void AddToSum(std::uint64_t value) {
    if (sum_saturated_) {
      return;
    }
    constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
    if (value > kMax - sum_) {
      sum_ = kMax;
      sum_saturated_ = true;
      return;
    }
    sum_ += value;
  }

  void RemoveFromSum(std::uint64_t value) {
    if (sum_saturated_) {
      return;
    }
    sum_ = sum_ >= value ? sum_ - value : 0;
  }

  void RemoveFront() {
    RemoveFromSum(entries_.front().value);
    entries_.pop_front();
    if (entries_.empty()) {
      // An empty window must never retain a sticky saturated sum.
      sum_ = 0;
      sum_saturated_ = false;
    }
  }

  std::deque<Entry> entries_;
  std::uint64_t window_ns_{0};
  std::uint64_t latest_ts_ns_{0};
  std::uint64_t sum_{0};
  bool sum_saturated_{false};
  std::size_t max_entries_{0};
};

}  // namespace surveillance
