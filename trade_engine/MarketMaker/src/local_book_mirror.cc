#include "mm/local_book_mirror.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace mm {
namespace {

bool IsValidSide(trading::Side side) noexcept {
  return side == trading::Side::kBuy || side == trading::Side::kSell;
}

bool IsValidMarketFlags(std::uint8_t flags) noexcept {
  constexpr std::uint8_t kKnown = gateway::wire::kKnownMarketFlags;
  return (flags & static_cast<std::uint8_t>(~kKnown)) == 0;
}

std::optional<BookLevel> MakeTop(const auto& levels) {
  if (levels.empty()) {
    return std::nullopt;
  }
  return levels.begin()->second;
}

}  // namespace

std::uint32_t ComputeSnapshotLevelsCrc32(
    std::span<const gateway::wire::SnapshotLevelMessage> levels) noexcept {
  std::vector<std::byte> payloads;
  payloads.reserve(
      levels.size() * sizeof(gateway::wire::detail::SnapshotLevelWire));
  for (const gateway::wire::SnapshotLevelMessage& level : levels) {
    const gateway::wire::EncodeResult encoded =
        gateway::wire::EncodeMarketDataMessage(level, 0, 0);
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
  return gateway::wire::ComputeCrc32(payloads);
}

LocalBookMirror::LocalBookMirror(trading::SymbolId symbol_id) noexcept
    : symbol_id_(symbol_id) {}

BookState LocalBookMirror::state() const noexcept {
  if (staging_.has_value()) {
    return BookState::kStagingSnapshot;
  }
  return synced_ ? BookState::kSynced : BookState::kUnsynced;
}

MirrorStatus LocalBookMirror::OnSnapshotBegin(
    const gateway::wire::SnapshotBeginMessage& message) {
  if (message.symbol_id != symbol_id_) {
    return MirrorStatus::kSymbolMismatch;
  }
  StagingSnapshot staging;
  staging.snapshot_id = message.snapshot_id;
  staging.last_incremental_sequence = message.last_incremental_sequence;
  staging.total_levels = message.total_levels;
  staging_ = std::move(staging);
  return MirrorStatus::kOk;
}

MirrorStatus LocalBookMirror::OnSnapshotLevel(
    const gateway::wire::SnapshotLevelMessage& message) {
  if (message.symbol_id != symbol_id_) {
    return MirrorStatus::kSymbolMismatch;
  }
  if (!staging_.has_value() ||
      staging_->snapshot_id != message.snapshot_id) {
    return MirrorStatus::kSnapshotMismatch;
  }
  if (!IsValidSide(message.side) || !IsValidMarketFlags(message.flags) ||
      (message.flags & gateway::wire::kMarketDeleteFlag) != 0 ||
      message.price <= 0 || message.qty < 0) {
    return MirrorStatus::kInvalidLevel;
  }
  staging_->levels.push_back(message);
  return MirrorStatus::kOk;
}

MirrorStatus LocalBookMirror::OnSnapshotEnd(
    const gateway::wire::SnapshotEndMessage& message) {
  if (message.symbol_id != symbol_id_) {
    return MirrorStatus::kSymbolMismatch;
  }
  if (!staging_.has_value()) {
    return MirrorStatus::kSnapshotMismatch;
  }
  if (staging_->snapshot_id != message.snapshot_id) {
    return MirrorStatus::kSnapshotMismatch;
  }

  const StagingSnapshot& staging = *staging_;
  if (static_cast<std::size_t>(message.level_count) !=
          staging.levels.size() ||
      static_cast<std::size_t>(staging.total_levels) !=
          staging.levels.size()) {
    staging_.reset();
    return MirrorStatus::kSnapshotCountMismatch;
  }
  if (ComputeSnapshotLevelsCrc32(staging.levels) !=
      message.levels_crc32) {
    staging_.reset();
    return MirrorStatus::kSnapshotCrcMismatch;
  }

  BidLevels new_bids;
  AskLevels new_asks;
  for (const gateway::wire::SnapshotLevelMessage& level :
       staging.levels) {
    if (level.qty == 0) {
      if (level.side == trading::Side::kBuy) {
        new_bids.erase(level.price);
      } else {
        new_asks.erase(level.price);
      }
      continue;
    }
    const BookLevel state{
        .price = level.price,
        .qty = level.qty,
        .order_count = level.order_count,
    };
    if (level.side == trading::Side::kBuy) {
      new_bids[level.price] = state;
    } else {
      new_asks[level.price] = state;
    }
  }
  if (!new_bids.empty() && !new_asks.empty() &&
      new_bids.begin()->first >= new_asks.begin()->first) {
    staging_.reset();
    return MirrorStatus::kSnapshotCrossed;
  }

  const std::uint64_t last_incremental_sequence =
      staging.last_incremental_sequence;
  bids_ = std::move(new_bids);
  asks_ = std::move(new_asks);
  synced_ = true;
  snapshot_id_ = message.snapshot_id;
  last_sequence_ = last_incremental_sequence;
  last_update_ns_ = std::max(last_update_ns_, message.timestamp_ns);
  staging_.reset();
  return MirrorStatus::kOk;
}

MirrorStatus LocalBookMirror::OnLevelDelta(
    const gateway::wire::LevelDeltaMessage& message,
    std::uint64_t sequence) {
  if (staging_.has_value()) {
    return MirrorStatus::kSnapshotInProgress;
  }
  if (!synced_) {
    return MirrorStatus::kNotSynced;
  }
  if (sequence <= last_sequence_) {
    return MirrorStatus::kStaleSequence;
  }
  if (sequence - last_sequence_ != 1) {
    synced_ = false;
    return MirrorStatus::kSequenceGap;
  }
  if (message.symbol_id != symbol_id_) {
    last_sequence_ = sequence;
    return MirrorStatus::kSymbolMismatch;
  }
  if (!IsValidSide(message.side) || !IsValidMarketFlags(message.flags) ||
      message.price <= 0 || message.qty < 0) {
    return MirrorStatus::kInvalidLevel;
  }

  const bool remove =
      message.qty == 0 ||
      (message.flags & gateway::wire::kMarketDeleteFlag) != 0;
  if (message.side == trading::Side::kBuy) {
    if (remove) {
      bids_.erase(message.price);
    } else {
      bids_[message.price] = BookLevel{
          .price = message.price,
          .qty = message.qty,
          .order_count = message.order_count,
      };
    }
  } else {
    if (remove) {
      asks_.erase(message.price);
    } else {
      asks_[message.price] = BookLevel{
          .price = message.price,
          .qty = message.qty,
          .order_count = message.order_count,
      };
    }
  }

  last_sequence_ = sequence;
  last_update_ns_ = std::max(last_update_ns_, message.timestamp_ns);
  return IsCrossed() ? MirrorStatus::kCrossedBook : MirrorStatus::kOk;
}

MirrorStatus LocalBookMirror::OnTrade(
    const gateway::wire::TradeMessage& message,
    std::uint64_t sequence) {
  if (staging_.has_value()) {
    return MirrorStatus::kSnapshotInProgress;
  }
  if (!synced_) {
    return MirrorStatus::kNotSynced;
  }
  if (sequence <= last_sequence_) {
    return MirrorStatus::kStaleSequence;
  }
  if (sequence - last_sequence_ != 1) {
    synced_ = false;
    return MirrorStatus::kSequenceGap;
  }
  last_sequence_ = sequence;
  if (message.symbol_id != symbol_id_) {
    return MirrorStatus::kSymbolMismatch;
  }
  last_update_ns_ = std::max(last_update_ns_, message.timestamp_ns);
  return MirrorStatus::kOk;
}

MirrorStatus LocalBookMirror::OnHeartbeat(
    const gateway::wire::MarketHeartbeatMessage& message) {
  last_update_ns_ = std::max(last_update_ns_, message.timestamp_ns);
  return MirrorStatus::kOk;
}

MirrorStatus LocalBookMirror::OnMarketData(
    const gateway::wire::MarketDataMessage& message,
    std::uint64_t sequence) {
  return std::visit(
      [this, sequence](const auto& value) -> MirrorStatus {
        using Message = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<Message,
                                     gateway::wire::SnapshotBeginMessage>) {
          return OnSnapshotBegin(value);
        } else if constexpr (
            std::is_same_v<Message,
                           gateway::wire::SnapshotLevelMessage>) {
          return OnSnapshotLevel(value);
        } else if constexpr (
            std::is_same_v<Message,
                           gateway::wire::SnapshotEndMessage>) {
          return OnSnapshotEnd(value);
        } else if constexpr (
            std::is_same_v<Message,
                           gateway::wire::LevelDeltaMessage>) {
          return OnLevelDelta(value, sequence);
        } else if constexpr (
            std::is_same_v<Message, gateway::wire::TradeMessage>) {
          return OnTrade(value, sequence);
        } else if constexpr (
            std::is_same_v<Message,
                           gateway::wire::MarketHeartbeatMessage>) {
          return OnHeartbeat(value);
        }
      },
      message);
}

