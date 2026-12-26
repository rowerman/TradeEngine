#pragma once

#include <cstddef>
#include <cstdint>
#include <queue>
#include <string>
#include <vector>

#include "backtest/data_feed.h"
#include "backtest/events.h"

namespace backtest {

// Streaming k-way merger over multiple per-symbol IDataFeeds.
//
// Memory is strictly O(number of feeds): the heap buffers at most one head
// Event per active feed. Null feed pointers are ignored; remaining feeds are
// numbered by their order in the filtered list.
//
// Output total order: (ts_ns, priority, feed_index, local_seq), where
// local_seq is the per-feed count of pulled events. On each emitted event
// Event::seq is reassigned to a global monotonic counter 0, 1, 2, ...,
// which makes merged output bit-for-bit deterministic for identical inputs.
//
// The feed objects are non-owning and must outlive the merger. A per-feed
// ts_ns regression sets LastError() and stops the merge (subsequent Next()
// calls return false). Underlying feed fatal errors propagate into
// LastError().
//
// Eager refill: Next() refills the popped feed before returning true. If that
// refill fails, LastError() is already set on the call that returned true and
// remaining events are discarded; the next Next() returns false. Callers
// should inspect LastError() after Next() returns false to detect failures.
class MultiSymbolMerger final : public IDataFeed {
 public:
  explicit MultiSymbolMerger(std::vector<IDataFeed*> feeds);
  ~MultiSymbolMerger() override = default;
  MultiSymbolMerger(const MultiSymbolMerger&) = delete;
  MultiSymbolMerger& operator=(const MultiSymbolMerger&) = delete;

  bool Next(Event* out) override;
  void Reset() override;
  std::size_t SkippedLines() const noexcept override;
  const std::string& LastError() const noexcept override;

  // Number of feeds currently holding a buffered head event in the heap.
  std::size_t ActiveFeeds() const noexcept { return heap_.size(); }

 private:
  struct HeapEntry {
    Event event{};
    std::size_t feed_index{0};
    std::uint64_t local_seq{0};
  };
  struct HeapEntryGreater {
    bool operator()(const HeapEntry& lhs,
                    const HeapEntry& rhs) const noexcept;
  };

  void Prime();
  bool Refill(std::size_t feed_index);
  void SetFatalError(std::string message);
  bool IsTimestampRegression(TimestampNs next, TimestampNs prev) const noexcept;

  std::vector<IDataFeed*> feeds_;
  std::priority_queue<HeapEntry, std::vector<HeapEntry>, HeapEntryGreater>
      heap_;
  std::vector<std::uint64_t> local_seq_;
  std::vector<TimestampNs> last_ts_;
  std::vector<std::uint8_t> has_ts_;
  std::uint64_t next_global_seq_{0};
  std::string last_error_;
  bool fatal_error_{false};
};

}  // namespace backtest
