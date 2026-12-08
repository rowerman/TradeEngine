#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "trading_common/types.h"

namespace matchcore {

// 快照 Key 使用 12 位十进制世代号。
inline constexpr std::uint64_t kMaxSnapshotId = 999999999999ULL;

// 盘口快照元信息，best_bid/best_ask 在对应方向无挂单时为空。
struct SnapshotMetadata {
  std::uint64_t latest_snap_id{0};
  trading::SeqNum last_seq_num{0};
  trading::SeqNum last_feed_seq_num{0};
  std::optional<trading::Price> best_bid;
  std::optional<trading::Price> best_ask;
};

// 快照中的一条活跃挂单。
struct OrderSnapshot {
  trading::SeqNum seq_num{0};
  trading::OrderId order_id{0};
  trading::AccountId account_id{0};
  trading::Price price{0};
  trading::Qty leaves_qty{0};
  trading::Side side{trading::Side::kBuy};
};

// 快照位点之后的一条增量命令。
struct JournalEntry {
  trading::SeqNum seq_num{0};
  std::vector<std::byte> command;
};

enum class SnapshotKvGetStatus {
  kOk,
  kNotFound,
  kError,
};

enum class SnapshotKvMutationType {
  kPut,
  kDelete,
};

struct SnapshotKvMutation {
  SnapshotKvMutationType type{SnapshotKvMutationType::kPut};
  std::string key;
  std::string value;
};

struct SnapshotKvEntry {
  std::string key;
  std::string value;
};

// 快照存储使用的 KV 端口；生产实现可适配 RaftProxy::KvBackendClient。
class SnapshotKvClient {
 public:
  virtual ~SnapshotKvClient() = default;

  virtual SnapshotKvGetStatus Get(std::string_view key,
                                  std::string* value) = 0;
  virtual bool Apply(std::span<const SnapshotKvMutation> mutations) = 0;
  virtual bool Scan(std::string_view start_key, std::string_view end_key,
                    std::vector<SnapshotKvEntry>* entries) = 0;
};

class SnapshotBackend {
 public:
  virtual ~SnapshotBackend() = default;

  // 写完整个新世代后更新 meta；feed_seq_num 写入快照位点元信息。
  virtual bool SaveSnapshot(trading::SymbolId symbol_id,
                            std::uint64_t snap_id,
                            trading::SeqNum seq_num,
                            trading::SeqNum feed_seq_num,
                            std::span<const OrderSnapshot> orders) = 0;
  virtual bool CleanupOldSnapshot(trading::SymbolId symbol_id,
                                  std::uint64_t old_snap_id) = 0;
  virtual bool AppendJournal(trading::SymbolId symbol_id,
                             trading::SeqNum seq_num,
                             std::span<const std::byte> command) = 0;
  virtual bool LoadLatest(
      trading::SymbolId symbol_id, SnapshotMetadata* metadata,
      std::vector<OrderSnapshot>* orders,
      std::vector<JournalEntry>* journal) = 0;
};

// 按世代号组织快照订单和 WAL 的 KV 持久化后端。
class KvSnapshotStore final : public SnapshotBackend {
 public:
  explicit KvSnapshotStore(SnapshotKvClient& client) : client_(client) {}

  bool SaveSnapshot(trading::SymbolId symbol_id, std::uint64_t snap_id,
                    trading::SeqNum seq_num,
                    trading::SeqNum feed_seq_num,
                    std::span<const OrderSnapshot> orders) override;
  bool CleanupOldSnapshot(trading::SymbolId symbol_id,
                          std::uint64_t old_snap_id) override;
  bool AppendJournal(trading::SymbolId symbol_id,
                     trading::SeqNum seq_num,
                     std::span<const std::byte> command) override;
  bool LoadLatest(trading::SymbolId symbol_id,
                  SnapshotMetadata* metadata,
                  std::vector<OrderSnapshot>* orders,
                  std::vector<JournalEntry>* journal) override;

 private:
  SnapshotKvClient& client_;
};

}  // namespace matchcore
