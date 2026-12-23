#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "feedhub/aggregator/bar_aggregator.h"
#include "feedhub/book/l2_order_book.h"
#include "trading_common/types.h"

namespace feedhub {

enum class MarketKvGetStatus {
  kOk,
  kNotFound,
  kError,
};

enum class MarketKvMutationType {
  kPut,
  kDelete,
};

struct MarketKvMutation {
  MarketKvMutationType type{MarketKvMutationType::kPut};
  std::string key;
  std::string value;
};

struct MarketKvEntry {
  std::string key;
  std::string value;
};

// 行情归档使用的同步 KV 端口；Apply 将一次调用视为一个逻辑批次。
class MarketKvClient {
 public:
  virtual ~MarketKvClient() = default;

  virtual MarketKvGetStatus Get(
      std::string_view key, std::string* value) = 0;
  virtual bool Apply(
      std::span<const MarketKvMutation> mutations) = 0;
  virtual bool Scan(
      std::string_view start_key,
      std::string_view end_key,
      std::vector<MarketKvEntry>* entries) = 0;
};

struct MarketTickRecord {
  trading::SymbolId symbol_id{0};
  std::uint64_t timestamp_ns{0};
  trading::SeqNum feed_seq_num{0};
  trading::Price price{0};
  trading::Qty qty{0};
  trading::Side aggressor_side{trading::Side::kBuy};
};

struct FeedCheckpoint {
  trading::SeqNum last_feed_seq_num{0};
  std::uint64_t timestamp_ns{0};
};

struct MarketGapRange {
  trading::SeqNum start_seq{0};
  trading::SeqNum end_seq{0};
};

// 冷路径行情归档；查询时间范围均为半开区间 [start_ts, end_ts)。
class KvMarketStore {
 public:
  explicit KvMarketStore(MarketKvClient& client) noexcept;

  KvMarketStore(const KvMarketStore&) = delete;
  KvMarketStore& operator=(const KvMarketStore&) = delete;
  KvMarketStore(KvMarketStore&&) = delete;
  KvMarketStore& operator=(KvMarketStore&&) = delete;

  [[nodiscard]] bool WriteL2SnapshotsBatch(
      std::span<const L2Snapshot> snapshots);
  [[nodiscard]] bool QueryL2Snapshots(
      trading::SymbolId symbol_id,
      std::uint64_t start_ts_ns,
      std::uint64_t end_ts_ns,
      std::size_t limit,
      std::vector<L2Snapshot>* snapshots) const;

  [[nodiscard]] bool WriteBarsBatch(
      std::span<const OhlcvBar> bars);
  [[nodiscard]] bool QueryBars(
      trading::SymbolId symbol_id,
      BarPeriod period,
      std::uint64_t start_ts_ns,
      std::uint64_t end_ts_ns,
      std::size_t limit,
      std::vector<OhlcvBar>* bars) const;

  [[nodiscard]] bool WriteTicksBatch(
      std::span<const MarketTickRecord> ticks);
  [[nodiscard]] bool QueryTicks(
      trading::SymbolId symbol_id,
      std::uint64_t start_ts_ns,
      std::uint64_t end_ts_ns,
      std::size_t limit,
      std::vector<MarketTickRecord>* ticks) const;

  // 写入指定行情源的单调断点；序列号或行情时间回退时拒绝。
  [[nodiscard]] bool UpdateCheckpoint(
      std::string_view feed_id,
      const FeedCheckpoint& checkpoint);
  [[nodiscard]] bool ReadCheckpoint(
      std::string_view feed_id,
      FeedCheckpoint* checkpoint,
      bool* found) const;

  // 登记尚未补录的闭区间，自动合并重叠或相邻区间。
  [[nodiscard]] bool RegisterGap(
      std::string_view feed_id,
      trading::SeqNum start_seq,
      trading::SeqNum end_seq);
  [[nodiscard]] bool PendingGaps(
      std::string_view feed_id,
      std::vector<MarketGapRange>* gaps) const;

  // 裁剪已补录范围，支持分多次完成同一个断档。
  [[nodiscard]] bool ResolveGap(
      std::string_view feed_id,
      trading::SeqNum start_seq,
      trading::SeqNum end_seq);

 private:
  MarketKvClient& client_;
  mutable std::mutex gaps_mutex_;
  std::map<std::string, std::vector<MarketGapRange>> pending_gaps_;
};

}  // namespace feedhub