std::optional<BookLevel> LocalBookMirror::BestBid() const {
  return MakeTop(bids_);
}

std::optional<BookLevel> LocalBookMirror::BestAsk() const {
  return MakeTop(asks_);
}

TopOfBook LocalBookMirror::Top() const {
  TopOfBook top;
  top.best_bid = BestBid();
  top.best_ask = BestAsk();
  return top;
}

bool LocalBookMirror::IsCrossed() const noexcept {
  if (bids_.empty() || asks_.empty()) {
    return false;
  }
  return bids_.begin()->first >= asks_.begin()->first;
}

bool LocalBookMirror::IsStale(std::uint64_t now_ns,
                              std::uint64_t max_age_ns) const noexcept {
  if (last_update_ns_ == 0) {
    return true;
  }
  if (now_ns <= last_update_ns_) {
    return false;
  }
  return now_ns - last_update_ns_ > max_age_ns;
}

std::optional<double> LocalBookMirror::MidPrice() const {
  if (bids_.empty() || asks_.empty()) {
    return std::nullopt;
  }
  return (static_cast<double>(bids_.begin()->first) +
          static_cast<double>(asks_.begin()->first)) /
         2.0;
}

std::optional<trading::Price> LocalBookMirror::Spread() const {
  if (bids_.empty() || asks_.empty()) {
    return std::nullopt;
  }
  return asks_.begin()->first - bids_.begin()->first;
}

std::vector<BookLevel> LocalBookMirror::Bids() const {
  std::vector<BookLevel> result;
  result.reserve(bids_.size());
  for (const auto& [price, level] : bids_) {
    (void)price;
    result.push_back(level);
  }
  return result;
}

std::vector<BookLevel> LocalBookMirror::Asks() const {
  std::vector<BookLevel> result;
  result.reserve(asks_.size());
  for (const auto& [price, level] : asks_) {
    (void)price;
    result.push_back(level);
  }
  return result;
}

}  // namespace mm
