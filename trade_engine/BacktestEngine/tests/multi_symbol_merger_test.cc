#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "backtest/data_feed.h"
#include "backtest/dataset.h"
#include "backtest/events.h"
#include "backtest/multi_symbol_merger.h"

namespace {

using backtest::Event;
using backtest::EventPriority;
using backtest::IDataFeed;
using backtest::ImmutableDatasetFeed;
using backtest::ImmutableMarketDataset;
using backtest::MultiSymbolMerger;
using backtest::TimestampNs;
using backtest::TradeTickEvent;
using trading::Side;
using trading::SymbolId;

Event MakeTick(SymbolId symbol, TimestampNs ts,
               EventPriority priority = EventPriority::kMarketTick,
               std::int64_t price = 10000) {
  Event event{};
  event.ts_ns = ts;
  event.priority = priority;
  event.seq = 0;
  TradeTickEvent tick{};
  tick.symbol = symbol;
  tick.ts_ns = ts;
  tick.price = price;
  tick.qty = 100;
  tick.aggressor_side = Side::kBuy;
  event.payload = tick;
  return event;
}

const TradeTickEvent& TickOf(const Event& event) {
  return std::get<TradeTickEvent>(event.payload);
}

bool SameEvent(const Event& a, const Event& b) {
  if (a.ts_ns != b.ts_ns || a.priority != b.priority || a.seq != b.seq) {
    return false;
  }
  if (a.payload.index() != b.payload.index()) {
    return false;
  }
  const auto* ta = std::get_if<TradeTickEvent>(&a.payload);
  const auto* tb = std::get_if<TradeTickEvent>(&b.payload);
  if (ta == nullptr || tb == nullptr) {
    return false;
  }
  return ta->symbol == tb->symbol && ta->ts_ns == tb->ts_ns &&
         ta->price == tb->price && ta->qty == tb->qty &&
         ta->aggressor_side == tb->aggressor_side;
}

std::vector<Event> CollectEvents(IDataFeed& feed) {
  std::vector<Event> events;
  Event event{};
  while (feed.Next(&event)) {
    events.push_back(event);
  }
  return events;
}

std::vector<SymbolId> CollectSymbols(IDataFeed& feed,
                                     std::vector<Event>* events_out = nullptr) {
  std::vector<SymbolId> symbols;
  Event event{};
  while (feed.Next(&event)) {
    symbols.push_back(TickOf(event).symbol);
    if (events_out != nullptr) {
      events_out->push_back(event);
    }
  }
  return symbols;
}

class MemoryFeed final : public IDataFeed {
 public:
  explicit MemoryFeed(std::vector<Event> events, std::size_t skipped = 0)
      : events_(std::move(events)), skipped_(skipped) {}

  void FailAt(std::size_t index, std::string error) {
    fail_at_ = index;
    error_ = std::move(error);
  }

  void SetSkippedForTest(std::size_t skipped) noexcept { skipped_ = skipped; }

  bool Next(Event* out) override {
    if (out == nullptr) {
      return false;
    }
    if (!error_.empty() && cursor_ >= fail_at_) {
      last_error_ = error_;
      return false;
    }
    if (cursor_ >= events_.size()) {
      return false;
    }
    *out = events_[cursor_++];
    return true;
  }

  void Reset() override {
    cursor_ = 0;
    skipped_ = 0;
    last_error_.clear();
  }

  std::size_t SkippedLines() const noexcept override { return skipped_; }
  const std::string& LastError() const noexcept override {
    return last_error_;
  }

 private:
  std::vector<Event> events_;
  std::size_t cursor_{0};
  std::size_t skipped_{0};
  std::size_t fail_at_{static_cast<std::size_t>(-1)};
  std::string error_;
  std::string last_error_;
};

class SyntheticTickFeed final : public IDataFeed {
 public:
  SyntheticTickFeed(SymbolId symbol, std::size_t count)
      : symbol_(symbol), count_(count) {}

  bool Next(Event* out) override {
    if (out == nullptr || index_ >= count_) {
      return false;
    }
    const std::uint64_t r = index_++;
    const std::uint64_t symbol_u = static_cast<std::uint64_t>(symbol_);
    const std::uint64_t noise = (r * (symbol_u * 13 + 1)) % 9000;
    const TimestampNs ts = base_ts_ + r * 10000 + noise;
    *out = MakeTick(symbol_, ts, EventPriority::kMarketTick,
                    static_cast<std::int64_t>(10000 + (r % 100)));
    out->seq = r;
    return true;
  }
  void Reset() override { index_ = 0; }
  std::size_t SkippedLines() const noexcept override { return 0; }
  const std::string& LastError() const noexcept override { return empty_; }

