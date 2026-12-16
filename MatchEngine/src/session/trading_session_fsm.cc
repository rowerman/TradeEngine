#include "matchcore/session/trading_session_fsm.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace matchcore {

namespace {

[[nodiscard]] bool IsValidPhase(trading::SessionPhase phase) noexcept {
  switch (phase) {
    case trading::SessionPhase::kPreOpen:
    case trading::SessionPhase::kOpeningAuction:
    case trading::SessionPhase::kContinuous:
    case trading::SessionPhase::kBreak:
    case trading::SessionPhase::kClosingAuction:
    case trading::SessionPhase::kClosed:
      return true;
  }
  return false;
}

[[nodiscard]] bool IsLegalTransition(
    trading::SessionPhase current,
    trading::SessionPhase next) noexcept {
  switch (current) {
    case trading::SessionPhase::kPreOpen:
      return next == trading::SessionPhase::kOpeningAuction;
    case trading::SessionPhase::kOpeningAuction:
      return next == trading::SessionPhase::kContinuous;
    case trading::SessionPhase::kContinuous:
      return next == trading::SessionPhase::kBreak;
    case trading::SessionPhase::kBreak:
      return next == trading::SessionPhase::kClosingAuction;
    case trading::SessionPhase::kClosingAuction:
      return next == trading::SessionPhase::kClosed;
    case trading::SessionPhase::kClosed:
      return false;
  }
  return false;
}

}  // namespace

TradingSessionFSM::TradingSessionFSM(trading::SessionPhase initial_phase)
    : phase_(initial_phase) {
  if (!IsValidPhase(initial_phase)) {
    throw std::invalid_argument("交易时段状态非法");
  }
}

bool TradingSessionFSM::TransitionTo(
    trading::SessionPhase next, trading::SeqNum seq_num,
    std::uint64_t timestamp_ns) {
  // 非法迁移不改变状态，也不对外发布事件。
  if (!IsLegalTransition(phase_, next)) {
    return false;
  }

  const trading::SessionPhase previous = phase_;
  phase_ = next;

  trading::SessionTransitionEvent event{};
  event.timestamp_ns = timestamp_ns;
  event.previous_phase = previous;
  event.next_phase = next;
  event.meta.seq_no = seq_num;
  event.meta.session_phase =
      static_cast<std::uint8_t>(next);

  // 回调期间允许增删监听器，本次广播使用注册时的稳定快照。
  const auto listeners = listeners_;
  for (const auto& listener : listeners) {
    listener.callback(event);
  }
  return true;
}

bool TradingSessionFSM::CanAcceptOrder(
    trading::OrderType type) const noexcept {
  switch (phase_) {
    case trading::SessionPhase::kPreOpen:
    case trading::SessionPhase::kOpeningAuction:
    case trading::SessionPhase::kClosingAuction:
      return type == trading::OrderType::kLimit;
    case trading::SessionPhase::kContinuous:
      return type == trading::OrderType::kLimit ||
             type == trading::OrderType::kMarket ||
             type == trading::OrderType::kIOC ||
             type == trading::OrderType::kFOK;
    case trading::SessionPhase::kBreak:
    case trading::SessionPhase::kClosed:
      return false;
  }
  return false;
}

bool TradingSessionFSM::CanCancelOrder() const noexcept {
  switch (phase_) {
    case trading::SessionPhase::kPreOpen:
    case trading::SessionPhase::kContinuous:
      return true;
    case trading::SessionPhase::kOpeningAuction:
    case trading::SessionPhase::kBreak:
    case trading::SessionPhase::kClosingAuction:
    case trading::SessionPhase::kClosed:
      return false;
  }
  return false;
}

TradingSessionFSM::ListenerId
TradingSessionFSM::AddTransitionListener(
    TransitionListener listener) {
  if (!listener) {
    throw std::invalid_argument("交易时段监听器不能为空");
  }
  const ListenerId id = next_listener_id_++;
  listeners_.push_back(ListenerEntry{
      .id = id,
      .callback = std::move(listener),
  });
  return id;
}

bool TradingSessionFSM::RemoveTransitionListener(ListenerId listener_id) {
  const auto iterator =
      std::find_if(listeners_.begin(), listeners_.end(),
                   [listener_id](const ListenerEntry& entry) {
                     return entry.id == listener_id;
                   });
  if (iterator == listeners_.end()) {
    return false;
  }
  listeners_.erase(iterator);
  return true;
}

}  // namespace matchcore
