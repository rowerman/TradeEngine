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

}  // namespace

L2OrderBook::L2OrderBook(trading::SymbolId symbol_id) noexcept
    : symbol_id_(symbol_id) {
  top_snapshot_.symbol_id = symbol_id;
}

bool L2OrderBook::ApplyDelta(
    const trading::L2LevelDelta& delta,
    trading::SeqNum feed_seq_num,
    std::uint64_t timestamp_ns) {
  if (delta.symbol_id != symbol_id_ || delta.price <= 0 ||
      delta.new_total_qty < 0 || !IsValidSide(delta.side) ||
      (delta.new_total_qty == 0 && delta.new_order_count != 0) ||
      (delta.new_total_qty > 0 && delta.new_order_count == 0)) {
    return false;
  }

  std::optional<L2Snapshot> callback_snapshot;
  L2SnapshotCallback callback;
  {
    std::unique_lock lock{mutex_};
    if (delta.new_total_qty > 0) {
      if (delta.side == trading::Side::kBuy && !asks_.empty() &&
          delta.price >= asks_.begin()->first) {
        return false;
      }
      if (delta.side == trading::Side::kSell && !bids_.empty() &&
          delta.price <= bids_.begin()->first) {
        return false;
      }
    }

    if (delta.new_total_qty == 0) {
      if (delta.side == trading::Side::kBuy) {
        bids_.erase(delta.price);
      } else {
        asks_.erase(delta.price);
      }
    } else {
      LevelState& level = delta.side == trading::Side::kBuy
                              ? bids_[delta.price]
                              : asks_[delta.price];
      level.total_qty = delta.new_total_qty;
      level.order_count = delta.new_order_count;
    }

    last_feed_seq_num_ = feed_seq_num;
    timestamp_ns_ = timestamp_ns;
    top_snapshot_ = BuildSnapshotLocked();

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
        callback_snapshot = top_snapshot_;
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

  // 回调在锁外执行，允许策略直接读取当前盘口。
  if (callback_snapshot.has_value() && callback) {
    callback(*callback_snapshot);
  }
  return true;
}

L2Snapshot L2OrderBook::GetTopN(std::size_t depth) const {
  if (depth == 0 || depth > kMaxL2Depth) {
    throw std::invalid_argument("L2 查询深度必须在 1 到 10 之间");
  }

  std::shared_lock lock{mutex_};
  L2Snapshot snapshot = top_snapshot_;
  snapshot.bid_count = std::min(snapshot.bid_count, depth);
  snapshot.ask_count = std::min(snapshot.ask_count, depth);
  std::fill(snapshot.bids.begin() + snapshot.bid_count, snapshot.bids.end(),
            L2Level{});
  std::fill(snapshot.asks.begin() + snapshot.ask_count, snapshot.asks.end(),
            L2Level{});
  return snapshot;
}

std::optional<trading::Price> L2OrderBook::BestBid() const {
  std::shared_lock lock{mutex_};
  return bids_.empty()
             ? std::nullopt
             : std::optional<trading::Price>(bids_.begin()->first);
}

std::optional<trading::Price> L2OrderBook::BestAsk() const {
  std::shared_lock lock{mutex_};
  return asks_.empty()
             ? std::nullopt
             : std::optional<trading::Price>(asks_.begin()->first);
}

std::optional<double> L2OrderBook::MidPrice() const {
  std::shared_lock lock{mutex_};
  if (bids_.empty() || asks_.empty()) {
    return std::nullopt;
  }
  return (static_cast<double>(bids_.begin()->first) +
          static_cast<double>(asks_.begin()->first)) /
         2.0;
}

std::optional<trading::Price> L2OrderBook::Spread() const {
  std::shared_lock lock{mutex_};
  if (bids_.empty() || asks_.empty()) {
    return std::nullopt;
  }
  return asks_.begin()->first - bids_.begin()->first;
}

void L2OrderBook::SetSnapshotCallback(
    L2SnapshotCallback callback,
    std::chrono::nanoseconds interval) {
  if (callback && interval.count() <= 0) {
    throw std::invalid_argument("L2 切片周期必须为正数");
  }

  std::unique_lock lock{mutex_};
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
  for (const auto& level : levels) {
    if (level.symbol_id != symbol_id_ || level.price <= 0 ||
        level.new_total_qty <= 0 || level.new_order_count == 0 ||
        !IsValidSide(level.side)) {
      return false;
    }

    // 快照内禁止重复档位，避免后值覆盖前值造成歧义。
    LevelState state{
        .total_qty = level.new_total_qty,
        .order_count = level.new_order_count,
    };
    const bool inserted =
        level.side == trading::Side::kBuy
            ? bids.emplace(level.price, state).second
            : asks.emplace(level.price, state).second;
    if (!inserted) {
      return false;
    }
  }
  if (!bids.empty() && !asks.empty() &&
      bids.begin()->first >= asks.begin()->first) {
    return false;
  }

  std::unique_lock lock{mutex_};
  bids_ = std::move(bids);
  asks_ = std::move(asks);
  last_feed_seq_num_ = feed_seq_num;
  timestamp_ns_ = timestamp_ns;
  top_snapshot_ = BuildSnapshotLocked();
  next_snapshot_time_ns_ = 0;
  return true;
}

trading::SymbolId L2OrderBook::symbol_id() const noexcept {
  return symbol_id_;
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