 private:
  SymbolId symbol_;
  std::size_t count_;
  std::size_t index_{0};
  TimestampNs base_ts_{1000000};
  std::string empty_;
};

std::uint64_t Mix(std::uint64_t h, std::uint64_t value) {
  h ^= value + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
  return h;
}

std::uint64_t ChecksumEvent(std::uint64_t h, const Event& event) {
  h = Mix(h, event.ts_ns);
  h = Mix(h, event.seq);
  h = Mix(h, static_cast<std::uint64_t>(event.priority));
  const TradeTickEvent& tick = TickOf(event);
  h = Mix(h, tick.symbol);
  h = Mix(h, tick.ts_ns);
  h = Mix(h, static_cast<std::uint64_t>(tick.price));
  h = Mix(h, static_cast<std::uint64_t>(tick.qty));
  return h;
}

// --- MultiSymbolMerger ------------------------------------------------------

TEST(MultiSymbolMergerTest, MergesMillionRecordsWithBoundedStreamingState) {
  constexpr std::size_t kFeeds = 100;
  constexpr std::size_t kRecordsPerFeed = 10000;
  std::vector<std::unique_ptr<SyntheticTickFeed>> owned;
  owned.reserve(kFeeds);
  std::vector<IDataFeed*> feeds;
  feeds.reserve(kFeeds);
  for (std::size_t i = 0; i < kFeeds; ++i) {
    owned.push_back(std::make_unique<SyntheticTickFeed>(
        static_cast<SymbolId>(i + 1), kRecordsPerFeed));
    feeds.push_back(owned.back().get());
  }

  MultiSymbolMerger merger(feeds);
  EXPECT_EQ(merger.ActiveFeeds(), kFeeds);
  EXPECT_TRUE(merger.LastError().empty());

  std::vector<std::size_t> per_symbol(kFeeds, 0);
  std::size_t total = 0;
  std::size_t peak_active = 0;
  TimestampNs prev_ts = 0;
  bool ok = true;
  Event event{};
  while (merger.Next(&event)) {
    if (event.seq != total) {
      ok = false;
      break;
    }
    if (total > 0 && event.ts_ns < prev_ts) {
      ok = false;
      break;
    }
    prev_ts = event.ts_ns;
    const TradeTickEvent& tick = TickOf(event);
    if (tick.ts_ns != event.ts_ns || tick.symbol == 0 ||
        tick.symbol > kFeeds) {
      ok = false;
      break;
    }
    ++per_symbol[static_cast<std::size_t>(tick.symbol - 1)];
    const std::size_t active = merger.ActiveFeeds();
    if (active > peak_active) {
      peak_active = active;
    }
    if (active > kFeeds) {
      ok = false;
      break;
    }
    ++total;
  }

  EXPECT_TRUE(ok);
  EXPECT_TRUE(merger.LastError().empty()) << merger.LastError();
  EXPECT_EQ(total, kFeeds * kRecordsPerFeed);
  EXPECT_EQ(peak_active, kFeeds);
  EXPECT_EQ(merger.ActiveFeeds(), 0u);
  bool all_counts_match = true;
  for (std::size_t count : per_symbol) {
    if (count != kRecordsPerFeed) {
      all_counts_match = false;
    }
  }
  EXPECT_TRUE(all_counts_match);
  EXPECT_FALSE(merger.Next(&event));
}

TEST(MultiSymbolMergerTest, DeterministicTieBreakingByPriorityThenFeedIndex) {
  MemoryFeed feed0({MakeTick(10, 100), MakeTick(11, 100), MakeTick(12, 200)});
  MemoryFeed feed1({MakeTick(20, 100), MakeTick(21, 100), MakeTick(23, 200)});
  MemoryFeed feed2({MakeTick(30, 100, EventPriority::kOrderArrive),
                    MakeTick(31, 100),
                    MakeTick(32, 100)});
  MultiSymbolMerger merger({&feed0, &feed1, &feed2});

  std::vector<Event> first;
  const std::vector<SymbolId> symbols = CollectSymbols(merger, &first);
  const std::vector<SymbolId> expected{30, 10, 11, 20, 21, 31, 32, 12, 23};
  EXPECT_EQ(symbols, expected);
  ASSERT_EQ(first.size(), expected.size());
  for (std::size_t i = 0; i < first.size(); ++i) {
    EXPECT_EQ(first[i].seq, i);
  }
  for (std::size_t i = 1; i < first.size(); ++i) {
    EXPECT_TRUE(backtest::CompareEventKey(first[i - 1], first[i]));
  }
  EXPECT_TRUE(merger.LastError().empty());

  merger.Reset();
  std::vector<Event> second;
  const std::vector<SymbolId> symbols_second =
      CollectSymbols(merger, &second);
  EXPECT_EQ(symbols_second, expected);
  ASSERT_EQ(second.size(), first.size());
  for (std::size_t i = 0; i < first.size(); ++i) {
    EXPECT_TRUE(SameEvent(first[i], second[i])) << "index " << i;
  }
}

TEST(MultiSymbolMergerTest, HandlesEmptySingleMixedAndNullFeeds) {
  Event event{};

  MemoryFeed empty_feed({});
  MultiSymbolMerger only_empty({nullptr, &empty_feed, nullptr});
  EXPECT_EQ(only_empty.ActiveFeeds(), 0u);
  EXPECT_FALSE(only_empty.Next(&event));
  EXPECT_TRUE(only_empty.LastError().empty());
  EXPECT_EQ(only_empty.SkippedLines(), 0u);
  only_empty.Reset();
  EXPECT_FALSE(only_empty.Next(&event));
  EXPECT_TRUE(only_empty.LastError().empty());

  MultiSymbolMerger null_only(std::vector<IDataFeed*>{nullptr, nullptr});
  EXPECT_EQ(null_only.ActiveFeeds(), 0u);
  EXPECT_FALSE(null_only.Next(&event));
  EXPECT_TRUE(null_only.LastError().empty());
  EXPECT_EQ(null_only.SkippedLines(), 0u);

  MemoryFeed single({MakeTick(7, 10), MakeTick(7, 20), MakeTick(7, 20)});
  MultiSymbolMerger single_merger({&single});
  const std::vector<Event> single_events = CollectEvents(single_merger);
  ASSERT_EQ(single_events.size(), 3u);
  EXPECT_EQ(single_events[2].seq, 2u);
  EXPECT_EQ(TickOf(single_events[2]).symbol, 7u);
  EXPECT_EQ(single_merger.ActiveFeeds(), 0u);
  EXPECT_FALSE(single_merger.Next(&event));
  EXPECT_TRUE(single_merger.LastError().empty());

  MemoryFeed empty1({});
  MemoryFeed a({MakeTick(1, 100), MakeTick(1, 300)});
  MemoryFeed b({MakeTick(2, 200)});
  MemoryFeed empty2({});
  a.SetSkippedForTest(3);
  b.SetSkippedForTest(4);
  empty2.SetSkippedForTest(5);
  MultiSymbolMerger mixed(
      {nullptr, &empty1, &a, nullptr, &b, &empty2});
  EXPECT_EQ(mixed.SkippedLines(), 12u);
  EXPECT_EQ(mixed.ActiveFeeds(), 2u);
  const std::vector<Event> events = CollectEvents(mixed);
  ASSERT_EQ(events.size(), 3u);
  std::vector<SymbolId> symbols;
  for (const Event& e : events) {
    symbols.push_back(TickOf(e).symbol);
  }
  EXPECT_EQ(symbols, (std::vector<SymbolId>{1, 2, 1}));
  EXPECT_EQ(events[0].seq, 0u);
  EXPECT_EQ(events[1].seq, 1u);
  EXPECT_EQ(events[2].seq, 2u);
  EXPECT_FALSE(mixed.Next(&event));
  EXPECT_TRUE(mixed.LastError().empty());

  MemoryFeed null_safe({MakeTick(1, 1), MakeTick(1, 2)});
  MultiSymbolMerger safe_merger({&null_safe});
  EXPECT_FALSE(safe_merger.Next(nullptr));
  EXPECT_EQ(safe_merger.ActiveFeeds(), 1u);
  EXPECT_TRUE(safe_merger.Next(&event));
  EXPECT_EQ(event.ts_ns, 1u);
}

TEST(MultiSymbolMergerTest, DetectsPerFeedTimestampRegression) {
  MemoryFeed regressing({MakeTick(1, 100), MakeTick(1, 50)});
  MemoryFeed healthy({MakeTick(2, 100), MakeTick(2, 200)});
  MultiSymbolMerger merger({&regressing, &healthy});
  const std::vector<Event> delivered = CollectEvents(merger);
  EXPECT_EQ(delivered.size(), 1u);
  EXPECT_EQ(delivered[0].ts_ns, 100u);
  EXPECT_FALSE(merger.LastError().empty());
  EXPECT_NE(merger.LastError().find("non-monotonic"), std::string::npos);
  EXPECT_EQ(merger.ActiveFeeds(), 0u);
  Event event{};
  EXPECT_FALSE(merger.Next(&event));

  merger.Reset();
  EXPECT_TRUE(merger.LastError().empty());
  EXPECT_EQ(merger.ActiveFeeds(), 2u);
  const std::vector<Event> replay = CollectEvents(merger);
  EXPECT_EQ(replay.size(), 1u);
  EXPECT_FALSE(merger.LastError().empty());

  MemoryFeed equal_then_regress(
      {MakeTick(3, 100), MakeTick(3, 100), MakeTick(3, 99)});
  MultiSymbolMerger strict_merger({&equal_then_regress});
  const std::vector<Event> equal_delivered = CollectEvents(strict_merger);
  EXPECT_EQ(equal_delivered.size(), 2u);
  EXPECT_EQ(equal_delivered[0].ts_ns, 100u);
  EXPECT_EQ(equal_delivered[1].ts_ns, 100u);
  EXPECT_FALSE(strict_merger.LastError().empty());
}

TEST(MultiSymbolMergerTest, PropagatesUnderlyingFeedErrors) {
  MemoryFeed failing({MakeTick(1, 100)});
  failing.FailAt(0, "fatal read error");
  MultiSymbolMerger immediate({&failing});
  Event event{};
  EXPECT_FALSE(immediate.Next(&event));
  EXPECT_NE(immediate.LastError().find("fatal read error"),
            std::string::npos);
  EXPECT_EQ(immediate.ActiveFeeds(), 0u);
  EXPECT_FALSE(immediate.Next(&event));

  MemoryFeed late_fail({MakeTick(1, 100), MakeTick(1, 200)});
  late_fail.FailAt(1, "mid-stream corruption");
  MemoryFeed other({MakeTick(2, 100), MakeTick(2, 300)});
  MultiSymbolMerger late({&late_fail, &other});
  const std::vector<Event> delivered = CollectEvents(late);
  EXPECT_EQ(delivered.size(), 1u);
  EXPECT_EQ(delivered[0].ts_ns, 100u);
  EXPECT_NE(late.LastError().find("mid-stream corruption"),
            std::string::npos);
  EXPECT_EQ(late.ActiveFeeds(), 0u);
  EXPECT_FALSE(late.Next(&event));

  late.Reset();
  EXPECT_TRUE(late.LastError().empty());
  EXPECT_EQ(late.ActiveFeeds(), 2u);
}

TEST(MultiSymbolMergerTest, ResetProducesBitForBitIdenticalPass) {
  MemoryFeed f0({MakeTick(1, 100), MakeTick(1, 100), MakeTick(1, 300)});
  MemoryFeed f1({MakeTick(2, 100), MakeTick(2, 200), MakeTick(2, 200)});
  MemoryFeed f2({MakeTick(3, 50), MakeTick(3, 300)});
  MultiSymbolMerger merger({&f0, &f1, &f2});
  const std::vector<Event> pass1 = CollectEvents(merger);
  ASSERT_FALSE(pass1.empty());
  EXPECT_TRUE(merger.LastError().empty());

  merger.Reset();
  EXPECT_TRUE(merger.LastError().empty());
  EXPECT_EQ(merger.ActiveFeeds(), 3u);
  const std::vector<Event> pass2 = CollectEvents(merger);
  ASSERT_EQ(pass1.size(), pass2.size());
  for (std::size_t i = 0; i < pass1.size(); ++i) {
    EXPECT_TRUE(SameEvent(pass1[i], pass2[i])) << "index " << i;
  }
  EXPECT_TRUE(merger.LastError().empty());
}

// --- ImmutableMarketDataset -------------------------------------------------

TEST(ImmutableMarketDatasetTest, MaterializeErrorHandling) {
  MemoryFeed feed({MakeTick(1, 100), MakeTick(1, 200)});
  std::string error = "stale";
  EXPECT_FALSE(ImmutableMarketDataset::Materialize(feed, nullptr, &error));
  EXPECT_FALSE(error.empty());
  EXPECT_FALSE(ImmutableMarketDataset::Materialize(feed, nullptr));

  ImmutableMarketDataset dataset;
  MemoryFeed ok_feed({MakeTick(1, 100), MakeTick(2, 100), MakeTick(3, 250)});
  error = "stale";
  ASSERT_TRUE(
      ImmutableMarketDataset::Materialize(ok_feed, &dataset, &error, 16));
  EXPECT_TRUE(error.empty());
  ASSERT_EQ(dataset.Size(), 3u);
  EXPECT_FALSE(dataset.Empty());
  EXPECT_EQ(dataset[0].seq, 0u);
  EXPECT_EQ(dataset[1].seq, 1u);
  EXPECT_EQ(dataset[2].seq, 2u);
  EXPECT_EQ(dataset.FirstTsNs(), 100u);
  EXPECT_EQ(dataset.LastTsNs(), 250u);

  MemoryFeed failing({MakeTick(1, 10), MakeTick(1, 20)});
  failing.FailAt(1, "corrupt input");
  ImmutableMarketDataset failed_out;
  error.clear();
  EXPECT_FALSE(
      ImmutableMarketDataset::Materialize(failing, &failed_out, &error));
  EXPECT_NE(error.find("corrupt input"), std::string::npos);
  EXPECT_EQ(failed_out.Size(), 0u);

  MemoryFeed regressing({MakeTick(1, 100), MakeTick(1, 99)});
  ImmutableMarketDataset regressed_out;
  error.clear();
  EXPECT_FALSE(ImmutableMarketDataset::Materialize(regressing, &regressed_out,
                                                   &error));
  EXPECT_FALSE(error.empty());
  EXPECT_TRUE(regressed_out.Empty());
  EXPECT_EQ(regressed_out.Size(), 0u);
  EXPECT_EQ(regressed_out.FirstTsNs(), 0u);
  EXPECT_EQ(regressed_out.LastTsNs(), 0u);
}

TEST(ImmutableMarketDatasetTest, ZeroCopyViewsBoundsChecksAndFeeds) {
  MemoryFeed source({MakeTick(1, 10), MakeTick(2, 20), MakeTick(3, 30)});
  ImmutableMarketDataset dataset;
  ASSERT_TRUE(ImmutableMarketDataset::Materialize(source, &dataset));
  EXPECT_FALSE(dataset.Empty());

  const std::span<const Event> span = dataset.Events();
  ASSERT_EQ(span.size(), dataset.Size());
  EXPECT_EQ(span.data(), &dataset[0]);
  EXPECT_EQ(span.data(), dataset.begin());
  EXPECT_EQ(span.size(), dataset.Size());
  EXPECT_EQ(dataset.end() - dataset.begin(),
            static_cast<std::ptrdiff_t>(dataset.Size()));
  std::size_t span_index = 0;
  for (const Event& event : span) {
    EXPECT_EQ(&event, &dataset[span_index]);
    ++span_index;
  }
  EXPECT_EQ(span_index, 3u);

  std::size_t index = 0;
  for (const Event& event : dataset) {
    EXPECT_EQ(event.ts_ns, dataset[index].ts_ns);
    ++index;
  }
  EXPECT_EQ(index, 3u);

  EXPECT_EQ(&dataset.At(0), &dataset[0]);
  EXPECT_EQ(&dataset.At(2), &dataset[2]);
  EXPECT_THROW(dataset.At(3), std::out_of_range);
  EXPECT_THROW(dataset.At(100), std::out_of_range);

  ImmutableDatasetFeed cursor_a = dataset.CreateFeed();
  ImmutableDatasetFeed cursor_b = dataset.CreateFeed();
  Event event{};
  EXPECT_FALSE(cursor_a.Next(nullptr));
  EXPECT_TRUE(cursor_a.Next(&event));
  EXPECT_EQ(event.ts_ns, 10u);
  EXPECT_TRUE(cursor_b.Next(&event));
  EXPECT_EQ(event.ts_ns, 10u);
  EXPECT_TRUE(cursor_a.Next(&event));
  EXPECT_EQ(event.ts_ns, 20u);
  cursor_a.Reset();
  EXPECT_TRUE(cursor_a.Next(&event));
  EXPECT_EQ(event.ts_ns, 10u);
  EXPECT_TRUE(cursor_a.LastError().empty());
  EXPECT_EQ(cursor_a.SkippedLines(), 0u);

  std::vector<Event> raw{MakeTick(1, 10), MakeTick(2, 10)};
  raw[0].seq = 77;
  raw[1].seq = 99;
  ImmutableMarketDataset normalized(std::move(raw));
  ASSERT_EQ(normalized.Size(), 2u);
  EXPECT_EQ(normalized[0].seq, 0u);
  EXPECT_EQ(normalized[1].seq, 1u);

  std::vector<Event> bad{MakeTick(1, 10), MakeTick(2, 5)};
  EXPECT_THROW(static_cast<void>(ImmutableMarketDataset(std::move(bad))),
               std::invalid_argument);

  ImmutableMarketDataset from_events;
  std::string error = "stale";
  std::vector<Event> raw2{MakeTick(4, 1), MakeTick(5, 2)};
  raw2[0].seq = 42;
  ASSERT_TRUE(ImmutableMarketDataset::FromEvents(std::move(raw2),
                                                 &from_events, &error));
  EXPECT_TRUE(error.empty());
  ASSERT_EQ(from_events.Size(), 2u);
  EXPECT_EQ(from_events[0].seq, 0u);
  EXPECT_EQ(from_events[1].seq, 1u);

  ImmutableMarketDataset untouched;
  EXPECT_FALSE(ImmutableMarketDataset::FromEvents(
      std::vector<Event>{MakeTick(1, 5), MakeTick(1, 1)}, &untouched, &error));
  EXPECT_FALSE(error.empty());
  EXPECT_TRUE(untouched.Empty());
  EXPECT_FALSE(ImmutableMarketDataset::FromEvents(std::vector<Event>{},
                                                  nullptr, &error));
  EXPECT_FALSE(error.empty());

  ImmutableMarketDataset empty;
  EXPECT_TRUE(empty.Empty());
  EXPECT_EQ(empty.Size(), 0u);
  EXPECT_EQ(empty.FirstTsNs(), 0u);
  EXPECT_EQ(empty.LastTsNs(), 0u);
  EXPECT_TRUE(empty.Events().empty());
  EXPECT_EQ(empty.begin(), empty.end());
  EXPECT_THROW(empty.At(0), std::out_of_range);
}

TEST(ImmutableMarketDatasetTest, ConcurrentReadOnlySharingAcrossFourWorkers) {
  constexpr std::size_t kSourceFeeds = 4;
  constexpr std::size_t kRecordsPerFeed = 2500;
  std::vector<std::unique_ptr<SyntheticTickFeed>> owned;
  owned.reserve(kSourceFeeds);
  std::vector<IDataFeed*> feeds;
  feeds.reserve(kSourceFeeds);
  for (std::size_t i = 0; i < kSourceFeeds; ++i) {
    owned.push_back(std::make_unique<SyntheticTickFeed>(
        static_cast<SymbolId>(i + 1), kRecordsPerFeed));
    feeds.push_back(owned.back().get());
  }
  MultiSymbolMerger merger(feeds);
  ImmutableMarketDataset dataset;
  ASSERT_TRUE(ImmutableMarketDataset::Materialize(merger, &dataset));
  ASSERT_EQ(dataset.Size(), kSourceFeeds * kRecordsPerFeed);
  EXPECT_EQ(merger.LastError(), "");

  std::size_t expected_count = 0;
  std::uint64_t expected_checksum = 0xcbf29ce484222325ULL;
  for (const Event& event : dataset) {
    ++expected_count;
    expected_checksum = ChecksumEvent(expected_checksum, event);
  }

  constexpr std::size_t kWorkers = 4;
  std::vector<std::size_t> counts(kWorkers, 0);
  std::vector<std::uint64_t> checksums(kWorkers, 0);
  std::vector<std::thread> workers;
  workers.reserve(kWorkers);
  for (std::size_t w = 0; w < kWorkers; ++w) {
    workers.emplace_back([&dataset, &counts, &checksums, w]() {
      ImmutableDatasetFeed cursor = dataset.CreateFeed();
      std::size_t count = 0;
      std::uint64_t checksum = 0xcbf29ce484222325ULL;
      TimestampNs prev_ts = 0;
      bool valid = true;
      Event event{};
      while (cursor.Next(&event)) {
        if (count > 0 && event.ts_ns < prev_ts) {
          valid = false;
        }
        prev_ts = event.ts_ns;
        if (event.seq != count) {
          valid = false;
        }
        checksum = ChecksumEvent(checksum, event);
        ++count;
      }
      counts[w] = valid ? count : 0;
      checksums[w] = checksum;
    });
  }
  for (std::thread& worker : workers) {
    worker.join();
  }

  for (std::size_t w = 0; w < kWorkers; ++w) {
    EXPECT_EQ(counts[w], expected_count);
    EXPECT_EQ(counts[w], dataset.Size());
    EXPECT_EQ(checksums[w], expected_checksum);
  }
}

}  // namespace
