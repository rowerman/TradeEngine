#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>

#include "riskgate/rules/rate_limit_rule.h"

namespace riskgate {

// 在账户滑动窗口样本足够时限制异常撤单比例。
class CancelRatioRule {
 public:
  template <RateLimitContext Context>
  bool Check(
      const trading::RiskOrderRequest& request,
      Context& context,
      const RiskConfig& config,
      trading::RiskDecision& decision) const {
    if (request.command.cmd_type == trading::CmdType::kNewOrder) {
      return true;
    }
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
      return true;
    }
    if (command.cmd_type != trading::CmdType::kCancelOrder) {
      return RejectInPlace(
          decision, trading::RejectReason::kInvalidOrder);
    }

    const std::uint64_t cancel_count =
        context.rate_limit.CancelCount(now);
    const std::uint64_t prospective_cancel_count =
        cancel_count == std::numeric_limits<std::uint64_t>::max()
            ? cancel_count
            : cancel_count + 1;
    const std::uint64_t order_count =
        context.rate_limit.OrderCount(now);
    const std::uint64_t total_count =
        std::max(order_count, prospective_cancel_count);
    if (total_count < config.min_cancel_ratio_samples) {
      return true;
    }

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
    return true;
  }
};

}  // namespace riskgate
