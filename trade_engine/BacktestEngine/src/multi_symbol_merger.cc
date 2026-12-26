#include "backtest/multi_symbol_merger.h"

#include <stdexcept>
#include <utility>

#include "backtest/dataset.h"

namespace backtest {

// --- ImmutableMarketDataset -------------------------------------------------

ImmutableMarketDataset::ImmutableMarketDataset(std::vector<Event> events)
    : events_(std::move(events)) {
  for (std::size_t i = 0; i < events_.size(); ++i) {
    if (i > 0 && events_[i].ts_ns < events_[i - 1].ts_ns) {
      throw std::invalid_argument(
          "ImmutableMarketDataset: non-monotonic ts_ns at index " +
          std::to_string(i) + " (" + std::to_string(events_[i].ts_ns) +
          " < " + std::to_string(events_[i - 1].ts_ns) + ")");
    }
    events_[i].seq = static_cast<std::uint64_t>(i);
  }
}

bool ImmutableMarketDataset::Materialize(IDataFeed& feed,
                                         ImmutableMarketDataset* out,
                                         std::string* error,
                                         std::size_t reserve_hint) {
  if (out == nullptr) {
    if (error != nullptr) {
      *error = "ImmutableMarketDataset::Materialize: null output pointer";
    }
    return false;
  }

  std::vector<Event> events;
  if (reserve_hint > 0) {
    events.reserve(reserve_hint);
  }
  Event event{};
  while (feed.Next(&event)) {
    if (!events.empty() && event.ts_ns < events.back().ts_ns) {
      if (error != nullptr) {
        *error = "ImmutableMarketDataset::Materialize: non-monotonic ts_ns at "
                 "index " +
                 std::to_string(events.size()) + " (" +
                 std::to_string(event.ts_ns) + " < " +
                 std::to_string(events.back().ts_ns) + ")";
      }
      return false;
    }
    event.seq = static_cast<std::uint64_t>(events.size());
    events.push_back(event);
  }

  const std::string& feed_error = feed.LastError();
  if (!feed_error.empty()) {
    if (error != nullptr) {
      *error = feed_error;
    }
    return false;
  }

  *out = ImmutableMarketDataset(std::move(events));
  if (error != nullptr) {
    error->clear();
  }
  return true;
}

bool ImmutableMarketDataset::FromEvents(std::vector<Event> events,
                                        ImmutableMarketDataset* out,
                                        std::string* error) {
  if (out == nullptr) {
    if (error != nullptr) {
      *error = "ImmutableMarketDataset::FromEvents: null output pointer";
    }
    return false;
  }
  for (std::size_t i = 1; i < events.size(); ++i) {
    if (events[i].ts_ns < events[i - 1].ts_ns) {
      if (error != nullptr) {
        *error = "ImmutableMarketDataset::FromEvents: non-monotonic ts_ns at "
                 "index " +
                 std::to_string(i) + " (" + std::to_string(events[i].ts_ns) +
                 " < " + std::to_string(events[i - 1].ts_ns) + ")";
      }
      return false;
    }
  }
  for (std::size_t i = 0; i < events.size(); ++i) {
    events[i].seq = static_cast<std::uint64_t>(i);
  }
  *out = ImmutableMarketDataset(std::move(events));
  if (error != nullptr) {
    error->clear();
  }
  return true;
}

const Event& ImmutableMarketDataset::At(std::size_t idx) const {
  if (idx >= events_.size()) {
    throw std::out_of_range("ImmutableMarketDataset::At: index " +
                            std::to_string(idx) + " out of range (size " +
                            std::to_string(events_.size()) + ")");
  }
  return events_[idx];
}

ImmutableDatasetFeed ImmutableMarketDataset::CreateFeed() const noexcept {
  return ImmutableDatasetFeed(*this);
}

bool ImmutableDatasetFeed::Next(Event* out) {
  if (out == nullptr || cursor_ >= dataset_.Size()) {
    return false;
  }
  *out = dataset_[cursor_++];
  return true;
}

void ImmutableDatasetFeed::Reset() { cursor_ = 0; }

std::size_t ImmutableDatasetFeed::SkippedLines() const noexcept { return 0; }

const std::string& ImmutableDatasetFeed::LastError() const noexcept {
  static const std::string kNoError;
  return kNoError;
}

// --- MultiSymbolMerger ------------------------------------------------------

MultiSymbolMerger::MultiSymbolMerger(std::vector<IDataFeed*> feeds) {
  feeds_.reserve(feeds.size());
  for (IDataFeed* feed : feeds) {
    if (feed != nullptr) {
      feeds_.push_back(feed);
    }
  }
  local_seq_.assign(feeds_.size(), 0);
  last_ts_.assign(feeds_.size(), 0);
  has_ts_.assign(feeds_.size(), 0);

  std::vector<HeapEntry> storage;
  storage.reserve(feeds_.size());
  heap_ = decltype(heap_)(HeapEntryGreater{}, std::move(storage));

  Prime();
}

bool MultiSymbolMerger::HeapEntryGreater::operator()(
    const HeapEntry& lhs, const HeapEntry& rhs) const noexcept {
  if (lhs.event.ts_ns != rhs.event.ts_ns) {
    return lhs.event.ts_ns > rhs.event.ts_ns;
  }
  if (lhs.event.priority != rhs.event.priority) {
    return lhs.event.priority > rhs.event.priority;
  }
  if (lhs.feed_index != rhs.feed_index) {
    return lhs.feed_index > rhs.feed_index;
  }
  return lhs.local_seq > rhs.local_seq;
}

bool MultiSymbolMerger::IsTimestampRegression(TimestampNs next,
                                              TimestampNs prev) const noexcept {
  return next < prev;
}

void MultiSymbolMerger::SetFatalError(std::string message) {
  last_error_ = std::move(message);
  fatal_error_ = true;
}

void MultiSymbolMerger::Prime() {
  for (std::size_t i = 0; i < feeds_.size(); ++i) {
    if (!Refill(i)) {
      while (!heap_.empty()) {
        heap_.pop();
      }
      return;
    }
  }
}

bool MultiSymbolMerger::Refill(std::size_t feed_index) {
  Event event{};
  if (!feeds_[feed_index]->Next(&event)) {
    const std::string& feed_error = feeds_[feed_index]->LastError();
    if (!feed_error.empty()) {
      SetFatalError("MultiSymbolMerger: feed " +
                    std::to_string(feed_index) + " error: " + feed_error);
      return false;
    }
    return true;
  }

  if (has_ts_[feed_index] != 0 &&
      IsTimestampRegression(event.ts_ns, last_ts_[feed_index])) {
    SetFatalError("MultiSymbolMerger: feed " +
                  std::to_string(feed_index) +
                  " non-monotonic ts_ns: " + std::to_string(event.ts_ns) +
                  " < " + std::to_string(last_ts_[feed_index]));
    return false;
  }

  last_ts_[feed_index] = event.ts_ns;
  has_ts_[feed_index] = 1;
  heap_.push(HeapEntry{event, feed_index, local_seq_[feed_index]});
  ++local_seq_[feed_index];
  return true;
}

bool MultiSymbolMerger::Next(Event* out) {
  if (out == nullptr || fatal_error_ || heap_.empty()) {
    return false;
  }

  const HeapEntry top = heap_.top();
  heap_.pop();
  *out = top.event;
  out->seq = next_global_seq_++;

  if (!Refill(top.feed_index)) {
    while (!heap_.empty()) {
      heap_.pop();
    }
  }
  return true;
}

void MultiSymbolMerger::Reset() {
  for (IDataFeed* feed : feeds_) {
    feed->Reset();
  }
  while (!heap_.empty()) {
    heap_.pop();
  }
  last_error_.clear();
  fatal_error_ = false;
  next_global_seq_ = 0;
  for (std::size_t i = 0; i < feeds_.size(); ++i) {
    local_seq_[i] = 0;
    last_ts_[i] = 0;
    has_ts_[i] = 0;
  }
  Prime();
}

std::size_t MultiSymbolMerger::SkippedLines() const noexcept {
  std::size_t total = 0;
  for (const IDataFeed* feed : feeds_) {
    total += feed->SkippedLines();
  }
  return total;
}

const std::string& MultiSymbolMerger::LastError() const noexcept {
  return last_error_;
}

}  // namespace backtest
