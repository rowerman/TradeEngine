#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

#include "feedhub/common/double_buffer.h"
#include "trading_common/events.h"
#include "trading_common/types.h"

namespace feedhub {

inline constexpr std::size_t kMaxL2Depth = 10;

struct L2Level {
  trading::Price price{0};
  trading::Qty total_qty{0};
  std::uint32_t order_count{0};
};

struct L2Snapshot {
  trading::SymbolId symbol_id{0};
  trading::SeqNum last_feed_seq_num{0};
  std::uint64_t timestamp_ns{0};
  std::size_t bid_count{0};
  std::size_t ask_count{0};
  std::array<L2Level, kMaxL2Depth> bids{};
  std::array<L2Level, kMaxL2Depth> asks{};
};

using L2SnapshotCallback = std::function<void(const L2Snapshot&)>;

enum class L2BookState : std::uint8_t {
  kNormal,
  kRecovering,
};

struct L2RecoveryDelta {
  trading::L2LevelDelta delta;
  trading::SeqNum feed_seq_num{0};
  std::uint64_t timestamp_ns{0};
};

// 维护单一标的的 Top-10 L2 盘口镜像；写操作串行，查询路径无锁。
class L2OrderBook {
 public:
  explicit L2OrderBook(trading::SymbolId symbol_id) noexcept;

  L2OrderBook(const L2OrderBook&) = delete;
  L2OrderBook& operator=(const L2OrderBook&) = delete;
  L2OrderBook(L2OrderBook&&) = delete;
  L2OrderBook& operator=(L2OrderBook&&) = delete;

  // 应用一条聚合档位增量；删除帧不要求目标档位预先存在。
  [[nodiscard]] bool ApplyDelta(
      const trading::L2LevelDelta& delta,
      trading::SeqNum feed_seq_num,
      std::uint64_t timestamp_ns);

  // 应用本地撮合器发出的权威增量，允许集合竞价帧序列短暂跨价。
  [[nodiscard]] bool ApplyDeltaAuthoritative(
      const trading::L2LevelDelta& delta,
      trading::SeqNum feed_seq_num,
      std::uint64_t timestamp_ns);

  // 进入恢复状态；后续增量暂存，实时查询返回空盘口。
  void BeginRecovery();

  // 用恢复快照及 WAL 补算事件重建，并合并实时暂存增量。
  [[nodiscard]] bool CompleteRecovery(
      std::span<const trading::L2LevelDelta> snapshot_levels,
      trading::SeqNum snapshot_feed_seq_num,
      std::uint64_t timestamp_ns,
      std::span<const L2RecoveryDelta> recovered_deltas);

  // 无锁返回独立的 Top-N 快照副本，深度范围为 1 到 10。
  [[nodiscard]] L2Snapshot GetTopN(
      std::size_t depth = kMaxL2Depth) const;

  [[nodiscard]] std::optional<trading::Price> BestBid() const;
  [[nodiscard]] std::optional<trading::Price> BestAsk() const;
  [[nodiscard]] std::optional<double> MidPrice() const;
  [[nodiscard]] std::optional<trading::Price> Spread() const;

  // 空回调用于关闭切片；非空回调要求正采样周期。
  void SetSnapshotCallback(
      L2SnapshotCallback callback,
      std::chrono::nanoseconds interval);

  // 完整校验后原子替换盘口；失败时不修改现有状态。
  [[nodiscard]] bool ResetFromSnapshot(
      std::span<const trading::L2LevelDelta> levels,
      trading::SeqNum feed_seq_num,
      std::uint64_t timestamp_ns);

  [[nodiscard]] trading::SymbolId symbol_id() const noexcept;
  [[nodiscard]] L2BookState state() const;
  [[nodiscard]] std::size_t pending_delta_count() const;

 private:
  struct LevelState {
    trading::Qty total_qty{0};
    std::uint32_t order_count{0};
  };

  using BidLevels =
      std::map<trading::Price, LevelState, std::greater<trading::Price>>;
  using AskLevels =
      std::map<trading::Price, LevelState, std::less<trading::Price>>;

  [[nodiscard]] bool BuildLevelsFromSnapshot(
      std::span<const trading::L2LevelDelta> levels,
      BidLevels* bids,
      AskLevels* asks) const;
  [[nodiscard]] static bool ApplyDeltaToLevels(
      const trading::L2LevelDelta& delta,
      BidLevels* bids,
      AskLevels* asks, bool reject_crossed);
  [[nodiscard]] bool ApplyDeltaInternal(
      const trading::L2LevelDelta& delta,
      trading::SeqNum feed_seq_num,
      std::uint64_t timestamp_ns,
      bool reject_crossed);
  [[nodiscard]] bool DeltaAffectsTopN(
      const trading::L2LevelDelta& delta) const;
  [[nodiscard]] L2Snapshot BuildSnapshotLocked() const;

  const trading::SymbolId symbol_id_;
  mutable std::mutex writer_mutex_;
  BidLevels bids_;
  AskLevels asks_;
  trading::SeqNum last_feed_seq_num_{0};
  std::uint64_t timestamp_ns_{0};
  L2Snapshot published_snapshot_;
  DoubleBuffer<L2Snapshot> snapshots_;
  L2SnapshotCallback snapshot_callback_;
  std::uint64_t snapshot_interval_ns_{0};
  std::uint64_t next_snapshot_time_ns_{0};
  std::atomic<L2BookState> state_{L2BookState::kNormal};
  std::vector<L2RecoveryDelta> pending_deltas_;
  std::atomic<std::size_t> pending_delta_count_{0};
};

}  // namespace feedhub

