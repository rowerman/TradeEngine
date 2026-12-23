#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "omsledger/coro/report_dispatcher.h"
#include "omsledger/storage/raftproxy_txn_store.h"

namespace oms {

enum class LedgerReadStatus {
  kFound,
  kNotFound,
  kRetryable,
  kStorageError,
};

struct LedgerReadResult {
  LedgerReadStatus status{LedgerReadStatus::kNotFound};
  std::string value;
  std::string message;
};

enum class LedgerOpenStatus {
  kOpened,
  kRetryable,
  kStorageError,
};

// 事务写缓冲只在 Commit() 成功后可见。
class LedgerTransaction {
 public:
  virtual ~LedgerTransaction() = default;

  virtual LedgerReadResult Get(std::string_view key) = 0;
  virtual bool Put(std::string_view key, std::string value) = 0;
  virtual LedgerScanResult ScanPrefix(std::string_view prefix) = 0;

  enum class CommitStatus {
    kCommitted,
    kRetryable,
    kStorageError,
  };
  virtual CommitStatus Commit() = 0;
};

struct LedgerOpenResult {
  LedgerOpenStatus status{LedgerOpenStatus::kStorageError};
  std::string message;
  std::unique_ptr<LedgerTransaction> transaction;
};

class LedgerTransactionFactory {
 public:
  virtual ~LedgerTransactionFactory() = default;
  virtual LedgerOpenResult Begin() = 0;
};

struct SettlementOptions {
  std::uint32_t max_attempts{80};
  std::chrono::milliseconds retry_delay{100};
};

enum class SettlementStatus {
  kApplied,
  kDuplicate,
  kInvalidRequest,
  kInconsistentLedger,
  kStorageError,
  kRetryExhausted,
};

struct SettlementResult {
  SettlementStatus status{SettlementStatus::kStorageError};
  std::uint32_t attempts{0};
  std::string message;

  [[nodiscard]] bool ok() const noexcept {
    return status == SettlementStatus::kApplied ||
           status == SettlementStatus::kDuplicate;
  }
};

// 在单个 MVCC 事务内完成一笔双边成交清算。
class SettlementEngine {
 public:
  explicit SettlementEngine(
      LedgerTransactionFactory& transaction_factory,
      SettlementOptions options = {});

  SettlementResult Settle(const TradeSettlementRequest& request);

 private:
  struct AttemptResult {
    SettlementStatus status{SettlementStatus::kStorageError};
    bool retryable{false};
    std::string message;
  };

  AttemptResult SettleAttempt(
      const TradeSettlementRequest& request);
  static AttemptResult ReadFailure(
      LedgerReadStatus status, std::string key,
      std::string detail = {});

  LedgerTransactionFactory& transaction_factory_;
  SettlementOptions options_;
};

struct RaftProxyTransactionOptions {
  std::string pd_endpoint;
  std::vector<std::string> pd_endpoints;
  std::uint64_t rpc_timeout_ms{2000};
  std::uint32_t max_attempts{50};
  std::uint64_t initial_backoff_ms{10};
  std::uint64_t max_backoff_ms{250};
  std::uint64_t lock_ttl_ms{3000};
};

// 生产事务工厂；实例析构时停止内部 EventLoop。
std::unique_ptr<LedgerTransactionFactory>
CreateRaftProxyTransactionFactory(
    RaftProxyTransactionOptions options);

}  // namespace oms
