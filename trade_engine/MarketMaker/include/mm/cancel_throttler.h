#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>

#include "trading_common/fixed_point.h"
#include "trading_common/types.h"

namespace mm {

// 撤单优先级：非 Routine 级别豁免滞回与报撤比节流。
enum class CancelPriority : std::uint8_t {
  kRoutineQuote = 0,       // 常规改价，受滞回与报撤比节流约束
  kInventoryReducing = 1,  // 减仓撤单，豁免节流
  kToxicFlowDefense = 2,   // 毒流避险撤单，豁免节流
  kKillSwitch = 3,         // 熔断全撤，豁免节流
};

constexpr bool IsExemptPriority(CancelPriority p) noexcept {
  return p == CancelPriority::kInventoryReducing ||
         p == CancelPriority::kToxicFlowDefense ||
         p == CancelPriority::kKillSwitch;
}

struct CancelThrottlerConfig {
  trading::Price min_reprice_ticks{1};             // 常规改价最小 tick 差
  trading::Price tick_size{trading::kPriceTick};   // 默认 100（万分之一元）
  // 1 秒滑动窗口；window_ns == 0 表示关闭过期（事件永不过期）。
  // 未来时间戳（timestamp_ns > now_ns）始终计入窗口，以保守口径保证安全。
  std::uint64_t window_ns{1'000'000'000ULL};
  // 报撤比上限（bps）；max_cancel_ratio_bps > 10000 表示关闭比例上限。
  std::uint32_t max_cancel_ratio_bps{8'000};       // 与 PretradeRisk 默认一致
  // min_cancel_ratio_samples == 0 表示从第 1 笔撤单起即强制执行报撤比。
  std::uint32_t min_cancel_ratio_samples{10};      // 与 PretradeRisk 默认一致
  std::uint32_t max_cancels_per_window{0};         // 0 表示不启用笔数上限
};

enum class ThrottleDecision : std::uint8_t {
  kAllow = 0,
  kAllowExempt,
  kBlockHysteresis,
  kBlockCancelRatio,
  kBlockRateLimit,
};

// 单线程确定性撤改滞回与报撤比节流器，所有时间由调用方传入，不读取系统时钟。
// 编译期说明：与 PretradeRisk 一致使用 __extension__ typedef unsigned __int128
// 做防溢出乘法，确保 -Wall -Wextra -Wpedantic -Werror 下通过。
class CancelRateThrottler {
 public:
  explicit CancelRateThrottler(CancelThrottlerConfig config = {});

  // 判定目标价相对当前价是否达到最小改价阈值；豁免优先级始终返回 true。
  bool ShouldReprice(
      trading::Price current_price,
      trading::Price target_price,
      CancelPriority priority = CancelPriority::kRoutineQuote) const noexcept;

  void RecordNewOrder(std::uint64_t now_ns);

  void RecordCancel(std::uint64_t now_ns);

  // 检查是否允许发出一次撤单；豁免优先级直接返回 kAllowExempt。
  ThrottleDecision CheckCancel(
      std::uint64_t now_ns,
      CancelPriority priority = CancelPriority::kRoutineQuote);

  // 组合检查：豁免 > 滞回 > 报撤比/笔数上限。
  ThrottleDecision CheckCancelOrReprice(
      trading::Price current_price,
      trading::Price target_price,
      std::uint64_t now_ns,
      CancelPriority priority = CancelPriority::kRoutineQuote);

  std::size_t order_count(std::uint64_t now_ns) const noexcept;

  std::size_t cancel_count(std::uint64_t now_ns) const noexcept;

  // 当前窗口内撤单笔数占总样本的 bps 比例（总样本数为 order/cancel 较大者）。
  std::uint32_t current_cancel_ratio_bps(std::uint64_t now_ns) const noexcept;

  const CancelThrottlerConfig& config() const noexcept { return config_; }

  void Reset() noexcept;

 private:
  void Prune(std::deque<std::uint64_t>& timestamps, std::uint64_t now_ns) const;

  bool IsExpired(std::uint64_t timestamp_ns, std::uint64_t now_ns) const noexcept;

  std::size_t CountActive(
      const std::deque<std::uint64_t>& timestamps,
      std::uint64_t now_ns) const noexcept;

  CancelThrottlerConfig config_;
  std::deque<std::uint64_t> order_timestamps_;
  std::deque<std::uint64_t> cancel_timestamps_;
};

}  // namespace mm
