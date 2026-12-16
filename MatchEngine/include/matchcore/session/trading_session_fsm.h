#pragma once

#include <cstdint>
#include <functional>
#include <vector>

#include "trading_common/events.h"

namespace matchcore {

// 交易时段状态机，约束各时段的报单和撤单操作并广播合法迁移。
class TradingSessionFSM {
 public:
  using ListenerId = std::uint64_t;
  using TransitionListener =
      std::function<void(const trading::SessionTransitionEvent&)>;

  explicit TradingSessionFSM(
      trading::SessionPhase initial_phase =
          trading::SessionPhase::kPreOpen);

  TradingSessionFSM(const TradingSessionFSM&) = delete;
  TradingSessionFSM& operator=(const TradingSessionFSM&) = delete;
  TradingSessionFSM(TradingSessionFSM&&) = delete;
  TradingSessionFSM& operator=(TradingSessionFSM&&) = delete;

  // 只接受相邻正向迁移；成功后向当前监听器广播切换事件。
  bool TransitionTo(
      trading::SessionPhase next,
      trading::SeqNum seq_num = 0,
      std::uint64_t timestamp_ns = 0);

  // 判断当前时段是否接受指定类型的新单。
  [[nodiscard]] bool CanAcceptOrder(
      trading::OrderType type) const noexcept;

  // 判断当前时段是否接受撤单。
  [[nodiscard]] bool CanCancelOrder() const noexcept;

  [[nodiscard]] trading::SessionPhase phase() const noexcept {
    return phase_;
  }

  // 注册切换监听器，返回用于注销的监听器编号。
  ListenerId AddTransitionListener(TransitionListener listener);

  // 注销指定监听器；编号不存在时返回 false。
  bool RemoveTransitionListener(ListenerId listener_id);

 private:
  struct ListenerEntry {
    ListenerId id{0};
    TransitionListener callback;
  };

  trading::SessionPhase phase_;
  std::vector<ListenerEntry> listeners_;
  ListenerId next_listener_id_{1};
};

}  // namespace matchcore
