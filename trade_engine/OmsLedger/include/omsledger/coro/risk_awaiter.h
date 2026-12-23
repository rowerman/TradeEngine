#pragma once

#include <array>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <memory>
#include <new>
#include <optional>
#include <type_traits>
#include <utility>

#include "trading_common/events.h"

namespace oms {

enum class RiskCompletionStatus {
  kQueued,
  kStored,
  kNotFound,
  kBackpressured,
};

// 固定内联存储的投递回调，避免 std::function 的堆分配和间接跳转。
class RiskSubmitCallback {
 public:
  using Function = bool (*)(const void*, const trading::RiskOrderRequest&);
  static constexpr std::size_t kStorageSize = 32;

  RiskSubmitCallback() = default;

  template <typename Callable>
    requires(!std::same_as<std::remove_cvref_t<Callable>,
                           RiskSubmitCallback> &&
             std::is_trivially_copyable_v<
                 std::remove_cvref_t<Callable>> &&
             std::is_trivially_destructible_v<
                 std::remove_cvref_t<Callable>> &&
             std::is_nothrow_constructible_v<
                 std::remove_cvref_t<Callable>,
                 std::remove_cvref_t<Callable>&&> &&
             (sizeof(std::remove_cvref_t<Callable>) <= kStorageSize) &&
             (alignof(std::remove_cvref_t<Callable>) <=
              alignof(std::max_align_t)))
  RiskSubmitCallback(Callable&& callable) noexcept {
    using Stored = std::remove_cvref_t<Callable>;
    std::construct_at(
        reinterpret_cast<Stored*>(storage_.data()),
        std::forward<Callable>(callable));
    invoke_ = [](const void* storage,
                 const trading::RiskOrderRequest& request) {
      const auto* callback =
          std::launder(reinterpret_cast<const Stored*>(storage));
      return (*callback)(request);
    };
  }

  RiskSubmitCallback(const RiskSubmitCallback& other) noexcept
      : invoke_(other.invoke_) {
    std::memcpy(storage_.data(), other.storage_.data(), kStorageSize);
  }

  RiskSubmitCallback(RiskSubmitCallback&& other) noexcept
      : invoke_(other.invoke_) {
    std::memcpy(storage_.data(), other.storage_.data(), kStorageSize);
  }

  RiskSubmitCallback& operator=(const RiskSubmitCallback& other) noexcept {
    std::memcpy(storage_.data(), other.storage_.data(), kStorageSize);
    invoke_ = other.invoke_;
    return *this;
  }

  RiskSubmitCallback& operator=(RiskSubmitCallback&& other) noexcept {
    std::memcpy(storage_.data(), other.storage_.data(), kStorageSize);
    invoke_ = other.invoke_;
    return *this;
  }

  [[nodiscard]] bool operator()(
      const trading::RiskOrderRequest& request) const {
    return invoke_ != nullptr && invoke_(storage_.data(), request);
  }

  [[nodiscard]] explicit operator bool() const noexcept {
    return invoke_ != nullptr;
  }

 private:
  alignas(std::max_align_t) std::array<std::byte, kStorageSize> storage_{};
  Function invoke_{nullptr};
};

// 固定容量槽位表和无锁完成队列，保存待处理风控协程并延迟恢复。
class PendingRiskTable {
 public:
  static constexpr std::size_t kDefaultCapacity = 16'384;

  explicit PendingRiskTable(
      std::size_t capacity = kDefaultCapacity);
  ~PendingRiskTable();

  PendingRiskTable(const PendingRiskTable&) = delete;
  PendingRiskTable& operator=(const PendingRiskTable&) = delete;
  PendingRiskTable(PendingRiskTable&&) = delete;
  PendingRiskTable& operator=(PendingRiskTable&&) = delete;

  // 由唯一回调生产者调用；挂起协程的结果只入队，不在调用线程恢复。
  RiskCompletionStatus Complete(
      const trading::RiskDecision& decision);

  // 由唯一消费线程排空完成队列并恢复协程。
  std::size_t RunCallbacks();

  [[nodiscard]] std::size_t size() const noexcept;
  [[nodiscard]] std::size_t capacity() const noexcept;

 private:
  struct Impl;

  struct SlotHandle {
    std::size_t index{0};
    std::uint64_t generation{0};

    [[nodiscard]] constexpr bool valid() const noexcept {
      return generation != 0;
    }
  };

  enum class RegistrationStatus {
    kRegistered,
    kDuplicate,
    kInvalidRequest,
    kCapacityExhausted,
  };

  enum class SuspendStatus {
    kSuspended,
    kCompleted,
    kMissing,
  };

  RegistrationStatus Register(
      std::uint64_t req_id,
      std::coroutine_handle<> awaiting,
      SlotHandle& handle);
  SuspendStatus MarkSuspended(
      SlotHandle handle,
      trading::RiskDecision& early_result);
  trading::RiskDecision TakeDecision(
      SlotHandle handle) const;
  void Cancel(SlotHandle handle) noexcept;

  friend class RiskAwaiter;

  std::unique_ptr<Impl> impl_;
};

// 绑定一个风控请求；登记完成后调用投递回调，并等待对应决策。
class RiskAwaiter {
 public:
  using Submit = RiskSubmitCallback;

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
  PendingRiskTable::SlotHandle slot_;
  std::optional<trading::RiskDecision> immediate_result_;
  std::exception_ptr failure_;
};

}  // namespace oms
