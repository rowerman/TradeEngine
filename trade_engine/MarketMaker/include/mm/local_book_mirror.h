#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <vector>

#include "gateway/protocol/md_wire.h"
#include "trading_common/types.h"

namespace mm {

// One aggregated price level; qty is the total resting quantity at price.
struct BookLevel {
  trading::Price price{0};
  trading::Qty qty{0};
  std::uint32_t order_count{0};

  bool operator==(const BookLevel&) const = default;
};

struct TopOfBook {
  std::optional<BookLevel> best_bid;
  std::optional<BookLevel> best_ask;

  [[nodiscard]] bool IsCrossed() const noexcept {
    return best_bid.has_value() && best_ask.has_value() &&
           best_bid->price >= best_ask->price;
  }
};

enum class BookState : std::uint8_t {
  kUnsynced = 0,
  kStagingSnapshot,
  kSynced,
};

enum class MirrorStatus : std::uint8_t {
  kOk = 0,
  kSymbolMismatch,
  kSnapshotMismatch,     // stray/mismatched snapshot level or end
  kSnapshotCountMismatch,
  kSnapshotCrcMismatch,
  kSnapshotCrossed,      // snapshot rejected because bid >= ask
  kSnapshotInProgress,   // incremental delta ignored while staging
  kInvalidLevel,         // invalid side/price/qty/flags
  kNotSynced,
  kStaleSequence,        // sequence <= last_sequence, ignored
  kSequenceGap,          // gap detected; book marked unsynced
  kCrossedBook,          // delta applied and book is now crossed
};

// Mirrors one symbol's L2 book from gateway::wire market-data messages.
//
// Semantics:
// - Snapshot levels are staged per SnapshotBegin/Level/End and committed
//   atomically only after the level count and levels_crc32 both verify.
//   Zero-qty snapshot levels still participate in the CRC and count; during
//   commit a zero-qty level removes any earlier same-side level at that price
//   and is not inserted into the live book.
// - A crossed snapshot (best bid >= best ask) is rejected (kSnapshotCrossed)
//   and leaves the previous live book untouched.
// - Incremental LevelDelta::qty is the total quantity after the change;
//   qty == 0 or kMarketDeleteFlag removes the level, otherwise it overwrites.
// - Global feed sequence contract: sequence is the gateway's single contiguous
//   feed_seq shared by every LevelDeltaMessage and TradeMessage frame across
//   all symbols. MarketHeartbeatMessage frames are not part of feed_seq and
//   never advance last_sequence. After commit, last_sequence is
//   SnapshotBeginMessage::last_incremental_sequence. While synced and not
//   staging, every LevelDeltaMessage and TradeMessage (even for a foreign
//   symbol) must have sequence == last_sequence + 1: sequence <=
//   last_sequence returns kStaleSequence, and a larger gap marks the book
//   unsynced and returns kSequenceGap. On a contiguous step, a foreign-symbol
//   frame advances last_sequence (to keep the shared feed aligned) while
//   leaving the book and last_update_ns untouched, returning kSymbolMismatch.
//   A same-symbol delta is validated before mutation (invalid payload returns
//   kInvalidLevel without advancing last_sequence), applied, then advances
//   last_sequence. A same-symbol trade advances last_sequence and refreshes
//   last_update_ns. While staging, deltas and trades return
//   kSnapshotInProgress; while unsynced they return kNotSynced; neither
//   advances last_sequence.
// - last_update_ns advances monotonically via std::max(existing,
//   message.timestamp_ns), so out-of-order or zero timestamps never roll it
//   backward.
// - A delta that crosses the live book is still applied (to stay consistent
//   with the feed), sets IsCrossed(), and returns kCrossedBook so risk
//   controls can react. A later delta that uncrosses clears IsCrossed().
// - Failed SnapshotEnd checks discard staging but preserve the prior live
//   book and its synced state.
class LocalBookMirror {
 public:
  explicit LocalBookMirror(trading::SymbolId symbol_id) noexcept;

