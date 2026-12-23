#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <optional>
#include <stop_token>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#include "matchcore/engine/matching_shard.h"
#include "matchcore/engine/sequencer.h"

namespace {

trading::OrderCommand MakeOrder(trading::SymbolId symbol_id,
                                trading::OrderId order_id,
                                trading::Side side,
                                trading::Price price,
                                trading::Qty qty) {
  return {
      .req_id = order_id,
      .cmd_type = trading::CmdType::kNewOrder,
      .side = side,
      .order_type = trading::OrderType::kLimit,
      .symbol_id = symbol_id,
      .order_id = order_id,
      .account_id = 1000 + order_id,
      .price = price,
      .qty = qty,
      .timestamp_ns = order_id,
  };
}

trading::OrderCommand MakeCancel(trading::SymbolId symbol_id,
                                 trading::OrderId order_id) {
  return {
      .req_id = 1'000'000 + order_id,
      .cmd_type = trading::CmdType::kCancelOrder,
      .symbol_id = symbol_id,
      .order_id = order_id,
      .account_id = 1000 + order_id,
      .timestamp_ns = 1'000'000 + order_id,
  };
}

class RecordingSnapshotSink final : public matchcore::SnapshotPersistenceSink {
 public:
  bool PublishJournal(trading::SymbolId, trading::SeqNum,
                      const trading::OrderCommand&) override {
    return true;
  }

  bool PublishSnapshot(const matchcore::SnapshotRequest&) override {
    ++view_calls;
    return true;
  }

  bool PublishSnapshotOwned(
      matchcore::OwnedSnapshotRequest request) override {
    ++owned_calls;
    std::vector<matchcore::OrderSnapshot> orders;
    for (auto& chunk : request.order_chunks) {
      max_chunk_size = std::max(max_chunk_size, chunk.size());
      orders.insert(orders.end(), chunk.begin(), chunk.end());
    }
    snapshots.push_back({
        .symbol_id = request.symbol_id,
        .snap_id = request.snap_id,
        .last_seq_num = request.last_seq_num,
        .last_feed_seq_num = request.last_feed_seq_num,
        .orders = std::move(orders),
    });
    return true;
  }

  struct Snapshot {
    trading::SymbolId symbol_id{0};
    std::uint64_t snap_id{0};
    trading::SeqNum last_seq_num{0};
    trading::SeqNum last_feed_seq_num{0};
    std::vector<matchcore::OrderSnapshot> orders;
  };

