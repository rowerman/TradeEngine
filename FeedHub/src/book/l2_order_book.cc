#include "feedhub/book/l2_order_book.h"

#include <algorithm>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace feedhub {

namespace {

[[nodiscard]] bool IsValidSide(trading::Side side) noexcept {
  return side == trading::Side::kBuy || side == trading::Side::kSell;
}

[[nodiscard]] bool IsValidDeltaShape(
    const trading::L2LevelDelta& delta) noexcept {
  return delta.price > 0 && delta.new_total_qty >= 0 &&
         IsValidSide(delta.side) &&
         ((delta.new_total_qty == 0 &&
           delta.new_order_count == 0) ||
          (delta.new_total_qty > 0 &&
           delta.new_order_count > 0));
}

[[nodiscard]] L2Snapshot MakeEmptySnapshot(
    trading::SymbolId symbol_id) {
  L2Snapshot snapshot;
  snapshot.symbol_id = symbol_id;
  return snapshot;
}

}  // namespace

L2OrderBook::L2OrderBook(trading::SymbolId symbol_id) noexcept
    : symbol_id_(symbol_id),
      published_snapshot_(MakeEmptySnapshot(symbol_id)),
      snapshots_(published_snapshot_) {}

bool L2OrderBook::ApplyDelta(
    const trading::L2LevelDelta& delta,
    trading::SeqNum feed_seq_num,
    std::uint64_t timestamp_ns) {
  return ApplyDeltaInternal(
      delta, feed_seq_num, timestamp_ns, true);
}

bool L2OrderBook::ApplyDeltaAuthoritative(
    const trading::L2LevelDelta& delta,
    trading::SeqNum feed_seq_num,
    std::uint64_t timestamp_ns) {
  return ApplyDeltaInternal(
      delta, feed_seq_num, timestamp_ns, false);
}

bool L2OrderBook::ApplyDeltaInternal(
    const trading::L2LevelDelta& delta,
    trading::SeqNum feed_seq_num,
    std::uint64_t timestamp_ns, bool reject_crossed) {
  if (delta.symbol_id != symbol_id_ || !IsValidDeltaShape(delta)) {
    return false;
  }

  std::optional<L2Snapshot> callback_snapshot;
  L2SnapshotCallback callback;
  {
    std::unique_lock lock{writer_mutex_};
    if (state_.load(std::memory_order_relaxed) ==
        L2BookState::kRecovering) {
      if (feed_seq_num <= last_feed_seq_num_ ||
          (!pending_deltas_.empty() &&
           feed_seq_num <= pending_deltas_.back().feed_seq_num)) {
        return false;
      }
      pending_deltas_.push_back({
          .delta = delta,
          .feed_seq_num = feed_seq_num,
          .timestamp_ns = timestamp_ns,
      });
      pending_delta_count_.store(
          pending_deltas_.size(), std::memory_order_release);
      return true;
    }

    const bool affects_top =
        DeltaAffectsTopN(delta);
    if (!ApplyDeltaToLevels(
            delta, &bids_, &asks_, reject_crossed)) {
      return false;
    }

    last_feed_seq_num_ = feed_seq_num;
    timestamp_ns_ = timestamp_ns;
    if (affects_top) {
      published_snapshot_ = BuildSnapshotLocked();
    } else {
      published_snapshot_.last_feed_seq_num = feed_seq_num;
      published_snapshot_.timestamp_ns = timestamp_ns;
    }
    snapshots_.Update(published_snapshot_);

    if (snapshot_callback_ && snapshot_interval_ns_ > 0) {
      constexpr std::uint64_t kMax =
          std::numeric_limits<std::uint64_t>::max();
      if (next_snapshot_time_ns_ == 0) {
        next_snapshot_time_ns_ =
            timestamp_ns > kMax - snapshot_interval_ns_
                ? kMax
                : timestamp_ns + snapshot_interval_ns_;
      }
      if (timestamp_ns >= next_snapshot_time_ns_) {
        callback_snapshot = published_snapshot_;
        callback = snapshot_callback_;
        if (next_snapshot_time_ns_ != kMax) {
          const std::uint64_t elapsed =
              timestamp_ns - next_snapshot_time_ns_;
          const std::uint64_t periods =
              elapsed / snapshot_interval_ns_ + 1;
          const std::uint64_t remaining =
              (kMax - next_snapshot_time_ns_) / snapshot_interval_ns_;
          next_snapshot_time_ns_ =
              periods > remaining
                  ? kMax
                  : next_snapshot_time_ns_ +
                        periods * snapshot_interval_ns_;
        }
      }
    }
  }

  // 回调在写锁外执行，允许策略直接读取当前盘口。
  if (callback_snapshot.has_value() && callback) {
    callback(*callback_snapshot);
  }
  return true;
}

