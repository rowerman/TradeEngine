#include "mm/cancel_throttler.h"

#include <algorithm>

namespace mm {

namespace {

__extension__ typedef __int128 WideInt;

__extension__ typedef unsigned __int128 WideUInt;

void InsertSorted(std::deque<std::uint64_t>& timestamps, std::uint64_t now_ns) {
  if (timestamps.empty() || now_ns >= timestamps.back()) {
    timestamps.push_back(now_ns);
  } else {
    timestamps.insert(
        std::upper_bound(timestamps.begin(), timestamps.end(), now_ns), now_ns);
  }
}

}  // namespace

CancelRateThrottler::CancelRateThrottler(CancelThrottlerConfig config)
    : config_(config) {}

bool CancelRateThrottler::ShouldReprice(
    trading::Price current_price,
    trading::Price target_price,
    CancelPriority priority) const noexcept {
  // 豁免优先级不受滞回限制。
  if (IsExemptPriority(priority)) {
    return true;
  }
  // 阈值配置无效时退化为任意价差均可改价。
  if (config_.tick_size <= 0 || config_.min_reprice_ticks <= 0) {
    return current_price != target_price;
  }
  // 宽整数求绝对差，避免大价格相减溢出。
  WideInt diff = static_cast<WideInt>(current_price) -
                 static_cast<WideInt>(target_price);
  if (diff < 0) {
    diff = -diff;
  }
  const WideInt threshold = static_cast<WideInt>(config_.min_reprice_ticks) *
                            static_cast<WideInt>(config_.tick_size);
  return diff >= threshold;
}

void CancelRateThrottler::RecordNewOrder(std::uint64_t now_ns) {
  Prune(order_timestamps_, now_ns);
  InsertSorted(order_timestamps_, now_ns);
}

void CancelRateThrottler::RecordCancel(std::uint64_t now_ns) {
  Prune(cancel_timestamps_, now_ns);
  InsertSorted(cancel_timestamps_, now_ns);
}

ThrottleDecision CancelRateThrottler::CheckCancel(
    std::uint64_t now_ns,
    CancelPriority priority) {
  // 豁免优先级始终穿透笔数上限与报撤比限制，且不触发窗口清理。
  if (IsExemptPriority(priority)) {
    return ThrottleDecision::kAllowExempt;
  }

  Prune(order_timestamps_, now_ns);
  Prune(cancel_timestamps_, now_ns);

  if (config_.max_cancels_per_window > 0 &&
      cancel_timestamps_.size() >= config_.max_cancels_per_window) {
    return ThrottleDecision::kBlockRateLimit;
  }

  // 与 PretradeRisk RateLimitRule 保持同一报撤比口径。
  const std::uint64_t prospective_cancel_count =
      static_cast<std::uint64_t>(cancel_timestamps_.size()) + 1;
  const std::uint64_t order_count =
      static_cast<std::uint64_t>(order_timestamps_.size());
  const std::uint64_t total_count =
      std::max(order_count, prospective_cancel_count);
  if (total_count >= config_.min_cancel_ratio_samples) {
    const WideUInt cancel_weight =
        static_cast<WideUInt>(prospective_cancel_count) * 10'000ULL;
    const WideUInt allowed_weight =
        static_cast<WideUInt>(total_count) * config_.max_cancel_ratio_bps;
    if (cancel_weight > allowed_weight) {
      return ThrottleDecision::kBlockCancelRatio;
    }
  }
  return ThrottleDecision::kAllow;
}

ThrottleDecision CancelRateThrottler::CheckCancelOrReprice(
    trading::Price current_price,
    trading::Price target_price,
    std::uint64_t now_ns,
    CancelPriority priority) {
  if (IsExemptPriority(priority)) {
    return ThrottleDecision::kAllowExempt;
  }
  if (!ShouldReprice(current_price, target_price, priority)) {
    return ThrottleDecision::kBlockHysteresis;
  }
  return CheckCancel(now_ns, priority);
}

std::size_t CancelRateThrottler::order_count(std::uint64_t now_ns) const noexcept {
  return CountActive(order_timestamps_, now_ns);
}

std::size_t CancelRateThrottler::cancel_count(std::uint64_t now_ns) const noexcept {
  return CountActive(cancel_timestamps_, now_ns);
}

std::uint32_t CancelRateThrottler::current_cancel_ratio_bps(
    std::uint64_t now_ns) const noexcept {
  const std::uint64_t orders = static_cast<std::uint64_t>(order_count(now_ns));
  const std::uint64_t cancels = static_cast<std::uint64_t>(cancel_count(now_ns));
  const std::uint64_t total = std::max(orders, cancels);
  if (total == 0) {
    return 0;
  }
  const WideUInt ratio =
      static_cast<WideUInt>(cancels) * 10'000ULL / static_cast<WideUInt>(total);
  return static_cast<std::uint32_t>(ratio);
}

void CancelRateThrottler::Reset() noexcept {
  order_timestamps_.clear();
  cancel_timestamps_.clear();
}

bool CancelRateThrottler::IsExpired(
    std::uint64_t timestamp_ns,
    std::uint64_t now_ns) const noexcept {
  if (config_.window_ns == 0 || now_ns < timestamp_ns) {
    return false;
  }
  return (now_ns - timestamp_ns) >= config_.window_ns;
}

void CancelRateThrottler::Prune(
    std::deque<std::uint64_t>& timestamps,
    std::uint64_t now_ns) const {
  // 时间戳保持升序排列，仅从队首淘汰过期事件。
  while (!timestamps.empty() && IsExpired(timestamps.front(), now_ns)) {
    timestamps.pop_front();
  }
}

std::size_t CancelRateThrottler::CountActive(
    const std::deque<std::uint64_t>& timestamps,
    std::uint64_t now_ns) const noexcept {
  std::size_t count = 0;
  for (const std::uint64_t ts : timestamps) {
    if (!IsExpired(ts, now_ns)) {
      ++count;
    }
  }
  return count;
}

}  // namespace mm
