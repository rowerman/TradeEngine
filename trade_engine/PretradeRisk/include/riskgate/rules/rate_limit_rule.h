#pragma once

#include <algorithm>
#include <concepts>
#include <cstdint>

#include "riskgate/common/sliding_window.h"
#include "riskgate/rules/concepts.h"
#include "trading_common/events.h"

namespace riskgate {

// 单个账户最近时间窗内的已接受新单和撤单计数。
class RateLimitState {
 public:
  using Clock = SlidingWindowCounter::Clock;
  using TimePoint = SlidingWindowCounter::TimePoint;

  explicit RateLimitState(
      std::chrono::milliseconds window_size = std::chrono::seconds(1))
      : order_window_(window_size), cancel_window_(window_size) {}

  void RecordOrder() { RecordOrder(Clock::now()); }

  void RecordOrder(TimePoint now) { order_window_.Record(now); }

  void RecordCancel() { RecordCancel(Clock::now()); }

  void RecordCancel(TimePoint now) { cancel_window_.Record(now); }

  std::uint64_t OrderCount() const { return order_window_.Count(); }

  std::uint64_t OrderCount(TimePoint now) const {
    return order_window_.Count(now);
  }

  std::uint64_t CancelCount() const { return cancel_window_.Count(); }

  std::uint64_t CancelCount(TimePoint now) const {
    return cancel_window_.Count(now);
  }

  void Reset() noexcept {
    order_window_.Reset();
    cancel_window_.Reset();
  }

 private:
  SlidingWindowCounter order_window_;
  SlidingWindowCounter cancel_window_;
};

template <typename Context>
concept RateLimitContext = requires(const Context& context, RateLimitState::TimePoint now) {
  {
    context.rate_limit.OrderCount(now)
  } -> std::same_as<std::uint64_t>;
  {
    context.rate_limit.CancelCount(now)
  } -> std::same_as<std::uint64_t>;
};

// 对新单和撤单分别执行频率及撤单比限制。
class RateLimitRule {
 public:
  template <RateLimitContext Context>
  bool Check(
      const trading::RiskOrderRequest& request,
      Context& context,
      const RiskConfig& config,
      trading::RiskDecision& decision) const {
    return CheckAt(
        request, context, config, RateLimitState::Clock::now(), decision);
  }

  template <RateLimitContext Context>
  bool CheckAt(
      const trading::RiskOrderRequest& request,
      Context& context,
      const RiskConfig& config,
      RateLimitState::TimePoint now,
      trading::RiskDecision& decision) const {
    const trading::OrderCommand& command = request.command;
    if (command.cmd_type == trading::CmdType::kNewOrder) {
      if (context.rate_limit.OrderCount(now) >=
          config.max_orders_per_sec) {
        return RejectInPlace(
            decision, trading::RejectReason::kRateLimited);
      }
      return true;
    }

    if (command.cmd_type != trading::CmdType::kCancelOrder) {
      return RejectInPlace(
          decision, trading::RejectReason::kInvalidOrder);
    }

    const std::uint64_t cancel_count =
        context.rate_limit.CancelCount(now);
    if (cancel_count >= config.max_cancels_per_sec) {
      return RejectInPlace(
          decision, trading::RejectReason::kRateLimited);
    }

    const std::uint64_t prospective_cancel_count = cancel_count + 1;
    const std::uint64_t order_count =
        context.rate_limit.OrderCount(now);
    const std::uint64_t total_count =
        std::max(order_count, prospective_cancel_count);
    if (total_count >= config.min_cancel_ratio_samples) {
      __extension__ typedef __int128 WideInt;
      const WideInt cancel_weight =
          static_cast<WideInt>(prospective_cancel_count) * 10'000;
      const WideInt allowed_weight =
          static_cast<WideInt>(total_count) *
          config.max_cancel_ratio_bps;
      if (cancel_weight > allowed_weight) {
        return RejectInPlace(
            decision, trading::RejectReason::kRateLimited);
      }
    }
    return true;
  }
};

}  // namespace riskgate