  std::vector<Snapshot> snapshots;
  std::size_t view_calls{0};
  std::size_t owned_calls{0};
  std::size_t max_chunk_size{0};
};

trading::SymbolId OutputSymbol(const matchcore::ShardOutput& output) {
  return std::visit(
      [](const auto& payload) {
        using Payload = std::decay_t<decltype(payload)>;
        if constexpr (std::is_same_v<Payload, trading::L2LevelDelta>) {
          return payload.symbol_id;
        } else {
          return std::visit(
              [](const auto& event) { return event.symbol_id; }, payload);
        }
      },
      output.payload);
}

TEST(SequencerTest, AssignsContiguousSequenceNumbersAndRoutesBySymbol) {
  matchcore::Sequencer<2, 8, 8> sequencer;

  ASSERT_TRUE(sequencer.Submit(MakeOrder(0, 1, trading::Side::kBuy, 100, 1)));
  ASSERT_TRUE(sequencer.Submit(MakeOrder(1, 2, trading::Side::kBuy, 100, 1)));
  ASSERT_TRUE(sequencer.Submit(MakeOrder(2, 3, trading::Side::kBuy, 100, 1)));
  ASSERT_TRUE(sequencer.Submit(MakeOrder(3, 4, trading::Side::kBuy, 100, 1)));

  EXPECT_EQ(sequencer.DispatchBatch(4), 4U);
  EXPECT_EQ(sequencer.last_dispatched_seq_num(), 4U);

  for (std::uint64_t expected_seq : {1ULL, 3ULL}) {
    matchcore::SequencedCommand command;
    auto& route = sequencer.ShardQueue(0);
    ASSERT_TRUE(route.TryPop(command));
    EXPECT_EQ(command.seq_num, expected_seq);
    EXPECT_EQ(command.command.order_id, expected_seq);
    EXPECT_EQ(command.command.symbol_id % 2, 0U);
  }
  for (std::uint64_t expected_seq : {2ULL, 4ULL}) {
    matchcore::SequencedCommand command;
    auto& route = sequencer.ShardQueue(1);
    ASSERT_TRUE(route.TryPop(command));
    EXPECT_EQ(command.seq_num, expected_seq);
    EXPECT_EQ(command.command.order_id, expected_seq);
    EXPECT_EQ(command.command.symbol_id % 2, 1U);
  }
}

TEST(SequencerTest, BroadcastsSessionChangesAndRoutesCallAuction) {
  matchcore::Sequencer<2, 8, 8> sequencer;

  ASSERT_TRUE(sequencer.Submit(
      MakeOrder(0, 1, trading::Side::kBuy, 100, 1)));
  ASSERT_TRUE(sequencer.SubmitSessionTransition(
      trading::SessionPhase::kOpeningAuction, 200));
  ASSERT_TRUE(sequencer.SubmitCallAuction(77, 5, 101, 300));
  ASSERT_TRUE(sequencer.Submit(
      MakeOrder(0, 2, trading::Side::kBuy, 102, 1)));
  ASSERT_EQ(sequencer.DispatchBatch(4), 4U);

  matchcore::SequencedCommand command;
  ASSERT_TRUE(sequencer.ShardQueue(0).TryPop(command));
  EXPECT_EQ(command.kind, matchcore::SequencerCommandKind::kOrder);
  EXPECT_EQ(command.seq_num, 1U);
  ASSERT_TRUE(sequencer.ShardQueue(0).TryPop(command));
  EXPECT_EQ(command.kind,
            matchcore::SequencerCommandKind::kSessionTransition);
  EXPECT_EQ(command.seq_num, 2U);
  EXPECT_EQ(command.command.meta.session_phase,
            static_cast<std::uint8_t>(
                trading::SessionPhase::kOpeningAuction));
  ASSERT_TRUE(sequencer.ShardQueue(0).TryPop(command));
  EXPECT_EQ(command.kind, matchcore::SequencerCommandKind::kOrder);
  EXPECT_EQ(command.seq_num, 4U);

  ASSERT_TRUE(sequencer.ShardQueue(1).TryPop(command));
  EXPECT_EQ(command.kind,
            matchcore::SequencerCommandKind::kSessionTransition);
  EXPECT_EQ(command.seq_num, 2U);
  ASSERT_TRUE(sequencer.ShardQueue(1).TryPop(command));
  EXPECT_EQ(command.kind,
            matchcore::SequencerCommandKind::kCallAuction);
  EXPECT_EQ(command.seq_num, 3U);
  EXPECT_EQ(command.command.req_id, 77U);
  EXPECT_EQ(command.command.symbol_id, 5U);
  EXPECT_EQ(command.command.price, 101);
}

TEST(SequencerTest, AppliesBackpressureWithoutDroppingCommands) {
  matchcore::Sequencer<1, 4, 2> sequencer(
      1, trading::SpinWaitPolicy::kPinnedBusyWait);
  const auto first = MakeOrder(0, 1, trading::Side::kBuy, 100, 1);
  const auto second = MakeOrder(0, 2, trading::Side::kBuy, 100, 1);
  ASSERT_TRUE(sequencer.Submit(first));
  ASSERT_TRUE(sequencer.Submit(second));

  std::jthread dispatcher(
      [&] { EXPECT_EQ(sequencer.DispatchBatch(2), 2U); });
  while (sequencer.last_dispatched_seq_num() < 1) {
    std::this_thread::yield();
  }

  matchcore::SequencedCommand command;
  ASSERT_TRUE(sequencer.ShardQueue(0).TryPop(command));
  EXPECT_EQ(command.seq_num, 1U);
  dispatcher.join();

  ASSERT_TRUE(sequencer.ShardQueue(0).TryPop(command));
  EXPECT_EQ(command.seq_num, 2U);
}

TEST(MatchingShardTest, AppliesPinnedBackpressureWhenOutputIsFull) {
  matchcore::Sequencer<1, 4, 4> sequencer(
      1, trading::SpinWaitPolicy::kPinnedBusyWait);
  matchcore::MatchingShard<16, 4, 2> shard(
      sequencer.ShardQueue(0), trading::SpinWaitPolicy::kPinnedBusyWait);
  shard.RegisterSymbol(0);

  ASSERT_TRUE(sequencer.Submit(
      MakeOrder(0, 1, trading::Side::kBuy, 100, 1)));
  ASSERT_EQ(sequencer.DispatchBatch(1), 1U);

  std::atomic<bool> finished{false};
  std::jthread processor([&] {
    EXPECT_TRUE(shard.ProcessOne());
    finished.store(true, std::memory_order_release);
  });

  std::size_t output_count = 0;
  matchcore::ShardOutput output;
  while (!finished.load(std::memory_order_acquire)) {
    while (shard.TryPopOutput(output)) {
      ++output_count;
    }
  }
  while (shard.TryPopOutput(output)) {
    ++output_count;
  }
  processor.join();

  EXPECT_EQ(output_count, 2U);
  EXPECT_EQ(shard.processed_count(), 1U);
}

TEST(MatchingShardTest, KeepsPerSymbolBooksAndOutputOrder) {
  matchcore::Sequencer<2, 8, 8> sequencer;
  matchcore::MatchingShard<64, 8, 64> shard(sequencer.ShardQueue(0));
  const std::array<trading::SymbolId, 2> symbols{0, 2};
  shard.RegisterSymbols(symbols);

  ASSERT_TRUE(sequencer.Submit(MakeOrder(0, 1, trading::Side::kSell, 100, 10)));
  ASSERT_TRUE(sequencer.Submit(MakeOrder(2, 2, trading::Side::kSell, 100, 20)));
  ASSERT_TRUE(sequencer.Submit(MakeOrder(0, 3, trading::Side::kBuy, 100, 10)));
  ASSERT_TRUE(sequencer.Submit(MakeOrder(2, 4, trading::Side::kBuy, 100, 20)));
  ASSERT_EQ(sequencer.DispatchBatch(4), 4U);
  ASSERT_EQ(shard.ProcessAvailable(4), 4U);

  const auto* first_book = shard.FindBook(0);
  const auto* second_book = shard.FindBook(2);
  ASSERT_NE(first_book, nullptr);
  ASSERT_NE(second_book, nullptr);
  EXPECT_EQ(first_book->ActiveOrderCount(), 0U);
  EXPECT_EQ(second_book->ActiveOrderCount(), 0U);
  EXPECT_EQ(first_book->LevelQuantity(trading::Side::kSell, 100), 0);
  EXPECT_EQ(second_book->LevelQuantity(trading::Side::kSell, 100), 0);

  std::vector<matchcore::ShardOutput> outputs;
  matchcore::ShardOutput output;
  while (shard.TryPopOutput(output)) {
    outputs.push_back(output);
  }
  ASSERT_EQ(outputs.size(), 10U);

  EXPECT_EQ(OutputSymbol(outputs[0]), 0U);
  EXPECT_TRUE(std::holds_alternative<trading::MatchEvent>(outputs[0].payload));
  EXPECT_EQ(OutputSymbol(outputs[1]), 0U);
  EXPECT_TRUE(std::holds_alternative<trading::L2LevelDelta>(
      outputs[1].payload));
  EXPECT_EQ(OutputSymbol(outputs[6]), 0U);
  EXPECT_TRUE(std::holds_alternative<trading::TradeEvent>(
      std::get<trading::MatchEvent>(outputs[6].payload)));
  EXPECT_EQ(OutputSymbol(outputs[9]), 2U);
  EXPECT_TRUE(std::holds_alternative<trading::TradeEvent>(
      std::get<trading::MatchEvent>(outputs[9].payload)));
}

TEST(MatchingShardTest, PassesGlobalSequenceNumbersIntoOrderState) {
  matchcore::Sequencer<1, 4, 4> sequencer;
  matchcore::MatchingShard<16, 4, 16> shard(sequencer.ShardQueue(0));
  shard.RegisterSymbol(0);

  ASSERT_TRUE(sequencer.Submit(MakeOrder(0, 10, trading::Side::kBuy, 100, 1)));
  ASSERT_TRUE(sequencer.Submit(MakeOrder(0, 20, trading::Side::kBuy, 101, 1)));
  ASSERT_EQ(sequencer.DispatchBatch(2), 2U);
  ASSERT_EQ(shard.ProcessAvailable(2), 2U);

  const auto* book = shard.FindBook(0);
  ASSERT_NE(book, nullptr);
  EXPECT_EQ(book->OrderSequence(10), 1U);
  EXPECT_EQ(book->OrderSequence(20), 2U);
}

TEST(MatchingShardTest, StagesThenExecutesCallAuctionBySessionPhase) {
  matchcore::Sequencer<1, 8, 8> sequencer;
  matchcore::MatchingShard<16, 8, 32> shard(
      sequencer.ShardQueue(0),
      trading::SpinWaitPolicy::kTiered,
      trading::SessionPhase::kPreOpen);
  shard.RegisterSymbol(7);
  std::optional<matchcore::CallAuctionResult> completed;
  shard.SetCallAuctionCompletionSink(
      [&completed](std::uint64_t control_id,
                   const matchcore::CallAuctionResult& result) {
        EXPECT_EQ(control_id, 99U);
        completed = result;
      });

  ASSERT_TRUE(sequencer.Submit(
      MakeOrder(7, 1, trading::Side::kBuy, 100, 10)));
  ASSERT_TRUE(sequencer.Submit(
      MakeOrder(7, 2, trading::Side::kSell, 100, 10)));
  ASSERT_EQ(sequencer.DispatchBatch(2), 2U);
  ASSERT_EQ(shard.ProcessAvailable(2), 2U);
  const auto* book = shard.FindBook(7);
  ASSERT_NE(book, nullptr);
  EXPECT_EQ(book->ActiveOrderCount(), 2U);

  ASSERT_TRUE(sequencer.SubmitSessionTransition(
      trading::SessionPhase::kOpeningAuction, 100));
  ASSERT_EQ(sequencer.DispatchBatch(1), 1U);
  ASSERT_EQ(shard.ProcessAvailable(1), 1U);
  ASSERT_TRUE(sequencer.SubmitCallAuction(99, 7, 100, 200));
  ASSERT_EQ(sequencer.DispatchBatch(1), 1U);
  ASSERT_EQ(shard.ProcessAvailable(1), 1U);

  ASSERT_TRUE(completed.has_value());
  EXPECT_EQ(completed->equilibrium_price, 100);
  EXPECT_EQ(completed->executed_qty, 10);
  EXPECT_EQ(book->ActiveOrderCount(), 0U);

  ASSERT_TRUE(sequencer.SubmitSessionTransition(
      trading::SessionPhase::kContinuous, 300));
  ASSERT_TRUE(sequencer.Submit(
      MakeOrder(7, 3, trading::Side::kBuy, 101, 5)));
  ASSERT_EQ(sequencer.DispatchBatch(2), 2U);
  ASSERT_EQ(shard.ProcessAvailable(2), 2U);
  EXPECT_EQ(book->ActiveOrderCount(), 1U);
  EXPECT_TRUE(book->ContainsOrder(3));
}

TEST(MatchingShardTest, ExportsSnapshotsInBoundedConsistentBatches) {
  constexpr trading::SymbolId kSymbol = 7;
  constexpr std::size_t kOrderCount = 600;
  matchcore::Sequencer<1, 64, 1024> sequencer;
  matchcore::MatchingShard<1024, 1024, 4096> shard(
      sequencer.ShardQueue(0));
  shard.RegisterSymbol(kSymbol);
  RecordingSnapshotSink sink;
  shard.EnablePersistence(sink, kOrderCount, [] { return 42U; });

  matchcore::ShardOutput output;
  for (std::size_t index = 1; index <= kOrderCount; ++index) {
    ASSERT_TRUE(sequencer.Submit(
        MakeOrder(kSymbol, index, trading::Side::kBuy, 100, 1)));
    ASSERT_EQ(sequencer.DispatchBatch(1), 1U);
    ASSERT_TRUE(shard.ProcessOne());
    while (shard.TryPopOutput(output)) {
    }
  }
  EXPECT_TRUE(sink.snapshots.empty());
  EXPECT_EQ(shard.latest_snapshot_id(kSymbol), 0U);

  ASSERT_TRUE(sequencer.Submit(
      MakeOrder(kSymbol, 601, trading::Side::kBuy, 99, 1)));
  ASSERT_EQ(sequencer.DispatchBatch(1), 1U);
  ASSERT_TRUE(shard.ProcessOne());
  while (shard.TryPopOutput(output)) {
  }

  ASSERT_TRUE(sequencer.Submit(MakeCancel(kSymbol, 1)));
  ASSERT_EQ(sequencer.DispatchBatch(1), 1U);
  ASSERT_TRUE(shard.ProcessOne());
  while (shard.TryPopOutput(output)) {
  }

  ASSERT_EQ(sink.owned_calls, 1U);
  EXPECT_EQ(sink.view_calls, 0U);
  ASSERT_EQ(sink.snapshots.size(), 1U);
  const auto& snapshot = sink.snapshots.front();
  EXPECT_EQ(snapshot.last_seq_num, kOrderCount);
  EXPECT_EQ(snapshot.last_feed_seq_num, 42U);
  EXPECT_EQ(snapshot.orders.size(), kOrderCount);
  EXPECT_LE(sink.max_chunk_size,
            matchcore::MatchingShard<1024>::kSnapshotOrdersPerStep);
  EXPECT_EQ(shard.latest_snapshot_id(kSymbol), 1U);
  EXPECT_TRUE(shard.FindBook(kSymbol)->ContainsOrder(601));
  EXPECT_FALSE(shard.FindBook(kSymbol)->ContainsOrder(1));
  const bool has_post_snapshot_order =
      std::any_of(snapshot.orders.begin(), snapshot.orders.end(),
                  [](const matchcore::OrderSnapshot& order) {
                    return order.order_id == 601;
                  });
  EXPECT_FALSE(has_post_snapshot_order);
}

TEST(MatchingShardTest, ProcessesOneMillionCommandsWithFourShards) {
  constexpr std::uint64_t kCommandCount = 1'000'000;
  constexpr std::size_t kShardCount = 4;
  constexpr std::size_t kSymbolCount = 8;
  constexpr std::uint64_t kCommandsPerShard = kCommandCount / kShardCount;
  constexpr std::uint64_t kOutputsPerShard = kCommandsPerShard * 5 / 2;

  matchcore::Sequencer<kShardCount, 8192, 1024> sequencer;
  using Shard = matchcore::MatchingShard<64, 1024, 4096>;
  std::array<std::unique_ptr<Shard>, kShardCount> shards;
  std::array<std::jthread, kShardCount> shard_threads;
  std::array<std::jthread, kShardCount> output_threads;
  std::array<std::atomic<std::uint64_t>, kShardCount> output_counts{};
  std::array<std::atomic<std::uint64_t>, kShardCount> last_output_sequences{};
  std::atomic<bool> output_failed{false};

  for (std::size_t shard_id = 0; shard_id < kShardCount; ++shard_id) {
    shards[shard_id] =
        std::make_unique<Shard>(sequencer.ShardQueue(shard_id));
    for (trading::SymbolId symbol_id = static_cast<trading::SymbolId>(shard_id);
         symbol_id < kSymbolCount;
         symbol_id += static_cast<trading::SymbolId>(kShardCount)) {
      shards[shard_id]->RegisterSymbol(symbol_id);
    }
  }

  for (std::size_t shard_id = 0; shard_id < kShardCount; ++shard_id) {
    shard_threads[shard_id] = std::jthread([&, shard_id](std::stop_token stop) {
      shards[shard_id]->Run(stop, 64);
    });

    output_threads[shard_id] = std::jthread([&, shard_id](std::stop_token stop) {
      matchcore::ShardOutput output;
      const auto consume = [&] {
        if (OutputSymbol(output) % kShardCount != shard_id ||
            output.seq_num <
                last_output_sequences[shard_id].load(
                    std::memory_order_relaxed)) {
          output_failed.store(true, std::memory_order_relaxed);
        }
        last_output_sequences[shard_id].store(output.seq_num,
                                              std::memory_order_relaxed);
        output_counts[shard_id].fetch_add(1, std::memory_order_relaxed);
      };
      while (!stop.stop_requested()) {
        while (shards[shard_id]->TryPopOutput(output)) {
          consume();
        }
        std::this_thread::yield();
      }
      while (shards[shard_id]->TryPopOutput(output)) {
        consume();
      }
    });
  }

  std::jthread sequencer_thread(
      [&](std::stop_token stop) { sequencer.Run(stop, 256); });

  for (std::uint64_t index = 0; index < kCommandCount; ++index) {
    const auto symbol_id = static_cast<trading::SymbolId>(
        index % kSymbolCount);
    const auto local_index = index / kSymbolCount;
    const trading::Side side =
        local_index % 2 == 0 ? trading::Side::kBuy : trading::Side::kSell;
    const auto command =
        MakeOrder(symbol_id, index + 1, side, 100, 1);
    while (!sequencer.Submit(command)) {
      std::this_thread::yield();
    }
  }

  std::uint64_t processed_total = 0;
  while (processed_total < kCommandCount) {
    processed_total = 0;
    for (const auto& shard : shards) {
      processed_total += shard->processed_count();
    }
    if (processed_total < kCommandCount) {
      std::this_thread::yield();
    }
  }
  sequencer_thread.request_stop();
  sequencer_thread.join();
  for (auto& shard_thread : shard_threads) {
    shard_thread.request_stop();
  }
  for (auto& shard_thread : shard_threads) {
    shard_thread.join();
  }
  for (auto& output_thread : output_threads) {
    output_thread.request_stop();
  }
  for (auto& output_thread : output_threads) {
    output_thread.join();
  }

  EXPECT_EQ(sequencer.last_dispatched_seq_num(), kCommandCount);
  EXPECT_EQ(processed_total, kCommandCount);
  EXPECT_FALSE(output_failed.load(std::memory_order_relaxed));
  for (std::size_t shard_id = 0; shard_id < kShardCount; ++shard_id) {
    EXPECT_EQ(shards[shard_id]->processed_count(), kCommandsPerShard);
    EXPECT_EQ(output_counts[shard_id].load(std::memory_order_relaxed),
              kOutputsPerShard);
  }
}

}  // namespace
