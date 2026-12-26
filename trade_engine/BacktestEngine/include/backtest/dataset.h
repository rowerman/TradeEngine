#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "backtest/data_feed.h"
#include "backtest/events.h"

namespace backtest {

class ImmutableMarketDataset;

// Zero-copy read-only cursor over an ImmutableMarketDataset.
// The referenced dataset must outlive this feed. Each instance owns an
// independent cursor, so multiple workers may concurrently share one dataset
// as long as each uses its own ImmutableDatasetFeed.
class ImmutableDatasetFeed final : public IDataFeed {
 public:
  explicit ImmutableDatasetFeed(const ImmutableMarketDataset& dataset) noexcept
      : dataset_(dataset) {}

  bool Next(Event* out) override;
  void Reset() override;
  std::size_t SkippedLines() const noexcept override;
  const std::string& LastError() const noexcept override;

 private:
  const ImmutableMarketDataset& dataset_;
  std::size_t cursor_{0};
};

// Immutable, materialized sequence of Events for zero-copy sharing across
// parallel ParameterSweep workers. All accessors are const and thread-safe
// after construction.
class ImmutableMarketDataset {
 public:
  ImmutableMarketDataset() = default;

  // Normalizes Event::seq to 0, 1, ..., N-1. Throws std::invalid_argument
  // when Event::ts_ns regresses relative to the preceding event.
  explicit ImmutableMarketDataset(std::vector<Event> events);

  // Consumes feed in order, assigns monotonic Event::seq = 0..N-1 and
  // validates non-decreasing ts_ns. Returns false and sets *error (when
  // non-null) on feed error or timestamp regression; *out is left untouched
  // on failure. On success clears *error when non-null.
  static bool Materialize(IDataFeed& feed, ImmutableMarketDataset* out,
                          std::string* error = nullptr,
                          std::size_t reserve_hint = 0);

  // Non-throwing variant of the vector constructor. *out is left untouched
  // on failure.
  static bool FromEvents(std::vector<Event> events, ImmutableMarketDataset* out,
                         std::string* error = nullptr);

  std::size_t Size() const noexcept { return events_.size(); }
  bool Empty() const noexcept { return events_.empty(); }

  const Event& operator[](std::size_t idx) const noexcept {
    return events_[idx];
  }
  // Bounds-checked access; throws std::out_of_range when idx >= Size().
  const Event& At(std::size_t idx) const;

  // Zero-copy read-only view over the stored events.
  std::span<const Event> Events() const noexcept {
    return std::span<const Event>(events_.data(), events_.size());
  }
  const Event* begin() const noexcept { return events_.data(); }
  const Event* end() const noexcept {
    return events_.empty() ? begin() : events_.data() + events_.size();
  }

  TimestampNs FirstTsNs() const noexcept {
    return events_.empty() ? 0 : events_.front().ts_ns;
  }
  TimestampNs LastTsNs() const noexcept {
    return events_.empty() ? 0 : events_.back().ts_ns;
  }

  // Returns an independent cursor feed referencing this dataset; the dataset
  // must outlive the returned feed.
  ImmutableDatasetFeed CreateFeed() const noexcept;

 private:
  struct ValidatedTag {};

  // Trusts the caller that ts_ns is non-decreasing and seq is already
  // normalized to 0..N-1.
  ImmutableMarketDataset(ValidatedTag, std::vector<Event> events) noexcept
      : events_(std::move(events)) {}

  std::vector<Event> events_;
};

}  // namespace backtest
