#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "trading_common/types.h"

namespace raftpd {
class IdAllocator;
}

namespace oms {

enum class IdempotencyStatus {
  kOk,
  kInvalidRequest,
  kStoreError,
  kAllocationError,
  kCorruptRecord,
};

struct IdempotencyResult {
  IdempotencyStatus status{IdempotencyStatus::kOk};
  trading::OrderId order_id{0};
  bool reused{false};

  [[nodiscard]] bool ok() const noexcept {
    return status == IdempotencyStatus::kOk;
  }
};

enum class IdempotencyReadStatus {
  kFound,
  kNotFound,
  kError,
};

enum class IdempotencyInsertStatus {
  kInserted,
  kAlreadyExists,
  kError,
};

// 幂等键持久化端口；PutIfAbsent 必须原子完成检查与写入。
class IdempotencyStore {
 public:
  virtual ~IdempotencyStore() = default;

  virtual IdempotencyReadStatus Get(std::string_view key,
                                    std::string* value) = 0;
  virtual IdempotencyInsertStatus PutIfAbsent(
      std::string_view key, std::string_view value,
      std::string* existing_value) = 0;
};

// 校验客户端幂等键，并为首次提交分配全局订单号。
class IdempotencyGuard {
 public:
  IdempotencyGuard(IdempotencyStore& store,
                   raftpd::IdAllocator& allocator) noexcept;

  IdempotencyResult Resolve(trading::AccountId account_id,
                            std::string_view client_order_id);

  static std::optional<std::string> MakeKey(
      trading::AccountId account_id,
      std::string_view client_order_id);

 private:
  static std::optional<trading::OrderId> DecodeOrderId(
      std::string_view value);

  IdempotencyStore& store_;
  raftpd::IdAllocator& allocator_;
};

}  // namespace oms