  LocalBookMirror(const LocalBookMirror&) = delete;
  LocalBookMirror& operator=(const LocalBookMirror&) = delete;
  LocalBookMirror(LocalBookMirror&&) = delete;
  LocalBookMirror& operator=(LocalBookMirror&&) = delete;

  [[nodiscard]] MirrorStatus OnSnapshotBegin(
      const gateway::wire::SnapshotBeginMessage& message);
  [[nodiscard]] MirrorStatus OnSnapshotLevel(
      const gateway::wire::SnapshotLevelMessage& message);
  [[nodiscard]] MirrorStatus OnSnapshotEnd(
      const gateway::wire::SnapshotEndMessage& message);
  [[nodiscard]] MirrorStatus OnLevelDelta(
      const gateway::wire::LevelDeltaMessage& message,
      std::uint64_t sequence);
  [[nodiscard]] MirrorStatus OnTrade(
      const gateway::wire::TradeMessage& message,
      std::uint64_t sequence);
  [[nodiscard]] MirrorStatus OnHeartbeat(
      const gateway::wire::MarketHeartbeatMessage& message);

  // Convenience dispatcher matching IStrategyEventListener::OnMarketData.
  [[nodiscard]] MirrorStatus OnMarketData(
      const gateway::wire::MarketDataMessage& message,
      std::uint64_t sequence);

  [[nodiscard]] trading::SymbolId symbol_id() const noexcept {
    return symbol_id_;
  }
  [[nodiscard]] BookState state() const noexcept;
  [[nodiscard]] bool IsSynced() const noexcept { return synced_; }
  [[nodiscard]] std::uint64_t snapshot_id() const noexcept {
    return snapshot_id_;
  }
  [[nodiscard]] std::uint64_t last_sequence() const noexcept {
    return last_sequence_;
  }
  [[nodiscard]] std::uint64_t last_update_ns() const noexcept {
    return last_update_ns_;
  }

  [[nodiscard]] std::optional<BookLevel> BestBid() const;
  [[nodiscard]] std::optional<BookLevel> BestAsk() const;
  [[nodiscard]] TopOfBook Top() const;
  [[nodiscard]] bool IsCrossed() const noexcept;

  // A never-updated book (last_update_ns == 0) is always stale.
  [[nodiscard]] bool IsStale(std::uint64_t now_ns,
                             std::uint64_t max_age_ns) const noexcept;

  // Fixed-point price units (same scale as trading::Price).
  [[nodiscard]] std::optional<double> MidPrice() const;
  [[nodiscard]] std::optional<trading::Price> Spread() const;

  // Bids descending by price, asks ascending by price.
  [[nodiscard]] std::vector<BookLevel> Bids() const;
  [[nodiscard]] std::vector<BookLevel> Asks() const;

 private:
  struct StagingSnapshot {
    std::uint64_t snapshot_id{0};
    std::uint64_t last_incremental_sequence{0};
    std::uint32_t total_levels{0};
    std::vector<gateway::wire::SnapshotLevelMessage> levels;
  };

  using BidLevels =
      std::map<trading::Price, BookLevel, std::greater<trading::Price>>;
  using AskLevels =
      std::map<trading::Price, BookLevel, std::less<trading::Price>>;

  trading::SymbolId symbol_id_{0};
  bool synced_{false};
  std::uint64_t snapshot_id_{0};
  std::uint64_t last_sequence_{0};
  std::uint64_t last_update_ns_{0};
  BidLevels bids_;
  AskLevels asks_;
  std::optional<StagingSnapshot> staging_;
};

// Exact gateway CRC32 over the 48-byte SnapshotLevelWire payloads in arrival
// order (frame header, sequence, and per-frame checksum excluded).
[[nodiscard]] std::uint32_t ComputeSnapshotLevelsCrc32(
    std::span<const gateway::wire::SnapshotLevelMessage> levels) noexcept;

}  // namespace mm