void L2OrderBook::BeginRecovery() {
  std::unique_lock lock{writer_mutex_};
  if (state_.load(std::memory_order_relaxed) ==
      L2BookState::kRecovering) {
    return;
  }
  state_.store(L2BookState::kRecovering, std::memory_order_release);
  pending_deltas_.clear();
  pending_delta_count_.store(0, std::memory_order_release);
  published_snapshot_ = MakeEmptySnapshot(symbol_id_);
  snapshots_.Update(published_snapshot_);
  next_snapshot_time_ns_ = 0;
}

bool L2OrderBook::CompleteRecovery(
    std::span<const trading::L2LevelDelta> snapshot_levels,
    trading::SeqNum snapshot_feed_seq_num,
    std::uint64_t timestamp_ns,
    std::span<const L2RecoveryDelta> recovered_deltas) {
  BidLevels rebuilt_bids;
  AskLevels rebuilt_asks;
  if (!BuildLevelsFromSnapshot(
          snapshot_levels, &rebuilt_bids, &rebuilt_asks)) {
    return false;
  }

  std::unique_lock lock{writer_mutex_};
  if (state_.load(std::memory_order_relaxed) !=
      L2BookState::kRecovering) {
    return false;
  }

  std::vector<L2RecoveryDelta> merged;
  merged.reserve(recovered_deltas.size() + pending_deltas_.size());
  for (const L2RecoveryDelta& event : recovered_deltas) {
    if (event.delta.symbol_id != symbol_id_ ||
        !IsValidDeltaShape(event.delta)) {
      return false;
    }
    if (event.feed_seq_num > snapshot_feed_seq_num) {
      merged.push_back(event);
    }
  }
  for (const L2RecoveryDelta& event : pending_deltas_) {
    if (event.feed_seq_num > snapshot_feed_seq_num) {
      merged.push_back(event);
    }
  }
  std::stable_sort(
      merged.begin(), merged.end(),
      [](const L2RecoveryDelta& lhs, const L2RecoveryDelta& rhs) {
        return lhs.feed_seq_num < rhs.feed_seq_num;
      });

  trading::SeqNum last_seq = snapshot_feed_seq_num;
  std::uint64_t last_timestamp = timestamp_ns;
  for (const L2RecoveryDelta& event : merged) {
    if (event.feed_seq_num <= last_seq ||
        !ApplyDeltaToLevels(
            event.delta, &rebuilt_bids, &rebuilt_asks, true)) {
      return false;
    }
    last_seq = event.feed_seq_num;
    last_timestamp = event.timestamp_ns;
  }

  bids_ = std::move(rebuilt_bids);
  asks_ = std::move(rebuilt_asks);
  last_feed_seq_num_ = last_seq;
  timestamp_ns_ = last_timestamp;
  published_snapshot_ = BuildSnapshotLocked();
  snapshots_.Update(published_snapshot_);
  pending_deltas_.clear();
  pending_delta_count_.store(0, std::memory_order_release);
  state_.store(L2BookState::kNormal, std::memory_order_release);
  next_snapshot_time_ns_ = 0;
  return true;
}

L2Snapshot L2OrderBook::GetTopN(std::size_t depth) const {
  if (depth == 0 || depth > kMaxL2Depth) {
    throw std::invalid_argument("L2 查询深度必须在 1 到 10 之间");
  }

  L2Snapshot snapshot;
  {
    const auto current = snapshots_.AcquireRead();
    snapshot = *current;
  }
  snapshot.bid_count = std::min(snapshot.bid_count, depth);
  snapshot.ask_count = std::min(snapshot.ask_count, depth);
  std::fill(snapshot.bids.begin() + snapshot.bid_count, snapshot.bids.end(),
            L2Level{});
  std::fill(snapshot.asks.begin() + snapshot.ask_count, snapshot.asks.end(),
            L2Level{});
  return snapshot;
}

std::optional<trading::Price> L2OrderBook::BestBid() const {
  const auto snapshot = snapshots_.AcquireRead();
  return snapshot->bid_count == 0
             ? std::nullopt
             : std::optional<trading::Price>(snapshot->bids[0].price);
}

std::optional<trading::Price> L2OrderBook::BestAsk() const {
  const auto snapshot = snapshots_.AcquireRead();
  return snapshot->ask_count == 0
             ? std::nullopt
             : std::optional<trading::Price>(snapshot->asks[0].price);
}

std::optional<double> L2OrderBook::MidPrice() const {
  const auto snapshot = snapshots_.AcquireRead();
  if (snapshot->bid_count == 0 || snapshot->ask_count == 0) {
    return std::nullopt;
  }
  return (static_cast<double>(snapshot->bids[0].price) +
          static_cast<double>(snapshot->asks[0].price)) /
         2.0;
}

std::optional<trading::Price> L2OrderBook::Spread() const {
  const auto snapshot = snapshots_.AcquireRead();
  if (snapshot->bid_count == 0 || snapshot->ask_count == 0) {
    return std::nullopt;
  }
  return snapshot->asks[0].price - snapshot->bids[0].price;
}

