#pragma once

#include <concepts>
#include <utility>

namespace common_ds {
namespace detail {

template <typename Queue>
concept HasValueType = requires { typename Queue::value_type; };

template <typename Queue>
concept HasTryPush =
    HasValueType<Queue> &&
    requires(Queue& queue, const typename Queue::value_type& value) {
      { queue.TryPush(value) } -> std::convertible_to<bool>;
    };

template <typename Queue>
concept HasPush =
    HasValueType<Queue> &&
    requires(Queue& queue, const typename Queue::value_type& value) {
      { queue.Push(value) } -> std::convertible_to<bool>;
    };

template <typename Queue>
concept HasPublish =
    HasValueType<Queue> &&
    requires(Queue& queue, const typename Queue::value_type& value) {
      { queue.Publish(value) } -> std::same_as<void>;
    };

template <typename Queue>
concept HasOutputOperation =
    HasTryPush<Queue> || HasPush<Queue> || HasPublish<Queue>;

template <typename Queue>
concept HasTryPop =
    HasValueType<Queue> &&
    requires(Queue& queue, typename Queue::value_type& value) {
      { queue.TryPop(value) } -> std::convertible_to<bool>;
    };

template <typename Queue>
consteval bool TryPushNoexcept() {
  using Value = typename Queue::value_type;
  if constexpr (HasTryPush<Queue>) {
    return noexcept(
        std::declval<Queue&>().TryPush(std::declval<const Value&>()));
  } else if constexpr (HasPush<Queue>) {
    return noexcept(
        std::declval<Queue&>().Push(std::declval<const Value&>()));
  } else if constexpr (HasPublish<Queue>) {
    return noexcept(
        std::declval<Queue&>().Publish(std::declval<const Value&>()));
  } else {
    return false;
  }
}

template <typename Queue>
consteval bool TryPopNoexcept() {
  using Value = typename Queue::value_type;
  if constexpr (HasTryPop<Queue>) {
    return noexcept(std::declval<Queue&>().TryPop(std::declval<Value&>()));
  } else {
    return false;
  }
}

}  // namespace detail

// 非拥有型队列适配器，按统一通道接口转发到进程内队列（C++20）。
template <typename Queue>
  requires detail::HasValueType<Queue>
class InProcQueueAdapter {
 public:
  using value_type = typename Queue::value_type;

  explicit InProcQueueAdapter(Queue& queue) noexcept : queue_(&queue) {}

  // 依次适配标准 TryPush、MPSC Push 和广播 Publish。
  [[nodiscard]] bool TryPush(const value_type& value) noexcept(
      detail::TryPushNoexcept<Queue>())
    requires detail::HasOutputOperation<Queue>
  {
    if constexpr (detail::HasTryPush<Queue>) {
      return queue_->TryPush(value);
    } else if constexpr (detail::HasPush<Queue>) {
      return queue_->Push(value);
    } else {
      queue_->Publish(value);
      return true;
    }
  }

  // 从队首读取一条数据；空队列返回 false。
  [[nodiscard]] bool TryPop(value_type& value) noexcept(
      detail::TryPopNoexcept<Queue>())
    requires detail::HasTryPop<Queue>
  {
    return queue_->TryPop(value);
  }

 private:
  Queue* queue_;
};

}  // namespace common_ds
