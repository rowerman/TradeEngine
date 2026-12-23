#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

#include <gtest/gtest.h>

#include "event_bus/replayer.h"
#include "event_bus/shm_channel.h"
#include "matchcore/book/order_book.h"

namespace {

using Record = event_bus::SequencedOrderCommand;

std::string UniqueName() {
  static std::atomic<std::uint64_t> counter{0};
  return "/tradeengine-replay-" + std::to_string(getpid()) + "-" +
         std::to_string(counter.fetch_add(1));
}

class TemporaryJournal final {
 public:
  explicit TemporaryJournal(std::uint64_t capacity) {
    const auto layout = event_bus::ShmJournalLayout::Create(
        event_bus::kShmSlotSize<Record>, capacity);
    EXPECT_TRUE(layout.has_value());
    if (layout.has_value()) {
      journal_ =
          event_bus::ShmJournal::Create(name_, *layout);
    }
    EXPECT_NE(journal_, nullptr);
  }

  ~TemporaryJournal() {
    journal_.reset();
    static_cast<void>(event_bus::ShmJournal::Unlink(name_));
  }

  TemporaryJournal(const TemporaryJournal&) = delete;
  TemporaryJournal& operator=(const TemporaryJournal&) = delete;

  [[nodiscard]] event_bus::ShmJournal& get() {
    return *journal_;
  }

 private:
  std::string name_{UniqueName()};
  std::unique_ptr<event_bus::ShmJournal> journal_;
};

trading::OrderCommand MakeCommand(
    trading::SeqNum seq_num, trading::OrderId order_id,
    trading::SymbolId symbol_id, trading::Side side,
    trading::Price price, trading::Qty qty,
    trading::CmdType cmd_type = trading::CmdType::kNewOrder) {
  trading::OrderCommand command;
  command.req_id = seq_num;
  command.cmd_type = cmd_type;
  command.side = side;
  command.order_type = trading::OrderType::kLimit;
  command.symbol_id = symbol_id;
  command.order_id = order_id;
  command.account_id = 10;
  command.price = price;
  command.qty = qty;
  command.timestamp_ns = seq_num * 10;
  command.meta.seq_no = seq_num;
  return command;
}

bool Append(event_bus::ShmPublisher<Record>& publisher,
            trading::OrderCommand command,
            trading::SeqNum seq_num) {
  return publisher.TryPush({
      .command = command,
      .seq_num = seq_num,
  });
}

template <std::size_t Capacity>
std::unique_ptr<matchcore::OrderBook<Capacity>> MakeBook(
    trading::SymbolId symbol_id) {
  return std::make_unique<matchcore::OrderBook<Capacity>>(symbol_id);
}

template <std::size_t Capacity>
class OutputMutatingEngine final : public event_bus::ReplayEngine {
 public:
  OutputMutatingEngine()
      : delegate_(MakeBook<Capacity>) {}

  [[nodiscard]] std::string_view name() const noexcept override {
    return "mutating";
  }

  bool Apply(const Record& record, event_bus::ReplayStep& step,
             std::string& error) override {
    if (!delegate_.Apply(record, step, error)) {
      return false;
    }
    if (record.seq_num != mutate_sequence_) {
      return true;
    }
    for (event_bus::ReplayOutput& output : step.outputs) {
      auto* match = std::get_if<trading::MatchEvent>(&output);
      if (match == nullptr) {
        continue;
      }
      auto* trade = std::get_if<trading::TradeEvent>(match);
      if (trade != nullptr) {
        ++trade->exec_price;
        return true;
      }
    }
    return true;
  }

  bool CaptureSnapshot(event_bus::ReplaySnapshot& snapshot,
                       std::string& error) const override {
    if (!delegate_.CaptureSnapshot(snapshot, error)) {
      return false;
    }
    if (mutate_snapshot_ && !snapshot.entries.empty()) {
      ++snapshot.entries.back().total_qty;
    }
    return true;
  }

  void MutateTradeAt(trading::SeqNum seq_num) {
    mutate_sequence_ = seq_num;
    mutate_snapshot_ = false;
  }

  void MutateSnapshot() {
    mutate_sequence_ = 0;
    mutate_snapshot_ = true;
  }

