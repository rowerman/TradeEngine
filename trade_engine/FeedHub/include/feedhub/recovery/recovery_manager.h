#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <mutex>
#include <thread>
#include <vector>

#include "feedhub/storage/kv_market_store.h"
#include "matchcore/persist/kv_snapshot_store.h"

namespace feedhub {

enum class RecoveryStatus : std::uint8_t {
  kOk,
  kNotFound,
  kInvalidRequest,
  kError,
};

struct BookRecoveryResult {
  RecoveryStatus status{RecoveryStatus::kError};
  matchcore::SnapshotMetadata snapshot;
  std::vector<matchcore::OrderSnapshot> orders;
  std::vector<matchcore::JournalEntry> journal;
};

struct WalRangeResult {
  RecoveryStatus status{RecoveryStatus::kError};
  std::vector<matchcore::JournalEntry> journal;
};

// 异步串行读取 MatchCore 快照和 WAL；KV 客户端必须比本对象存活更久。
class RecoveryManager {
 public:
  explicit RecoveryManager(MarketKvClient& client);
  ~RecoveryManager();

  RecoveryManager(const RecoveryManager&) = delete;
  RecoveryManager& operator=(const RecoveryManager&) = delete;
  RecoveryManager(RecoveryManager&&) = delete;
  RecoveryManager& operator=(RecoveryManager&&) = delete;

  // 返回最新盘口快照及不晚于 resume_seq 的后续 WAL。
  [[nodiscard]] std::future<BookRecoveryResult> RequestBookRecovery(
      trading::SymbolId symbol_id,
      trading::SeqNum resume_seq);

  // 查询闭区间 [start_seq, end_seq] 内该标的的定序命令。
  [[nodiscard]] std::future<WalRangeResult> RequestWalRange(
      trading::SymbolId symbol_id,
      trading::SeqNum start_seq,
      trading::SeqNum end_seq);

 private:
  void Run(std::stop_token stop_token);
  void Enqueue(std::function<void()> task);

  MarketKvClient& client_;
  std::mutex mutex_;
  std::condition_variable wake_;
  std::deque<std::function<void()>> tasks_;
  std::jthread worker_;
};

}  // namespace feedhub
