#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>

#include "omsledger/clearing/settlement_engine.h"
#include "omsledger/coro/order_pipeline.h"

namespace oms {

struct LedgerWorkingOrderStoreOptions {
  std::uint32_t max_attempts{80};
  std::chrono::milliseconds retry_delay{10};
};

// 在单个 MVCC 事务内持久化一批新单 Working 状态及资金、持仓冻结。
class LedgerWorkingOrderStore final : public OrderWorkingStore {
 public:
  explicit LedgerWorkingOrderStore(
      LedgerTransactionFactory& transaction_factory,
      LedgerWorkingOrderStoreOptions options = {});

  raftproxy::Task<OrderCommitStatus> CommitWorking(
      const WorkingOrderCommit& commit) override;
  raftproxy::Task<OrderCommitStatus> CommitWorkingBatch(
      std::span<const WorkingOrderCommit> commits) override;

  [[nodiscard]] std::string Error() const;

 private:
  void SetError(std::string error);

  LedgerTransactionFactory& transaction_factory_;
  LedgerWorkingOrderStoreOptions options_;
  mutable std::mutex error_mutex_;
  std::string error_;
};

}  // namespace oms