 private:
  event_bus::BookReplayEngine<
      matchcore::OrderBook<Capacity>>
      delegate_;
  trading::SeqNum mutate_sequence_{0};
  bool mutate_snapshot_{false};
};

TEST(DeterministicReplayerTest,
     ReplaysOneMillionCommandsTwiceWithIdenticalOutputs) {
  constexpr std::uint64_t kCommandCount = 1'000'000;
  constexpr trading::SymbolId kResidualSymbol = 9;
  TemporaryJournal temporary(1ULL << 20);
  event_bus::ShmPublisher<Record> publisher(temporary.get());
  ASSERT_TRUE(publisher.valid());

  for (std::uint64_t seq_num = 1;
       seq_num < kCommandCount - 1; ++seq_num) {
    const std::uint64_t pair = (seq_num - 1) / 2;
    const trading::SymbolId symbol_id =
        static_cast<trading::SymbolId>(1 + pair % 4);
    const trading::Price price =
        10'000 + static_cast<trading::Price>(symbol_id * 100);
    const trading::Qty qty =
        static_cast<trading::Qty>(1 + pair % 9);
    const trading::Side side =
        (seq_num & 1U) != 0 ? trading::Side::kSell
                            : trading::Side::kBuy;
    const trading::OrderCommand command =
        MakeCommand(seq_num, seq_num, symbol_id, side, price, qty);
    ASSERT_TRUE(Append(publisher, command, seq_num));
  }

  ASSERT_TRUE(Append(
      publisher,
      MakeCommand(kCommandCount - 1, kCommandCount - 1,
                  kResidualSymbol, trading::Side::kSell,
                  10'200, 10),
      kCommandCount - 1));
  ASSERT_TRUE(Append(
      publisher,
      MakeCommand(kCommandCount, kCommandCount,
                  kResidualSymbol, trading::Side::kBuy,
                  9'900, 7),
      kCommandCount));

  const auto replay_once = [&]() {
    event_bus::BookReplayEngine<
        matchcore::OrderBook<16>>
        engine(MakeBook<16>);
    const event_bus::DeterministicReplayer replayer;
    return replayer.Replay(engine, temporary.get());
  };

  const event_bus::ReplayResult first = replay_once();
  const event_bus::ReplayResult second = replay_once();
  ASSERT_TRUE(first.ok()) << first.error;
  ASSERT_TRUE(second.ok()) << second.error;
  EXPECT_EQ(first.records, kCommandCount);
  EXPECT_EQ(second.records, kCommandCount);
  EXPECT_EQ(first.first_sequence, 1U);
  EXPECT_EQ(first.last_sequence, kCommandCount);
  EXPECT_EQ(first.outputs, second.outputs);
  EXPECT_EQ(first.input_hash, second.input_hash);
  EXPECT_EQ(first.output_hash, second.output_hash);
  EXPECT_EQ(first.snapshot_hash, second.snapshot_hash);
  EXPECT_GT(first.outputs, kCommandCount);
}

TEST(DeterministicReplayerTest,
     ReplaysCancelAndRejectEventsWithoutChangingTheFinalBook) {
  TemporaryJournal temporary(8);
  event_bus::ShmPublisher<Record> publisher(temporary.get());
  ASSERT_TRUE(Append(
      publisher,
      MakeCommand(1, 10, 1, trading::Side::kSell, 100, 5),
      1));
  ASSERT_TRUE(Append(
      publisher,
      MakeCommand(2, 10, 1, trading::Side::kSell, 100, 0,
                  trading::CmdType::kCancelOrder),
      2));
  ASSERT_TRUE(Append(
      publisher,
      MakeCommand(3, 99, 1, trading::Side::kSell, 100, 0,
                  trading::CmdType::kCancelOrder),
      3));

  using Book = matchcore::OrderBook<8>;
  event_bus::BookReplayEngine<Book> primary(MakeBook<8>);
  event_bus::BookReplayEngine<Book> shadow(MakeBook<8>);
  const event_bus::DeterministicReplayer replayer;
  const event_bus::ReplayResult result =
      replayer.ReplayShadow(primary, shadow, temporary.get());
  ASSERT_TRUE(result.ok()) << result.error;
  EXPECT_EQ(result.records, 3U);
  EXPECT_EQ(result.outputs, 5U);

  event_bus::ReplaySnapshot snapshot;
  std::string error;
  ASSERT_TRUE(primary.CaptureSnapshot(snapshot, error));
  EXPECT_TRUE(snapshot.entries.empty());
}

TEST(DeterministicReplayerTest,
     DetectsSequenceGapsOutOfOrderWindowsAndTruncation) {
  TemporaryJournal gap_journal(4);
  event_bus::ShmPublisher<Record> gap_publisher(
      gap_journal.get());
  ASSERT_TRUE(Append(
      gap_publisher,
      MakeCommand(1, 1, 1, trading::Side::kBuy, 100, 1), 1));
  ASSERT_TRUE(Append(
      gap_publisher,
      MakeCommand(3, 3, 1, trading::Side::kBuy, 100, 1), 3));

  event_bus::BookReplayEngine<
      matchcore::OrderBook<8>>
      gap_engine(MakeBook<8>);
  const event_bus::DeterministicReplayer replayer;
  const event_bus::ReplayResult gap =
      replayer.Replay(gap_engine, gap_journal.get());
  EXPECT_EQ(gap.status, event_bus::ReplayStatus::kSequenceGap);
  EXPECT_EQ(gap.records, 1U);
  EXPECT_EQ(gap.mismatch_sequence, 3U);

  TemporaryJournal order_journal(2);
  event_bus::ShmPublisher<Record> order_publisher(
      order_journal.get());
  ASSERT_TRUE(Append(
      order_publisher,
      MakeCommand(2, 2, 1, trading::Side::kBuy, 100, 1), 2));
  ASSERT_TRUE(Append(
      order_publisher,
      MakeCommand(1, 1, 1, trading::Side::kBuy, 100, 1), 1));

  event_bus::BookReplayEngine<
      matchcore::OrderBook<8>>
      order_engine(MakeBook<8>);
  const event_bus::ReplayResult out_of_order =
      replayer.Replay(order_engine, order_journal.get());
  EXPECT_EQ(out_of_order.status,
            event_bus::ReplayStatus::kSequenceOutOfOrder);
  EXPECT_EQ(out_of_order.records, 1U);
  EXPECT_EQ(out_of_order.mismatch_sequence, 1U);

  TemporaryJournal overrun_journal(4);
  event_bus::ShmPublisher<Record> overrun_publisher(
      overrun_journal.get());
  for (std::uint64_t seq_num = 1; seq_num <= 6; ++seq_num) {
    ASSERT_TRUE(Append(
        overrun_publisher,
        MakeCommand(seq_num, seq_num, 1, trading::Side::kBuy,
                    100, 1),
        seq_num));
  }

  event_bus::BookReplayEngine<
      matchcore::OrderBook<8>>
      overrun_engine(MakeBook<8>);
  const event_bus::DeterministicReplayer expected_first(
      {.expected_first_sequence = 1});
  const event_bus::ReplayResult overrun =
      expected_first.Replay(overrun_engine,
                            overrun_journal.get());
  EXPECT_EQ(overrun.status, event_bus::ReplayStatus::kOverrun);
  EXPECT_EQ(overrun.records, 0U);

  event_bus::BookReplayEngine<
      matchcore::OrderBook<8>>
      bounded_engine(MakeBook<8>);
  const event_bus::DeterministicReplayer bounded(
      {.expected_first_sequence = 3, .max_records = 2});
  const event_bus::ReplayResult partial =
      bounded.Replay(bounded_engine, overrun_journal.get());
  ASSERT_TRUE(partial.ok()) << partial.error;
  EXPECT_EQ(partial.first_sequence, 3U);
  EXPECT_EQ(partial.last_sequence, 4U);
  EXPECT_EQ(partial.records, 2U);
  EXPECT_TRUE(partial.truncated);
}

TEST(DeterministicReplayerTest,
     ValidatesStorageSequenceWhenRequested) {
  TemporaryJournal temporary(4);
  event_bus::ShmPublisher<Record> publisher(temporary.get());
  ASSERT_TRUE(Append(
      publisher,
      MakeCommand(100, 10, 1, trading::Side::kBuy, 100, 1),
      100));

  event_bus::BookReplayEngine<
      matchcore::OrderBook<8>>
      engine(MakeBook<8>);
  const event_bus::DeterministicReplayer replayer(
      {.validate_storage_sequence = true});
  const event_bus::ReplayResult result =
      replayer.Replay(engine, temporary.get());
  EXPECT_EQ(result.status,
            event_bus::ReplayStatus::kStorageSequenceMismatch);
  EXPECT_EQ(result.records, 0U);
  EXPECT_EQ(result.mismatch_sequence, 100U);
}

TEST(DeterministicReplayerTest,
     ReportsTheFirstDifferingOutputField) {
  TemporaryJournal temporary(8);
  event_bus::ShmPublisher<Record> publisher(temporary.get());
  ASSERT_TRUE(Append(
      publisher,
      MakeCommand(1, 1, 1, trading::Side::kSell, 100, 5), 1));
  ASSERT_TRUE(Append(
      publisher,
      MakeCommand(2, 2, 1, trading::Side::kBuy, 100, 5), 2));

  using Book = matchcore::OrderBook<8>;
  event_bus::BookReplayEngine<Book> primary(MakeBook<8>);
  OutputMutatingEngine<8> shadow;
  shadow.MutateTradeAt(2);
  const event_bus::DeterministicReplayer replayer;
  const event_bus::ReplayResult result =
      replayer.ReplayShadow(primary, shadow, temporary.get());
  EXPECT_EQ(result.status,
            event_bus::ReplayStatus::kOutputMismatch);
  EXPECT_EQ(result.mismatch_kind,
            event_bus::ReplayMismatchKind::kOutput);
  EXPECT_EQ(result.mismatch_sequence, 2U);
  EXPECT_EQ(result.mismatch_output_index, 2U);
}

TEST(DeterministicReplayerTest,
     ReportsFinalSnapshotDifferences) {
  TemporaryJournal temporary(8);
  event_bus::ShmPublisher<Record> publisher(temporary.get());
  ASSERT_TRUE(Append(
      publisher,
      MakeCommand(1, 1, 1, trading::Side::kBuy, 100, 5), 1));

  using Book = matchcore::OrderBook<8>;
  event_bus::BookReplayEngine<Book> primary(MakeBook<8>);
  OutputMutatingEngine<8> shadow;
  shadow.MutateSnapshot();
  const event_bus::DeterministicReplayer replayer;
  const event_bus::ReplayResult result =
      replayer.ReplayShadow(primary, shadow, temporary.get());
  EXPECT_EQ(result.status,
            event_bus::ReplayStatus::kSnapshotMismatch);
  EXPECT_EQ(result.mismatch_kind,
            event_bus::ReplayMismatchKind::kSnapshot);
}

}  // namespace