void L2OrderBook::SetSnapshotCallback(
    L2SnapshotCallback callback,
    std::chrono::nanoseconds interval) {
  if (callback && interval.count() <= 0) {
    throw std::invalid_argument("L2 切片周期必须为正数");
  }

  std::unique_lock lock{writer_mutex_};
  snapshot_callback_ = std::move(callback);
  snapshot_interval_ns_ =
      snapshot_callback_
          ? static_cast<std::uint64_t>(interval.count())
          : 0;
  next_snapshot_time_ns_ = 0;
}

bool L2OrderBook::ResetFromSnapshot(
    std::span<const trading::L2LevelDelta> levels,
    trading::SeqNum feed_seq_num,
    std::uint64_t timestamp_ns) {
  BidLevels bids;
  AskLevels asks;
  if (!BuildLevelsFromSnapshot(levels, &bids, &asks)) {
    return false;
  }

  std::unique_lock lock{writer_mutex_};
  bids_ = std::move(bids);
  asks_ = std::move(asks);
  last_feed_seq_num_ = feed_seq_num;
  timestamp_ns_ = timestamp_ns;
  published_snapshot_ = BuildSnapshotLocked();
  snapshots_.Update(published_snapshot_);
  pending_deltas_.clear();
  pending_delta_count_.store(0, std::memory_order_release);
  state_.store(L2BookState::kNormal, std::memory_order_release);
  next_snapshot_time_ns_ = 0;
  return true;
}

trading::SymbolId L2OrderBook::symbol_id() const noexcept {
  return symbol_id_;
}

L2BookState L2OrderBook::state() const {
  return state_.load(std::memory_order_acquire);
}

std::size_t L2OrderBook::pending_delta_count() const {
  return pending_delta_count_.load(std::memory_order_acquire);
}

bool L2OrderBook::BuildLevelsFromSnapshot(
    std::span<const trading::L2LevelDelta> levels,
    BidLevels* bids,
    AskLevels* asks) const {
  if (bids == nullptr || asks == nullptr) {
    return false;
  }
  for (const trading::L2LevelDelta& level : levels) {
    if (level.symbol_id != symbol_id_ || level.price <= 0 ||
        level.new_total_qty <= 0 || level.new_order_count == 0 ||
        !IsValidSide(level.side)) {
      return false;
    }
    LevelState state{
        .total_qty = level.new_total_qty,
        .order_count = level.new_order_count,
    };
    const bool inserted =
        level.side == trading::Side::kBuy
            ? bids->emplace(level.price, state).second
            : asks->emplace(level.price, state).second;
    if (!inserted) {
      return false;
    }
  }
  return bids->empty() || asks->empty() ||
         bids->begin()->first < asks->begin()->first;
}

bool L2OrderBook::ApplyDeltaToLevels(
    const trading::L2LevelDelta& delta,
    BidLevels* bids,
    AskLevels* asks, bool reject_crossed) {
  if (reject_crossed && delta.new_total_qty > 0) {
    if (delta.side == trading::Side::kBuy && !asks->empty() &&
        delta.price >= asks->begin()->first) {
      return false;
    }
    if (delta.side == trading::Side::kSell && !bids->empty() &&
        delta.price <= bids->begin()->first) {
      return false;
    }
  }

  if (delta.new_total_qty == 0) {
    if (delta.side == trading::Side::kBuy) {
      bids->erase(delta.price);
    } else {
      asks->erase(delta.price);
    }
  } else {
    LevelState& level = delta.side == trading::Side::kBuy
                            ? (*bids)[delta.price]
                            : (*asks)[delta.price];
    level.total_qty = delta.new_total_qty;
    level.order_count = delta.new_order_count;
  }
  return true;
}

bool L2OrderBook::DeltaAffectsTopN(
    const trading::L2LevelDelta& delta) const {
  // 只有变动档位可能进入 Top-10 时才扫描订单簿重建快照。
  if (delta.side == trading::Side::kBuy) {
    if (published_snapshot_.bid_count < kMaxL2Depth) {
      return true;
    }
    return delta.price >=
           published_snapshot_.bids[kMaxL2Depth - 1].price;
  }

  if (published_snapshot_.ask_count < kMaxL2Depth) {
    return true;
  }
  return delta.price <=
         published_snapshot_.asks[kMaxL2Depth - 1].price;
}

L2Snapshot L2OrderBook::BuildSnapshotLocked() const {
  L2Snapshot snapshot;
  snapshot.symbol_id = symbol_id_;
  snapshot.last_feed_seq_num = last_feed_seq_num_;
  snapshot.timestamp_ns = timestamp_ns_;
  for (const auto& [price, level] : bids_) {
    if (snapshot.bid_count == kMaxL2Depth) {
      break;
    }
    snapshot.bids[snapshot.bid_count++] = {
        .price = price,
        .total_qty = level.total_qty,
        .order_count = level.order_count,
    };
  }
  for (const auto& [price, level] : asks_) {
    if (snapshot.ask_count == kMaxL2Depth) {
      break;
    }
    snapshot.asks[snapshot.ask_count++] = {
        .price = price,
        .total_qty = level.total_qty,
        .order_count = level.order_count,
    };
  }
  return snapshot;
}

}  // namespace feedhub

