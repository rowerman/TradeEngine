#pragma once

#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>

#include "trading_common/events.h"

namespace oms {

enum class RiskCompletionStatus {
  kResumed,
  kStored,
  kNotFound,
};

// 按 req_id 保存风控等待协程，并处理早到结果和协程撤销。
class PendingRiskTable {
 public:
  PendingRiskTable() = default;
  ~PendingRiskTable() = default;

  PendingRiskTable(const PendingRiskTable&) = delete;
  PendingRiskTable& operator=(const PendingRiskTable&) = delete;

  // 由 CallbackLoop 调用；命中且已挂起时直接恢复协程。
  RiskCompletionStatus Complete(
      const trading::RiskDecision& decision);

  std::size_t size() const;

 private:
  enum class RegistrationStatus {
    kRegistered,
    kDuplicate,
    kInvalidRequest,
  };

  struct PendingEntry;

  RegistrationStatus Register(
      std::uint64_t req_id,
      const std::shared_ptr<PendingEntry>& entry);
  bool MarkSuspended(const std::shared_ptr<PendingEntry>& entry);
  void Cancel(const std::shared_ptr<PendingEntry>& entry);

  friend class RiskAwaiter;

  mutable std::mutex mutex_;
  std::unordered_map<std::uint64_t, std::shared_ptr<PendingEntry>>
      pending_;
};

// 绑定一个风控请求；登记完成后调用投递回调，并等待对应决策。
class RiskAwaiter {
 public:
  using Submit =
      std::function<bool(const trading::RiskOrderRequest&)>;

  RiskAwaiter(PendingRiskTable& table, trading::RiskOrderRequest request,
              Submit submit);
  ~RiskAwaiter();

  RiskAwaiter(const RiskAwaiter&) = delete;
  RiskAwaiter& operator=(const RiskAwaiter&) = delete;

  bool await_ready() const noexcept { return false; }
  bool await_suspend(std::coroutine_handle<> awaiting);
  trading::RiskDecision await_resume();

 private:
  PendingRiskTable* table_;
  trading::RiskOrderRequest request_;
  Submit submit_;
  std::shared_ptr<PendingRiskTable::PendingEntry> entry_;
  std::optional<trading::RiskDecision> immediate_result_;
  std::exception_ptr failure_;
};

}  // namespace oms
