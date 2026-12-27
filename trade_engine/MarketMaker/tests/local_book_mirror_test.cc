#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <variant>
#include <vector>

#include "gateway/protocol/md_wire.h"
#include "gateway/protocol/order_wire.h"
#include "mm/local_book_mirror.h"
#include "mm/transport.h"
#include "trading_common/types.h"

namespace {

using gateway::wire::LevelDeltaMessage;
using gateway::wire::MarketDataMessage;
using gateway::wire::MarketHeartbeatMessage;
using gateway::wire::OrderMessage;
using gateway::wire::SnapshotBeginMessage;
using gateway::wire::SnapshotEndMessage;
using gateway::wire::SnapshotLevelMessage;
using gateway::wire::TradeMessage;
using trading::Side;
using trading::SymbolId;

constexpr SymbolId kSymbol = 1;
constexpr SymbolId kOtherSymbol = 2;

SnapshotLevelMessage MakeLevel(std::uint64_t snapshot_id, Side side,
                               trading::Price price, trading::Qty qty,
                               std::uint32_t order_count = 1,
                               std::uint64_t timestamp_ns = 100) {
  return SnapshotLevelMessage{
      .timestamp_ns = timestamp_ns,
      .snapshot_id = snapshot_id,
      .price = price,
      .qty = qty,
      .symbol_id = kSymbol,
      .order_count = order_count,
      .side = side,
      .flags = gateway::wire::kMarketSnapshotFlag,
  };
}

LevelDeltaMessage MakeDelta(Side side, trading::Price price,
                            trading::Qty qty, std::uint32_t order_count = 1,
                            std::uint8_t flags = 0,
                            std::uint64_t timestamp_ns = 1000,
                            SymbolId symbol_id = kSymbol) {
  return LevelDeltaMessage{
      .timestamp_ns = timestamp_ns,
      .price = price,
      .qty = qty,
      .symbol_id = symbol_id,
      .order_count = order_count,
      .side = side,
      .flags = flags,
  };
}

std::uint32_t IndependentSnapshotLevelsCrc32(
    std::span<const SnapshotLevelMessage> levels) {
  std::vector<std::byte> payloads;
  payloads.reserve(levels.size() * 48U);
  for (const SnapshotLevelMessage& level : levels) {
    const gateway::wire::EncodeResult encoded =
        gateway::wire::EncodeMarketDataMessage(MarketDataMessage{level}, 0, 0);
    if (!encoded.ok()) {
      return 0;
    }
    payloads.insert(
        payloads.end(),
        encoded.frame.bytes.begin() +
            static_cast<std::ptrdiff_t>(gateway::wire::kWireHeaderBytes),
        encoded.frame.bytes.begin() +
            static_cast<std::ptrdiff_t>(encoded.frame.size));
  }
  return gateway::wire::ComputeCrc32(
      std::span<const std::byte>(payloads.data(), payloads.size()));
}

void StageLevels(mm::LocalBookMirror& mirror, std::uint64_t snapshot_id,
                 const std::vector<SnapshotLevelMessage>& levels) {
  ASSERT_EQ(mirror.OnSnapshotBegin(SnapshotBeginMessage{
                .timestamp_ns = 50,
                .snapshot_id = snapshot_id,
                .last_incremental_sequence = 0,
                .symbol_id = kSymbol,
                .total_levels = static_cast<std::uint32_t>(levels.size()),
            }),
            mm::MirrorStatus::kOk);
  for (const SnapshotLevelMessage& level : levels) {
    ASSERT_EQ(mirror.OnSnapshotLevel(level), mm::MirrorStatus::kOk);
  }
}

mm::MirrorStatus CommitWithCrc(mm::LocalBookMirror& mirror,
                               std::uint64_t snapshot_id,
                               const std::vector<SnapshotLevelMessage>& levels,
                               std::uint64_t timestamp_ns = 200,
                               bool corrupt_crc = false) {
  StageLevels(mirror, snapshot_id, levels);
  std::uint32_t crc = IndependentSnapshotLevelsCrc32(levels);
  if (corrupt_crc) {
    crc ^= 1U;
  }
  return mirror.OnSnapshotEnd(SnapshotEndMessage{
      .timestamp_ns = timestamp_ns,
      .snapshot_id = snapshot_id,
      .symbol_id = kSymbol,
      .level_count = static_cast<std::uint32_t>(levels.size()),
      .levels_crc32 = crc,
  });
}

mm::MirrorStatus CommitSnapshot(mm::LocalBookMirror& mirror,
                                std::uint64_t snapshot_id,
                                std::uint64_t last_incremental_sequence,
                                const std::vector<SnapshotLevelMessage>& levels,
                                std::uint64_t begin_ts = 50,
                                std::uint64_t end_ts = 200) {
  const mm::MirrorStatus begin_status = mirror.OnSnapshotBegin(
      SnapshotBeginMessage{
          .timestamp_ns = begin_ts,
          .snapshot_id = snapshot_id,
          .last_incremental_sequence = last_incremental_sequence,
          .symbol_id = kSymbol,
          .total_levels = static_cast<std::uint32_t>(levels.size()),
      });
  if (begin_status != mm::MirrorStatus::kOk) {
    return begin_status;
  }
  for (const SnapshotLevelMessage& level : levels) {
    const mm::MirrorStatus status = mirror.OnSnapshotLevel(level);
    if (status != mm::MirrorStatus::kOk) {
      return status;
    }
  }
  return mirror.OnSnapshotEnd(SnapshotEndMessage{
      .timestamp_ns = end_ts,
      .snapshot_id = snapshot_id,
      .symbol_id = kSymbol,
      .level_count = static_cast<std::uint32_t>(levels.size()),
      .levels_crc32 = IndependentSnapshotLevelsCrc32(levels),
  });
}

TEST(LocalBookMirrorTest, ValidSnapshotCommitsAndExposesBookQueries) {
  mm::LocalBookMirror mirror(kSymbol);
  EXPECT_EQ(mirror.symbol_id(), kSymbol);
  EXPECT_FALSE(mirror.IsSynced());
  EXPECT_EQ(mirror.state(), mm::BookState::kUnsynced);
  EXPECT_FALSE(mirror.BestBid().has_value());
  EXPECT_FALSE(mirror.BestAsk().has_value());
  EXPECT_FALSE(mirror.MidPrice().has_value());
  EXPECT_FALSE(mirror.Spread().has_value());

  const std::vector<SnapshotLevelMessage> levels = {
      MakeLevel(7, Side::kBuy, 10'000, 100, 2),
      MakeLevel(7, Side::kBuy, 9'900, 50, 1),
      MakeLevel(7, Side::kSell, 10'100, 200, 5),
      MakeLevel(7, Side::kSell, 10'200, 30, 1),
  };
  EXPECT_EQ(CommitSnapshot(mirror, 7, 10, levels, 50, 200),
            mm::MirrorStatus::kOk);

  EXPECT_TRUE(mirror.IsSynced());
  EXPECT_EQ(mirror.state(), mm::BookState::kSynced);
  EXPECT_EQ(mirror.snapshot_id(), 7U);
  EXPECT_EQ(mirror.last_sequence(), 10U);
  EXPECT_EQ(mirror.last_update_ns(), 200U);
  EXPECT_FALSE(mirror.IsCrossed());

  const std::optional<mm::BookLevel> bid = mirror.BestBid();
  ASSERT_TRUE(bid.has_value());
  EXPECT_EQ(*bid, (mm::BookLevel{10'000, 100, 2}));
  const std::optional<mm::BookLevel> ask = mirror.BestAsk();
  ASSERT_TRUE(ask.has_value());
  EXPECT_EQ(*ask, (mm::BookLevel{10'100, 200, 5}));

  const mm::TopOfBook top = mirror.Top();
  ASSERT_TRUE(top.best_bid.has_value());
  ASSERT_TRUE(top.best_ask.has_value());
  EXPECT_FALSE(top.IsCrossed());

  ASSERT_TRUE(mirror.MidPrice().has_value());
  EXPECT_DOUBLE_EQ(*mirror.MidPrice(), 10'050.0);
  ASSERT_TRUE(mirror.Spread().has_value());
  EXPECT_EQ(*mirror.Spread(), 100);

  const std::vector<mm::BookLevel> bids = mirror.Bids();
  ASSERT_EQ(bids.size(), 2U);
  EXPECT_EQ(bids[0].price, 10'000);
  EXPECT_EQ(bids[1].price, 9'900);
  const std::vector<mm::BookLevel> asks = mirror.Asks();
  ASSERT_EQ(asks.size(), 2U);
  EXPECT_EQ(asks[0].price, 10'100);
  EXPECT_EQ(asks[1].price, 10'200);
}

TEST(LocalBookMirrorTest, DeltaOverwritesTotalQtyAndDeletesBothWays) {
  mm::LocalBookMirror mirror(kSymbol);
  ASSERT_EQ(CommitSnapshot(mirror, 1, 5,
                           {
                               MakeLevel(1, Side::kBuy, 10'000, 100),
                               MakeLevel(1, Side::kSell, 10'100, 100),
                           },
                           50, 1'000),
            mm::MirrorStatus::kOk);

  // qty is total after change, not a relative delta.
  EXPECT_EQ(mirror.OnLevelDelta(
                MakeDelta(Side::kBuy, 10'000, 250, 4, 0, 1'100), 6),
            mm::MirrorStatus::kOk);
  EXPECT_EQ(*mirror.BestBid(), (mm::BookLevel{10'000, 250, 4}));
  EXPECT_EQ(mirror.last_sequence(), 6U);
  EXPECT_EQ(mirror.last_update_ns(), 1'100U);

  // qty == 0 deletes.
  EXPECT_EQ(mirror.OnLevelDelta(
                MakeDelta(Side::kBuy, 10'000, 0, 0, 0, 1'200), 7),
            mm::MirrorStatus::kOk);
  EXPECT_FALSE(mirror.BestBid().has_value());
  EXPECT_TRUE(mirror.Bids().empty());
  EXPECT_FALSE(mirror.IsCrossed());

  // Delete flag deletes even when qty > 0.
  EXPECT_EQ(mirror.OnLevelDelta(
                MakeDelta(Side::kSell, 10'100, 50, 1,
                          gateway::wire::kMarketDeleteFlag, 1'300), 8),
            mm::MirrorStatus::kOk);
  EXPECT_FALSE(mirror.BestAsk().has_value());
  EXPECT_TRUE(mirror.Asks().empty());

  // Insert new levels and check ordering.
  EXPECT_EQ(mirror.OnLevelDelta(
                MakeDelta(Side::kBuy, 9'800, 40, 1, 0, 1'400), 9),
            mm::MirrorStatus::kOk);
  EXPECT_EQ(mirror.OnLevelDelta(
                MakeDelta(Side::kBuy, 9'900, 60, 2, 0, 1'400), 10),
            mm::MirrorStatus::kOk);
  EXPECT_EQ(mirror.OnLevelDelta(
                MakeDelta(Side::kSell, 10'300, 70, 1, 0, 1'400), 11),
            mm::MirrorStatus::kOk);
  EXPECT_EQ(mirror.OnLevelDelta(
                MakeDelta(Side::kSell, 10'200, 80, 3, 0, 1'400), 12),
            mm::MirrorStatus::kOk);
  EXPECT_EQ(mirror.BestBid()->price, 9'900);
  EXPECT_EQ(mirror.BestAsk()->price, 10'200);
  const auto bids = mirror.Bids();
  ASSERT_EQ(bids.size(), 2U);
  EXPECT_EQ(bids[0].price, 9'900);
  EXPECT_EQ(bids[1].price, 9'800);
  const auto asks = mirror.Asks();
  ASSERT_EQ(asks.size(), 2U);
  EXPECT_EQ(asks[0].price, 10'200);
  EXPECT_EQ(asks[1].price, 10'300);

  // Deleting a non-existent level is harmless.
  EXPECT_EQ(mirror.OnLevelDelta(
                MakeDelta(Side::kBuy, 1'000, 0, 0, 0, 1'400), 13),
            mm::MirrorStatus::kOk);
  EXPECT_EQ(mirror.BestBid()->price, 9'900);
}

TEST(LocalBookMirrorTest, BadSnapshotCrcIsRejectedKeepingPriorBook) {
  mm::LocalBookMirror mirror(kSymbol);
  const std::vector<SnapshotLevelMessage> good = {
      MakeLevel(1, Side::kBuy, 10'000, 100),
      MakeLevel(1, Side::kSell, 10'100, 100),
  };
  ASSERT_EQ(CommitSnapshot(mirror, 1, 10, good, 50, 1'000),
            mm::MirrorStatus::kOk);

  const std::vector<SnapshotLevelMessage> replacement = {
      MakeLevel(2, Side::kBuy, 9'000, 10),
      MakeLevel(2, Side::kSell, 11'000, 10),
  };
  EXPECT_EQ(CommitWithCrc(mirror, 2, replacement, 2'000, true),
            mm::MirrorStatus::kSnapshotCrcMismatch);

  EXPECT_TRUE(mirror.IsSynced());
  EXPECT_EQ(mirror.state(), mm::BookState::kSynced);
  EXPECT_EQ(mirror.snapshot_id(), 1U);
  EXPECT_EQ(mirror.last_sequence(), 10U);
  EXPECT_EQ(mirror.last_update_ns(), 1'000U);
  EXPECT_EQ(*mirror.BestBid(), (mm::BookLevel{10'000, 100, 1}));
  EXPECT_EQ(*mirror.BestAsk(), (mm::BookLevel{10'100, 100, 1}));

  // Staging buffer was discarded.
  EXPECT_EQ(mirror.OnSnapshotLevel(MakeLevel(2, Side::kBuy, 9'000, 10)),
            mm::MirrorStatus::kSnapshotMismatch);

  // A later valid snapshot still commits.
  const std::vector<SnapshotLevelMessage> fresh = {
      MakeLevel(3, Side::kBuy, 9'500, 20),
      MakeLevel(3, Side::kSell, 9'600, 20),
  };
  ASSERT_EQ(CommitSnapshot(mirror, 3, 20, fresh, 3'000, 3'100),
            mm::MirrorStatus::kOk);
  EXPECT_EQ(mirror.snapshot_id(), 3U);
  EXPECT_EQ(mirror.last_sequence(), 20U);
  EXPECT_EQ(mirror.last_update_ns(), 3'100U);
  EXPECT_EQ(mirror.BestBid()->price, 9'500);
}

TEST(LocalBookMirrorTest, SnapshotCountMismatchRejected) {
  mm::LocalBookMirror mirror(kSymbol);
  ASSERT_EQ(CommitSnapshot(mirror, 1, 5,
                           {MakeLevel(1, Side::kBuy, 10'000, 100),
                            MakeLevel(1, Side::kSell, 10'100, 100)},
                           50, 1'000),
            mm::MirrorStatus::kOk);

  // Staged count differs from end.level_count (and begin.total_levels).
  ASSERT_EQ(mirror.OnSnapshotBegin(SnapshotBeginMessage{
                .timestamp_ns = 50,
                .snapshot_id = 2,
                .last_incremental_sequence = 5,
                .symbol_id = kSymbol,
                .total_levels = 2,
            }),
            mm::MirrorStatus::kOk);
  const SnapshotLevelMessage one = MakeLevel(2, Side::kBuy, 9'000, 10);
  ASSERT_EQ(mirror.OnSnapshotLevel(one), mm::MirrorStatus::kOk);
  EXPECT_EQ(mirror.OnSnapshotEnd(SnapshotEndMessage{
                .timestamp_ns = 2'000,
                .snapshot_id = 2,
                .symbol_id = kSymbol,
                .level_count = 2,
                .levels_crc32 = IndependentSnapshotLevelsCrc32(
                    std::span<const SnapshotLevelMessage>(&one, 1)),
            }),
            mm::MirrorStatus::kSnapshotCountMismatch);

  // Prior live book intact.
  EXPECT_TRUE(mirror.IsSynced());
  EXPECT_EQ(mirror.snapshot_id(), 1U);
  EXPECT_EQ(mirror.BestBid()->price, 10'000);

  // begin.total_levels differs from staged count even if end.level_count
  // matches staged count.
  ASSERT_EQ(mirror.OnSnapshotBegin(SnapshotBeginMessage{
                .timestamp_ns = 50,
                .snapshot_id = 3,
                .last_incremental_sequence = 5,
                .symbol_id = kSymbol,
                .total_levels = 3,
            }),
            mm::MirrorStatus::kOk);
  ASSERT_EQ(mirror.OnSnapshotLevel(MakeLevel(3, Side::kBuy, 9'000, 10)),
            mm::MirrorStatus::kOk);
  EXPECT_EQ(mirror.OnSnapshotEnd(SnapshotEndMessage{
                .timestamp_ns = 2'000,
                .snapshot_id = 3,
                .symbol_id = kSymbol,
                .level_count = 1,
                .levels_crc32 = IndependentSnapshotLevelsCrc32(
                    std::span<const SnapshotLevelMessage>(&one, 1)),
            }),
            mm::MirrorStatus::kSnapshotCountMismatch);
  EXPECT_EQ(mirror.OnSnapshotLevel(MakeLevel(3, Side::kBuy, 9'000, 10)),
            mm::MirrorStatus::kSnapshotMismatch);
  EXPECT_EQ(mirror.snapshot_id(), 1U);
}

TEST(LocalBookMirrorTest, SnapshotToIncrementalContinuation) {
  mm::LocalBookMirror mirror(kSymbol);
  ASSERT_EQ(CommitSnapshot(mirror, 1, 42,
                           {MakeLevel(1, Side::kBuy, 10'000, 100),
                            MakeLevel(1, Side::kSell, 10'100, 100)},
                           50, 1'000),
            mm::MirrorStatus::kOk);
  ASSERT_EQ(mirror.last_sequence(), 42U);

  // Deltas already included in the snapshot are ignored.
  EXPECT_EQ(mirror.OnLevelDelta(
                MakeDelta(Side::kBuy, 10'000, 999, 1, 0, 1'100), 42),
            mm::MirrorStatus::kStaleSequence);
  EXPECT_EQ(mirror.OnLevelDelta(
                MakeDelta(Side::kBuy, 10'000, 888, 1, 0, 1'100), 41),
            mm::MirrorStatus::kStaleSequence);
  EXPECT_EQ(*mirror.BestBid(), (mm::BookLevel{10'000, 100, 1}));
  EXPECT_EQ(mirror.last_sequence(), 42U);
  EXPECT_EQ(mirror.last_update_ns(), 1'000U);

  // Next sequence applies.
  EXPECT_EQ(mirror.OnLevelDelta(
                MakeDelta(Side::kBuy, 10'000, 120, 2, 0, 1'200), 43),
            mm::MirrorStatus::kOk);
  EXPECT_EQ(*mirror.BestBid(), (mm::BookLevel{10'000, 120, 2}));
  EXPECT_EQ(mirror.last_sequence(), 43U);
  EXPECT_EQ(mirror.last_update_ns(), 1'200U);

  // Gap marks book unsynced and does not apply or advance sequence.
  EXPECT_EQ(mirror.OnLevelDelta(
                MakeDelta(Side::kBuy, 10'000, 130, 2, 0, 1'300), 45),
            mm::MirrorStatus::kSequenceGap);
  EXPECT_FALSE(mirror.IsSynced());
  EXPECT_EQ(mirror.state(), mm::BookState::kUnsynced);
  EXPECT_EQ(*mirror.BestBid(), (mm::BookLevel{10'000, 120, 2}));
  EXPECT_EQ(mirror.last_sequence(), 43U);

  // Deltas while unsynced are rejected without corrupting the book.
  EXPECT_EQ(mirror.OnLevelDelta(
                MakeDelta(Side::kBuy, 10'000, 140, 2, 0, 1'350), 44),
            mm::MirrorStatus::kNotSynced);
  EXPECT_EQ(*mirror.BestBid(), (mm::BookLevel{10'000, 120, 2}));

  // New snapshot re-syncs at its last_incremental_sequence.
  ASSERT_EQ(CommitSnapshot(mirror, 2, 50,
                           {MakeLevel(2, Side::kBuy, 10'050, 200),
                            MakeLevel(2, Side::kSell, 10'150, 200)},
                           1'400, 1'500),
            mm::MirrorStatus::kOk);
  EXPECT_TRUE(mirror.IsSynced());
  EXPECT_EQ(mirror.last_sequence(), 50U);
  EXPECT_EQ(mirror.OnLevelDelta(
                MakeDelta(Side::kSell, 10'150, 180, 1, 0, 1'600), 50),
            mm::MirrorStatus::kStaleSequence);
  EXPECT_EQ(mirror.OnLevelDelta(
                MakeDelta(Side::kSell, 10'150, 180, 1, 0, 1'600), 51),
            mm::MirrorStatus::kOk);
  EXPECT_EQ(*mirror.BestAsk(), (mm::BookLevel{10'150, 180, 1}));
}

TEST(LocalBookMirrorTest, DeltaDuringStagingIsIgnored) {
  mm::LocalBookMirror mirror(kSymbol);
  ASSERT_EQ(CommitSnapshot(mirror, 1, 10,
                           {MakeLevel(1, Side::kBuy, 10'000, 100),
                            MakeLevel(1, Side::kSell, 10'100, 100)},
                           50, 1'000),
            mm::MirrorStatus::kOk);
  ASSERT_EQ(mirror.OnSnapshotBegin(SnapshotBeginMessage{
                .timestamp_ns = 1'100,
                .snapshot_id = 2,
                .last_incremental_sequence = 12,
                .symbol_id = kSymbol,
                .total_levels = 0,
            }),
            mm::MirrorStatus::kOk);
  EXPECT_EQ(mirror.state(), mm::BookState::kStagingSnapshot);
  EXPECT_EQ(mirror.OnLevelDelta(
                MakeDelta(Side::kBuy, 10'000, 500, 1, 0, 1'200), 11),
            mm::MirrorStatus::kSnapshotInProgress);
  EXPECT_EQ(*mirror.BestBid(), (mm::BookLevel{10'000, 100, 1}));
  EXPECT_EQ(mirror.last_sequence(), 10U);
  const TradeMessage staged_trade{
      .timestamp_ns = 1'250,
      .trade_id = 1,
      .price = 10'050,
      .qty = 5,
      .symbol_id = kSymbol,
      .side = Side::kBuy,
      .flags = 0,
  };
  EXPECT_EQ(mirror.OnTrade(staged_trade, 11),
            mm::MirrorStatus::kSnapshotInProgress);
  EXPECT_EQ(mirror.last_sequence(), 10U);
  EXPECT_EQ(mirror.last_update_ns(), 1'000U);
  EXPECT_EQ(mirror.OnSnapshotEnd(SnapshotEndMessage{
                .timestamp_ns = 1'300,
                .snapshot_id = 2,
                .symbol_id = kSymbol,
                .level_count = 0,
                .levels_crc32 = IndependentSnapshotLevelsCrc32(
                    std::span<const SnapshotLevelMessage>{}),
            }),
            mm::MirrorStatus::kOk);
  EXPECT_TRUE(mirror.IsSynced());
  EXPECT_EQ(mirror.last_sequence(), 12U);
  EXPECT_FALSE(mirror.BestBid().has_value());
  EXPECT_FALSE(mirror.BestAsk().has_value());
}

TEST(LocalBookMirrorTest, SnapshotZeroQtyParticipatesInCrcThenIsSkipped) {
  mm::LocalBookMirror mirror(kSymbol);
  const std::vector<SnapshotLevelMessage> levels = {
      MakeLevel(4, Side::kBuy, 10'000, 0),
      MakeLevel(4, Side::kBuy, 9'900, 50),
      MakeLevel(4, Side::kSell, 10'100, 10),
      MakeLevel(4, Side::kBuy, 9'900, 70),
  };
  // CRC is computed over all four staged messages in arrival order.
  EXPECT_EQ(CommitSnapshot(mirror, 4, 1, levels), mm::MirrorStatus::kOk);
  EXPECT_FALSE(mirror.BestBid().has_value() &&
               mirror.BestBid()->price == 10'000);
  const auto bids = mirror.Bids();
  ASSERT_EQ(bids.size(), 1U);
  EXPECT_EQ(bids[0], (mm::BookLevel{9'900, 70, 1}));
  ASSERT_TRUE(mirror.BestAsk().has_value());
  EXPECT_EQ(mirror.BestAsk()->price, 10'100);

  // CRC computed excluding the zero-qty level must be rejected.
  mm::LocalBookMirror other(kSymbol);
  const std::vector<SnapshotLevelMessage> with_zero = {
      MakeLevel(5, Side::kBuy, 10'000, 0),
      MakeLevel(5, Side::kSell, 10'100, 10),
  };
  const std::vector<SnapshotLevelMessage> without_zero = {with_zero[1]};
  StageLevels(other, 5, with_zero);
  EXPECT_EQ(other.OnSnapshotEnd(SnapshotEndMessage{
                .timestamp_ns = 200,
                .snapshot_id = 5,
                .symbol_id = kSymbol,
                .level_count = 2,
                .levels_crc32 = IndependentSnapshotLevelsCrc32(without_zero),
            }),
            mm::MirrorStatus::kSnapshotCrcMismatch);
  EXPECT_FALSE(other.IsSynced());
}

TEST(LocalBookMirrorTest, CrossedSnapshotRejectedAndCrossedDeltaFlagged) {
  mm::LocalBookMirror mirror(kSymbol);
  const std::vector<SnapshotLevelMessage> crossed = {
      MakeLevel(1, Side::kBuy, 10'200, 10),
      MakeLevel(1, Side::kSell, 10'100, 10),
  };
  EXPECT_EQ(CommitSnapshot(mirror, 1, 0, crossed),
            mm::MirrorStatus::kSnapshotCrossed);
  EXPECT_FALSE(mirror.IsSynced());
  EXPECT_TRUE(mirror.Bids().empty());
  EXPECT_TRUE(mirror.Asks().empty());
  EXPECT_FALSE(mirror.IsCrossed());

  // Equal best bid/ask also counts as crossed.
  const std::vector<SnapshotLevelMessage> locked = {
      MakeLevel(2, Side::kBuy, 10'100, 10),
      MakeLevel(2, Side::kSell, 10'100, 10),
  };
  EXPECT_EQ(CommitSnapshot(mirror, 2, 0, locked),
            mm::MirrorStatus::kSnapshotCrossed);
  EXPECT_FALSE(mirror.IsSynced());

  // Valid snapshot commits.
  ASSERT_EQ(CommitSnapshot(mirror, 3, 1,
                           {MakeLevel(3, Side::kBuy, 10'000, 10),
                            MakeLevel(3, Side::kSell, 10'100, 10)},
                           50, 1'000),
            mm::MirrorStatus::kOk);
  // Delta crossing the book is applied and reported.
  EXPECT_EQ(mirror.OnLevelDelta(
                MakeDelta(Side::kBuy, 10'100, 5, 1, 0, 1'100), 2),
            mm::MirrorStatus::kCrossedBook);
  EXPECT_TRUE(mirror.IsCrossed());
  EXPECT_TRUE(mirror.Top().IsCrossed());
  EXPECT_EQ(*mirror.BestBid(), (mm::BookLevel{10'100, 5, 1}));
  ASSERT_TRUE(mirror.Spread().has_value());
  EXPECT_EQ(*mirror.Spread(), 0);

  // Removing the crossing level clears IsCrossed.
  EXPECT_EQ(mirror.OnLevelDelta(
                MakeDelta(Side::kBuy, 10'100, 0, 0, 0, 1'200), 3),
            mm::MirrorStatus::kOk);
  EXPECT_FALSE(mirror.IsCrossed());
  EXPECT_EQ(*mirror.Spread(), 100);

  // Inverted ask below bid is also crossed.
  EXPECT_EQ(mirror.OnLevelDelta(
                MakeDelta(Side::kSell, 9'900, 5, 1, 0, 1'300), 4),
            mm::MirrorStatus::kCrossedBook);
  EXPECT_TRUE(mirror.IsCrossed());

  // A crossed snapshot does not overwrite a prior valid synced book.
  const std::vector<SnapshotLevelMessage> crossed4 = {
      MakeLevel(4, Side::kBuy, 10'200, 10),
      MakeLevel(4, Side::kSell, 10'100, 10),
  };
  EXPECT_EQ(CommitSnapshot(mirror, 4, 5, crossed4, 1'400, 1'500),
            mm::MirrorStatus::kSnapshotCrossed);
  EXPECT_TRUE(mirror.IsSynced());
  EXPECT_EQ(mirror.snapshot_id(), 3U);
  EXPECT_EQ(mirror.last_sequence(), 4U);
}

TEST(LocalBookMirrorTest, StaleTimeoutDetection) {
  mm::LocalBookMirror mirror(kSymbol);
  EXPECT_TRUE(mirror.IsStale(1'000, 500));

  ASSERT_EQ(CommitSnapshot(mirror, 1, 1,
                           {MakeLevel(1, Side::kBuy, 10'000, 10),
                            MakeLevel(1, Side::kSell, 10'100, 10)},
                           50, 1'000),
            mm::MirrorStatus::kOk);
  EXPECT_FALSE(mirror.IsStale(1'000, 500));
  EXPECT_FALSE(mirror.IsStale(1'500, 500));
  EXPECT_TRUE(mirror.IsStale(1'501, 500));
  EXPECT_FALSE(mirror.IsStale(999, 500));

  EXPECT_EQ(mirror.OnLevelDelta(
                MakeDelta(Side::kBuy, 10'000, 20, 1, 0, 2'000), 2),
            mm::MirrorStatus::kOk);
  EXPECT_EQ(mirror.last_update_ns(), 2'000U);
  EXPECT_FALSE(mirror.IsStale(2'001, 500));
  EXPECT_TRUE(mirror.IsStale(2'502, 500));

  EXPECT_EQ(mirror.OnHeartbeat(MarketHeartbeatMessage{
                .timestamp_ns = 3'000,
            }),
            mm::MirrorStatus::kOk);
  EXPECT_EQ(mirror.last_update_ns(), 3'000U);
  EXPECT_FALSE(mirror.IsStale(3'400, 500));

  const TradeMessage trade{
      .timestamp_ns = 3'500,
      .trade_id = 1,
      .price = 10'050,
      .qty = 5,
      .symbol_id = kSymbol,
      .side = Side::kBuy,
      .flags = 0,
  };
  EXPECT_EQ(mirror.OnTrade(trade, 3), mm::MirrorStatus::kOk);
  EXPECT_EQ(mirror.last_sequence(), 3U);
  EXPECT_EQ(mirror.last_update_ns(), 3'500U);

  TradeMessage foreign = trade;
  foreign.symbol_id = kOtherSymbol;
  foreign.timestamp_ns = 9'999;
  EXPECT_EQ(mirror.OnTrade(foreign, 4), mm::MirrorStatus::kSymbolMismatch);
  EXPECT_EQ(mirror.last_sequence(), 4U);
  EXPECT_EQ(mirror.last_update_ns(), 3'500U);
}

TEST(LocalBookMirrorTest, InvalidInputsRejectedCleanly) {
  mm::LocalBookMirror mirror(kSymbol);

  // Out-of-order snapshot messages without begin.
  EXPECT_EQ(mirror.OnSnapshotEnd(SnapshotEndMessage{
                .timestamp_ns = 100,
                .snapshot_id = 1,
                .symbol_id = kSymbol,
                .level_count = 0,
                .levels_crc32 = 0,
            }),
            mm::MirrorStatus::kSnapshotMismatch);
  EXPECT_EQ(mirror.OnSnapshotLevel(MakeLevel(1, Side::kBuy, 10'000, 10)),
            mm::MirrorStatus::kSnapshotMismatch);
  EXPECT_EQ(mirror.OnLevelDelta(MakeDelta(Side::kBuy, 10'000, 10), 1),
            mm::MirrorStatus::kNotSynced);
  const TradeMessage unsynced_trade{
      .timestamp_ns = 100,
      .trade_id = 1,
      .price = 10'050,
      .qty = 5,
      .symbol_id = kSymbol,
      .side = Side::kBuy,
      .flags = 0,
  };
  EXPECT_EQ(mirror.OnTrade(unsynced_trade, 1),
            mm::MirrorStatus::kNotSynced);

  // Wrong symbol on begin leaves mirror unstaged.
  SnapshotBeginMessage begin{.timestamp_ns = 50,
                             .snapshot_id = 5,
                             .last_incremental_sequence = 0,
                             .symbol_id = kOtherSymbol,
                             .total_levels = 1};
  EXPECT_EQ(mirror.OnSnapshotBegin(begin),
            mm::MirrorStatus::kSymbolMismatch);
  EXPECT_EQ(mirror.OnSnapshotEnd(SnapshotEndMessage{
                .timestamp_ns = 100,
                .snapshot_id = 5,
                .symbol_id = kSymbol,
                .level_count = 0,
                .levels_crc32 = 0,
            }),
            mm::MirrorStatus::kSnapshotMismatch);

  ASSERT_EQ(mirror.OnSnapshotBegin(SnapshotBeginMessage{
                .timestamp_ns = 50,
                .snapshot_id = 5,
                .last_incremental_sequence = 0,
                .symbol_id = kSymbol,
                .total_levels = 1,
            }),
            mm::MirrorStatus::kOk);

  // Bad snapshot levels do not pollute staging.
  SnapshotLevelMessage bad = MakeLevel(5, Side::kBuy, 10'000, 10);
  bad.symbol_id = kOtherSymbol;
  EXPECT_EQ(mirror.OnSnapshotLevel(bad),
            mm::MirrorStatus::kSymbolMismatch);
  bad = MakeLevel(4, Side::kBuy, 10'000, 10);
  EXPECT_EQ(mirror.OnSnapshotLevel(bad),
            mm::MirrorStatus::kSnapshotMismatch);
  bad = MakeLevel(5, static_cast<Side>(9), 10'000, 10);
  EXPECT_EQ(mirror.OnSnapshotLevel(bad),
            mm::MirrorStatus::kInvalidLevel);
  bad = MakeLevel(5, Side::kBuy, 0, 10);
  EXPECT_EQ(mirror.OnSnapshotLevel(bad),
            mm::MirrorStatus::kInvalidLevel);
  bad = MakeLevel(5, Side::kBuy, -100, 10);
  EXPECT_EQ(mirror.OnSnapshotLevel(bad),
            mm::MirrorStatus::kInvalidLevel);
  bad = MakeLevel(5, Side::kBuy, 10'000, -1);
  EXPECT_EQ(mirror.OnSnapshotLevel(bad),
            mm::MirrorStatus::kInvalidLevel);
  bad = MakeLevel(5, Side::kBuy, 10'000, 10);
  bad.flags = 0x80;
  EXPECT_EQ(mirror.OnSnapshotLevel(bad),
            mm::MirrorStatus::kInvalidLevel);

  const SnapshotLevelMessage good = MakeLevel(5, Side::kBuy, 10'000, 10);
  ASSERT_EQ(mirror.OnSnapshotLevel(good), mm::MirrorStatus::kOk);

  // Wrong symbol or snapshot id on end leaves staging intact.
  EXPECT_EQ(mirror.OnSnapshotEnd(SnapshotEndMessage{
                .timestamp_ns = 100,
                .snapshot_id = 5,
                .symbol_id = kOtherSymbol,
                .level_count = 1,
                .levels_crc32 = IndependentSnapshotLevelsCrc32(
                    std::span<const SnapshotLevelMessage>(&good, 1)),
            }),
            mm::MirrorStatus::kSymbolMismatch);
  EXPECT_EQ(mirror.OnSnapshotEnd(SnapshotEndMessage{
                .timestamp_ns = 100,
                .snapshot_id = 6,
                .symbol_id = kSymbol,
                .level_count = 1,
                .levels_crc32 = IndependentSnapshotLevelsCrc32(
                    std::span<const SnapshotLevelMessage>(&good, 1)),
            }),
            mm::MirrorStatus::kSnapshotMismatch);

  // A new begin clears prior staging, so the old end no longer matches.
  const SnapshotLevelMessage level2 =
      MakeLevel(6, Side::kSell, 10'100, 20);
  ASSERT_EQ(mirror.OnSnapshotBegin(SnapshotBeginMessage{
                .timestamp_ns = 50,
                .snapshot_id = 6,
                .last_incremental_sequence = 0,
                .symbol_id = kSymbol,
                .total_levels = 1,
            }),
            mm::MirrorStatus::kOk);
  EXPECT_EQ(mirror.OnSnapshotEnd(SnapshotEndMessage{
                .timestamp_ns = 100,
                .snapshot_id = 5,
                .symbol_id = kSymbol,
                .level_count = 1,
                .levels_crc32 = IndependentSnapshotLevelsCrc32(
                    std::span<const SnapshotLevelMessage>(&good, 1)),
            }),
            mm::MirrorStatus::kSnapshotMismatch);
  ASSERT_EQ(mirror.OnSnapshotLevel(level2), mm::MirrorStatus::kOk);
  EXPECT_EQ(mirror.OnSnapshotEnd(SnapshotEndMessage{
                .timestamp_ns = 100,
                .snapshot_id = 6,
                .symbol_id = kSymbol,
                .level_count = 1,
                .levels_crc32 = IndependentSnapshotLevelsCrc32(
                    std::span<const SnapshotLevelMessage>(&level2, 1)),
            }),
            mm::MirrorStatus::kOk);
  EXPECT_TRUE(mirror.IsSynced());
  EXPECT_EQ(mirror.last_sequence(), 0U);

  // Foreign symbol passes the sequence check, advances the shared feed
  // sequence, and reports kSymbolMismatch without touching the book.
  LevelDeltaMessage bad_delta = MakeDelta(Side::kBuy, 9'900, 10);
  bad_delta.symbol_id = kOtherSymbol;
  EXPECT_EQ(mirror.OnLevelDelta(bad_delta, 1),
            mm::MirrorStatus::kSymbolMismatch);
  EXPECT_EQ(mirror.last_sequence(), 1U);
  EXPECT_TRUE(mirror.Bids().empty());
  // The sequence check precedes the symbol check.
  EXPECT_EQ(mirror.OnLevelDelta(bad_delta, 1),
            mm::MirrorStatus::kStaleSequence);
  // Invalid same-symbol deltas at the next sequence do not advance or mutate.
  bad_delta = MakeDelta(static_cast<Side>(7), 9'900, 10);
  EXPECT_EQ(mirror.OnLevelDelta(bad_delta, 2),
            mm::MirrorStatus::kInvalidLevel);
  bad_delta = MakeDelta(Side::kBuy, 0, 10);
  EXPECT_EQ(mirror.OnLevelDelta(bad_delta, 2),
            mm::MirrorStatus::kInvalidLevel);
  bad_delta = MakeDelta(Side::kBuy, -1, 10);
  EXPECT_EQ(mirror.OnLevelDelta(bad_delta, 2),
            mm::MirrorStatus::kInvalidLevel);
  bad_delta = MakeDelta(Side::kBuy, 9'900, -5);
  EXPECT_EQ(mirror.OnLevelDelta(bad_delta, 2),
            mm::MirrorStatus::kInvalidLevel);
  bad_delta = MakeDelta(Side::kBuy, 9'900, 10, 1, 0x40);
  EXPECT_EQ(mirror.OnLevelDelta(bad_delta, 2),
            mm::MirrorStatus::kInvalidLevel);
  EXPECT_EQ(mirror.last_sequence(), 1U);
  EXPECT_TRUE(mirror.Bids().empty());

  // OnMarketData dispatcher routes variants the same way.
  EXPECT_EQ(mirror.OnMarketData(
                MarketDataMessage{MakeDelta(Side::kBuy, 9'900, 10)}, 2),
            mm::MirrorStatus::kOk);
  EXPECT_EQ(mirror.BestBid()->price, 9'900);
  EXPECT_EQ(mirror.last_sequence(), 2U);
  EXPECT_EQ(mirror.OnMarketData(
                MarketDataMessage{MarketHeartbeatMessage{.timestamp_ns = 500}},
                0),
            mm::MirrorStatus::kOk);
  EXPECT_EQ(mirror.last_update_ns(), 1'000U);
}

TEST(LocalBookMirrorTest, IndependentCrc32MatchesAndCommits) {
  const std::vector<SnapshotLevelMessage> levels = {
      MakeLevel(11, Side::kBuy, 10'000, 100, 2, 111),
      MakeLevel(11, Side::kSell, 10'100, 200, 3, 222),
  };
  const std::uint32_t independent = IndependentSnapshotLevelsCrc32(levels);
  EXPECT_EQ(independent, mm::ComputeSnapshotLevelsCrc32(levels));

  mm::LocalBookMirror mirror(kSymbol);
  EXPECT_EQ(CommitSnapshot(mirror, 11, 1, levels), mm::MirrorStatus::kOk);
  EXPECT_TRUE(mirror.IsSynced());
  EXPECT_EQ(*mirror.BestBid(), (mm::BookLevel{10'000, 100, 2}));
  EXPECT_EQ(*mirror.BestAsk(), (mm::BookLevel{10'100, 200, 3}));
}

TEST(LocalBookMirrorTest, SnapshotCrcIsArrivalOrderSensitive) {
  mm::LocalBookMirror mirror(kSymbol);
  const std::vector<SnapshotLevelMessage> levels = {
      MakeLevel(8, Side::kBuy, 10'000, 100),
      MakeLevel(8, Side::kSell, 10'100, 100),
  };
  const std::vector<SnapshotLevelMessage> swapped = {levels[1], levels[0]};
  EXPECT_NE(IndependentSnapshotLevelsCrc32(levels),
            IndependentSnapshotLevelsCrc32(swapped));

  StageLevels(mirror, 8, levels);
  EXPECT_EQ(mirror.OnSnapshotEnd(SnapshotEndMessage{
                .timestamp_ns = 200,
                .snapshot_id = 8,
                .symbol_id = kSymbol,
                .level_count = 2,
                .levels_crc32 = IndependentSnapshotLevelsCrc32(swapped),
            }),
            mm::MirrorStatus::kSnapshotCrcMismatch);
  EXPECT_FALSE(mirror.IsSynced());
  EXPECT_TRUE(mirror.Bids().empty());
  EXPECT_TRUE(mirror.Asks().empty());
}

TEST(LocalBookMirrorTest, SnapshotLevelDeleteFlagIsRejected) {
  mm::LocalBookMirror mirror(kSymbol);
  ASSERT_EQ(mirror.OnSnapshotBegin(SnapshotBeginMessage{
                .timestamp_ns = 50,
                .snapshot_id = 3,
                .last_incremental_sequence = 0,
                .symbol_id = kSymbol,
                .total_levels = 1,
            }),
            mm::MirrorStatus::kOk);

  SnapshotLevelMessage with_delete = MakeLevel(3, Side::kBuy, 10'000, 10);
  with_delete.flags =
      gateway::wire::kMarketSnapshotFlag | gateway::wire::kMarketDeleteFlag;
  EXPECT_EQ(mirror.OnSnapshotLevel(with_delete),
            mm::MirrorStatus::kInvalidLevel);

  SnapshotLevelMessage bare_delete = MakeLevel(3, Side::kBuy, 10'000, 10);
  bare_delete.flags = gateway::wire::kMarketDeleteFlag;
  EXPECT_EQ(mirror.OnSnapshotLevel(bare_delete),
            mm::MirrorStatus::kInvalidLevel);
  EXPECT_EQ(mirror.state(), mm::BookState::kStagingSnapshot);
}

TEST(LocalBookMirrorTest, DuplicateSnapshotLevelThenZeroQtyErases) {
  mm::LocalBookMirror mirror(kSymbol);
  const std::vector<SnapshotLevelMessage> levels = {
      MakeLevel(6, Side::kBuy, 10'000, 100),
      MakeLevel(6, Side::kBuy, 10'000, 0),
      MakeLevel(6, Side::kSell, 10'100, 50),
      MakeLevel(6, Side::kSell, 10'200, 20),
      MakeLevel(6, Side::kSell, 10'200, 0),
  };
  EXPECT_EQ(CommitSnapshot(mirror, 6, 1, levels), mm::MirrorStatus::kOk);
  EXPECT_TRUE(mirror.IsSynced());
  EXPECT_FALSE(mirror.BestBid().has_value());
  EXPECT_TRUE(mirror.Bids().empty());
  const std::vector<mm::BookLevel> asks = mirror.Asks();
  ASSERT_EQ(asks.size(), 1U);
  EXPECT_EQ(asks[0], (mm::BookLevel{10'100, 50, 1}));
}

TEST(LocalBookMirrorTest, GlobalFeedSequenceInterleavingKeepsSync) {
  mm::LocalBookMirror mirror(kSymbol);
  ASSERT_EQ(CommitSnapshot(mirror, 1, 10,
                           {MakeLevel(1, Side::kBuy, 10'000, 100),
                            MakeLevel(1, Side::kSell, 10'100, 100)},
                           50, 1'000),
            mm::MirrorStatus::kOk);

  EXPECT_EQ(mirror.OnLevelDelta(
                MakeDelta(Side::kBuy, 10'000, 150, 2, 0, 1'100), 11),
            mm::MirrorStatus::kOk);
  EXPECT_EQ(mirror.last_sequence(), 11U);
  EXPECT_EQ(mirror.last_update_ns(), 1'100U);

  const TradeMessage trade{
      .timestamp_ns = 1'200,
      .trade_id = 1,
      .price = 10'050,
      .qty = 10,
      .symbol_id = kSymbol,
      .side = Side::kBuy,
      .flags = 0,
  };
  EXPECT_EQ(mirror.OnTrade(trade, 12), mm::MirrorStatus::kOk);
  EXPECT_EQ(mirror.last_sequence(), 12U);
  EXPECT_EQ(mirror.last_update_ns(), 1'200U);

  // Foreign-symbol delta consumes the shared feed_seq without touching the
  // book or last_update_ns.
  EXPECT_EQ(mirror.OnLevelDelta(
                MakeDelta(Side::kSell, 10'500, 7, 1, 0, 9'999,
                          kOtherSymbol),
                13),
            mm::MirrorStatus::kSymbolMismatch);
  EXPECT_EQ(mirror.last_sequence(), 13U);
  EXPECT_EQ(mirror.last_update_ns(), 1'200U);
  ASSERT_EQ(mirror.Asks().size(), 1U);
  EXPECT_EQ(mirror.BestAsk()->price, 10'100);

  // Foreign-symbol trade also consumes the shared feed_seq.
  TradeMessage foreign_trade = trade;
  foreign_trade.symbol_id = kOtherSymbol;
  foreign_trade.timestamp_ns = 9'999;
  EXPECT_EQ(mirror.OnTrade(foreign_trade, 14),
            mm::MirrorStatus::kSymbolMismatch);
  EXPECT_EQ(mirror.last_sequence(), 14U);
  EXPECT_EQ(mirror.last_update_ns(), 1'200U);
  EXPECT_TRUE(mirror.IsSynced());

  // The next same-symbol delta stays contiguous.
  EXPECT_EQ(mirror.OnLevelDelta(
                MakeDelta(Side::kBuy, 10'000, 175, 3, 0, 1'300), 15),
            mm::MirrorStatus::kOk);
  EXPECT_TRUE(mirror.IsSynced());
  EXPECT_EQ(mirror.last_sequence(), 15U);
  EXPECT_EQ(mirror.last_update_ns(), 1'300U);
  EXPECT_EQ(*mirror.BestBid(), (mm::BookLevel{10'000, 175, 3}));

  // Trade stale/gap semantics and unsynced rejection.
  TradeMessage stale_trade = trade;
  stale_trade.timestamp_ns = 9'999;
  EXPECT_EQ(mirror.OnTrade(stale_trade, 15),
            mm::MirrorStatus::kStaleSequence);
  EXPECT_EQ(mirror.last_sequence(), 15U);
  EXPECT_EQ(mirror.last_update_ns(), 1'300U);
  EXPECT_TRUE(mirror.IsSynced());

  EXPECT_EQ(mirror.OnTrade(trade, 17), mm::MirrorStatus::kSequenceGap);
  EXPECT_FALSE(mirror.IsSynced());
  EXPECT_EQ(mirror.last_sequence(), 15U);
  EXPECT_EQ(mirror.last_update_ns(), 1'300U);

  EXPECT_EQ(mirror.OnTrade(trade, 16), mm::MirrorStatus::kNotSynced);
  EXPECT_EQ(mirror.last_sequence(), 15U);
}

TEST(LocalBookMirrorTest, TimestampRegressionDoesNotRollBackLastUpdate) {
  mm::LocalBookMirror mirror(kSymbol);
  ASSERT_EQ(CommitSnapshot(mirror, 1, 10,
                           {MakeLevel(1, Side::kBuy, 10'000, 100),
                            MakeLevel(1, Side::kSell, 10'100, 100)},
                           50, 1'000),
            mm::MirrorStatus::kOk);
  EXPECT_EQ(mirror.last_update_ns(), 1'000U);

  // Snapshot with older/zero end timestamp keeps the newer update time.
  ASSERT_EQ(CommitSnapshot(mirror, 2, 20,
                           {MakeLevel(2, Side::kBuy, 10'000, 100),
                            MakeLevel(2, Side::kSell, 10'100, 100)},
                           50, 0),
            mm::MirrorStatus::kOk);
  EXPECT_EQ(mirror.last_update_ns(), 1'000U);

  // Delta with older then zero timestamp.
  EXPECT_EQ(mirror.OnLevelDelta(
                MakeDelta(Side::kBuy, 10'000, 50, 1, 0, 500), 21),
            mm::MirrorStatus::kOk);
  EXPECT_EQ(mirror.last_update_ns(), 1'000U);
  EXPECT_EQ(mirror.OnLevelDelta(
                MakeDelta(Side::kBuy, 10'000, 60, 1, 0, 0), 22),
            mm::MirrorStatus::kOk);
  EXPECT_EQ(mirror.last_update_ns(), 1'000U);

  // Trade with older then zero timestamp.
  TradeMessage trade{
      .timestamp_ns = 400,
      .trade_id = 1,
      .price = 10'050,
      .qty = 5,
      .symbol_id = kSymbol,
      .side = Side::kBuy,
      .flags = 0,
  };
  EXPECT_EQ(mirror.OnTrade(trade, 23), mm::MirrorStatus::kOk);
  EXPECT_EQ(mirror.last_update_ns(), 1'000U);
  trade.timestamp_ns = 0;
  EXPECT_EQ(mirror.OnTrade(trade, 24), mm::MirrorStatus::kOk);
  EXPECT_EQ(mirror.last_update_ns(), 1'000U);

  // Heartbeat with older then zero timestamp.
  EXPECT_EQ(mirror.OnHeartbeat(MarketHeartbeatMessage{.timestamp_ns = 300}),
            mm::MirrorStatus::kOk);
  EXPECT_EQ(mirror.last_update_ns(), 1'000U);
  EXPECT_EQ(mirror.OnHeartbeat(MarketHeartbeatMessage{.timestamp_ns = 0}),
            mm::MirrorStatus::kOk);
  EXPECT_EQ(mirror.last_update_ns(), 1'000U);

  // Newer timestamp still advances.
  EXPECT_EQ(mirror.OnHeartbeat(MarketHeartbeatMessage{.timestamp_ns = 2'000}),
            mm::MirrorStatus::kOk);
  EXPECT_EQ(mirror.last_update_ns(), 2'000U);
}

TEST(LocalBookMirrorTest, OnMarketDataDispatchesAllVariants) {
  mm::LocalBookMirror mirror(kSymbol);
  const std::vector<SnapshotLevelMessage> levels = {
      MakeLevel(9, Side::kBuy, 10'000, 100),
      MakeLevel(9, Side::kSell, 10'100, 100),
  };
  EXPECT_EQ(mirror.OnMarketData(
                MarketDataMessage{SnapshotBeginMessage{
                    .timestamp_ns = 50,
                    .snapshot_id = 9,
                    .last_incremental_sequence = 100,
                    .symbol_id = kSymbol,
                    .total_levels = 2,
                }},
                0),
            mm::MirrorStatus::kOk);
  for (const SnapshotLevelMessage& level : levels) {
    EXPECT_EQ(mirror.OnMarketData(MarketDataMessage{level}, 0),
              mm::MirrorStatus::kOk);
  }
  EXPECT_EQ(mirror.state(), mm::BookState::kStagingSnapshot);
  EXPECT_EQ(mirror.OnMarketData(
                MarketDataMessage{SnapshotEndMessage{
                    .timestamp_ns = 1'000,
                    .snapshot_id = 9,
                    .symbol_id = kSymbol,
                    .level_count = 2,
                    .levels_crc32 = IndependentSnapshotLevelsCrc32(levels),
                }},
                100),
            mm::MirrorStatus::kOk);
  EXPECT_TRUE(mirror.IsSynced());
  EXPECT_EQ(mirror.last_sequence(), 100U);
  EXPECT_EQ(mirror.last_update_ns(), 1'000U);

  EXPECT_EQ(mirror.OnMarketData(
                MarketDataMessage{
                    MakeDelta(Side::kBuy, 10'000, 150, 2, 0, 2'000)},
                101),
            mm::MirrorStatus::kOk);
  EXPECT_EQ(*mirror.BestBid(), (mm::BookLevel{10'000, 150, 2}));
  EXPECT_EQ(mirror.last_sequence(), 101U);
  EXPECT_EQ(mirror.last_update_ns(), 2'000U);

  const TradeMessage trade{
      .timestamp_ns = 2'500,
      .trade_id = 7,
      .price = 10'050,
      .qty = 5,
      .symbol_id = kSymbol,
      .side = Side::kBuy,
      .flags = 0,
  };
  EXPECT_EQ(mirror.OnMarketData(MarketDataMessage{trade}, 102),
            mm::MirrorStatus::kOk);
  EXPECT_EQ(mirror.last_sequence(), 102U);
  EXPECT_EQ(mirror.last_update_ns(), 2'500U);

  EXPECT_EQ(mirror.OnMarketData(
                MarketDataMessage{MarketHeartbeatMessage{.timestamp_ns = 3'000}},
                0),
            mm::MirrorStatus::kOk);
  EXPECT_EQ(mirror.last_sequence(), 102U);
  EXPECT_EQ(mirror.last_update_ns(), 3'000U);
  EXPECT_TRUE(mirror.IsSynced());
}

class RecordingListener final : public mm::IStrategyEventListener {
 public:
  void OnMarketData(const MarketDataMessage& message,
                    std::uint64_t sequence) override {
    market_sequences.push_back(sequence);
    market_events.push_back(message);
  }
  void OnOrderMessage(const OrderMessage& message,
                      std::uint64_t sequence) override {
    order_sequences.push_back(sequence);
    order_events.push_back(message);
  }
  void OnConnected() override { ++connected_count; }
  void OnDisconnected() override { ++disconnected_count; }

  std::vector<std::uint64_t> market_sequences;
  std::vector<MarketDataMessage> market_events;
  std::vector<std::uint64_t> order_sequences;
  std::vector<OrderMessage> order_events;
  int connected_count{0};
  int disconnected_count{0};
};

class StubTransport final : public mm::IStrategyTransport {
 public:
  explicit StubTransport(mm::IStrategyEventListener* listener)
      : listener_(listener) {}

  bool SendLogon(const gateway::wire::LogonMessage& message) override {
    logons.push_back(message);
    return connected_;
  }
  bool SendHeartbeat(const gateway::wire::HeartbeatMessage& message) override {
    heartbeats.push_back(message);
    return true;
  }
  bool SendTestRequest(
      const gateway::wire::TestRequestMessage& message) override {
    test_requests.push_back(message);
    return true;
  }
  bool SendResendRequest(
      const gateway::wire::ResendRequestMessage& message) override {
    resend_requests.push_back(message);
    return true;
  }
  bool SendNewOrder(const gateway::wire::NewOrderMessage& message) override {
    new_orders.push_back(message);
    return true;
  }
  bool SendCancelOrder(
      const gateway::wire::CancelOrderMessage& message) override {
    cancel_orders.push_back(message);
    return true;
  }

  std::size_t Poll(std::size_t max_events) override {
    std::size_t dispatched = 0;
    while (dispatched < max_events && !pending_market_.empty()) {
      const auto& event = pending_market_.front();
      if (listener_ != nullptr) {
        listener_->OnMarketData(event.message, event.sequence);
      }
      pending_market_.erase(pending_market_.begin());
      ++dispatched;
    }
    while (dispatched < max_events && !pending_order_.empty()) {
      const auto& event = pending_order_.front();
      if (listener_ != nullptr) {
        listener_->OnOrderMessage(event.message, event.sequence);
      }
      pending_order_.erase(pending_order_.begin());
      ++dispatched;
    }
    return dispatched;
  }

  bool IsConnected() const noexcept override { return connected_; }

  struct MarketEvent {
    MarketDataMessage message;
    std::uint64_t sequence{0};
  };
  struct OrderEvent {
    OrderMessage message;
    std::uint64_t sequence{0};
  };

  std::vector<MarketEvent> pending_market_;
  std::vector<OrderEvent> pending_order_;
  std::vector<gateway::wire::LogonMessage> logons;
  std::vector<gateway::wire::HeartbeatMessage> heartbeats;
  std::vector<gateway::wire::TestRequestMessage> test_requests;
  std::vector<gateway::wire::ResendRequestMessage> resend_requests;
  std::vector<gateway::wire::NewOrderMessage> new_orders;
  std::vector<gateway::wire::CancelOrderMessage> cancel_orders;
  bool connected_{false};

 private:
  mm::IStrategyEventListener* listener_{nullptr};
};

TEST(StrategyTransportTest, InterfaceMockDispatchesCallbacksAndSends) {
  RecordingListener listener;
  StubTransport transport(&listener);
  EXPECT_FALSE(transport.IsConnected());
  transport.connected_ = true;
  EXPECT_TRUE(transport.IsConnected());

  gateway::wire::LogonMessage logon;
  logon.session_id = 11;
  EXPECT_TRUE(transport.SendLogon(logon));
  gateway::wire::HeartbeatMessage heartbeat;
  heartbeat.session_id = 11;
  EXPECT_TRUE(transport.SendHeartbeat(heartbeat));
  gateway::wire::TestRequestMessage test_request;
  test_request.nonce = 3;
  EXPECT_TRUE(transport.SendTestRequest(test_request));
  gateway::wire::ResendRequestMessage resend;
  resend.session_id = 11;
  resend.begin_sequence = 5;
  resend.end_sequence = 9;
  EXPECT_TRUE(transport.SendResendRequest(resend));
  gateway::wire::NewOrderMessage new_order;
  new_order.request_id = 42;
  EXPECT_TRUE(transport.SendNewOrder(new_order));
  gateway::wire::CancelOrderMessage cancel;
  cancel.request_id = 43;
  cancel.order_id = 100;
  EXPECT_TRUE(transport.SendCancelOrder(cancel));

  ASSERT_EQ(transport.logons.size(), 1U);
  EXPECT_EQ(transport.logons[0].session_id, 11U);
  ASSERT_EQ(transport.heartbeats.size(), 1U);
  ASSERT_EQ(transport.test_requests.size(), 1U);
  EXPECT_EQ(transport.test_requests[0].nonce, 3U);
  ASSERT_EQ(transport.resend_requests.size(), 1U);
  EXPECT_EQ(transport.resend_requests[0].begin_sequence, 5U);
  EXPECT_EQ(transport.resend_requests[0].end_sequence, 9U);
  ASSERT_EQ(transport.new_orders.size(), 1U);
  EXPECT_EQ(transport.new_orders[0].request_id, 42U);
  ASSERT_EQ(transport.cancel_orders.size(), 1U);
  EXPECT_EQ(transport.cancel_orders[0].order_id, 100U);

  transport.pending_market_.push_back(
      StubTransport::MarketEvent{MarketHeartbeatMessage{.timestamp_ns = 700},
                                 101});
  transport.pending_market_.push_back(
      StubTransport::MarketEvent{MakeDelta(Side::kBuy, 10'000, 5), 102});
  transport.pending_order_.push_back(StubTransport::OrderEvent{
      gateway::wire::ExecReportMessage{.order_id = 9}, 201});

  EXPECT_EQ(transport.Poll(0), 0U);
  EXPECT_EQ(transport.Poll(2), 2U);
  ASSERT_EQ(listener.market_sequences.size(), 2U);
  EXPECT_EQ(listener.market_sequences[0], 101U);
  EXPECT_EQ(listener.market_sequences[1], 102U);
  EXPECT_TRUE(std::holds_alternative<MarketHeartbeatMessage>(
      listener.market_events[0]));
  EXPECT_TRUE(std::holds_alternative<LevelDeltaMessage>(
      listener.market_events[1]));
  EXPECT_TRUE(listener.order_sequences.empty());

  EXPECT_EQ(transport.Poll(10), 1U);
  ASSERT_EQ(listener.order_sequences.size(), 1U);
  EXPECT_EQ(listener.order_sequences[0], 201U);
  EXPECT_TRUE(std::holds_alternative<gateway::wire::ExecReportMessage>(
      listener.order_events[0]));

  listener.OnConnected();
  listener.OnDisconnected();
  EXPECT_EQ(listener.connected_count, 1);
  EXPECT_EQ(listener.disconnected_count, 1);
}

TEST(StrategyTransportTest, DefaultListenerCallbacksAreNoOps) {
  class MinimalListener final : public mm::IStrategyEventListener {};
  MinimalListener listener;
  gateway::wire::MarketDataMessage market =
      MarketHeartbeatMessage{.timestamp_ns = 1};
  gateway::wire::OrderMessage order = gateway::wire::HeartbeatMessage{};
  listener.OnMarketData(market, 1);
  listener.OnOrderMessage(order, 2);
  listener.OnConnected();
  listener.OnDisconnected();
  SUCCEED();
}

}  // namespace
