#include "mm/quote_manager.h"

#include <algorithm>
#include <charconv>
#include <limits>
#include <system_error>

namespace mm {
namespace {

constexpr std::size_t SideIndex(trading::Side side) noexcept {
  return side == trading::Side::kBuy ? 0U : 1U;
}

constexpr trading::Side OppositeSide(trading::Side side) noexcept {
  return side == trading::Side::kBuy ? trading::Side::kSell
                                     : trading::Side::kBuy;
}

constexpr bool IsValidSide(trading::Side side) noexcept {
  return side == trading::Side::kBuy || side == trading::Side::kSell;
}

void SetBlockedSelfTrade(trading::Side side,
                         QuoteUpdateResult& result) noexcept {
  if (side == trading::Side::kBuy) {
    result.blocked_self_trade_bid = true;
  } else {
    result.blocked_self_trade_ask = true;
  }
}

void SetBlockedInventoryLimit(trading::Side side,
                              QuoteUpdateResult& result) noexcept {
  if (side == trading::Side::kBuy) {
    result.blocked_inventory_limit_bid = true;
  } else {
    result.blocked_inventory_limit_ask = true;
  }
}

__extension__ typedef __int128 WideInt;

void ApplyFillToPosition(trading::Qty& position, trading::Side side,
                         trading::Qty exec_qty) noexcept {
  if (exec_qty <= 0) {
    return;
  }
  const WideInt delta = side == trading::Side::kBuy
                            ? static_cast<WideInt>(exec_qty)
                            : -static_cast<WideInt>(exec_qty);
  const WideInt next = static_cast<WideInt>(position) + delta;
  constexpr WideInt kMin = std::numeric_limits<trading::Qty>::min();
  constexpr WideInt kMax = std::numeric_limits<trading::Qty>::max();
  position = static_cast<trading::Qty>(std::clamp(next, kMin, kMax));
}

}  // namespace

QuoteManager::QuoteManager(QuoteManagerConfig config,
                           IStrategyTransport& transport) noexcept
    : config_(config), transport_(transport) {
  if (config_.max_abs_inventory.has_value() &&
      *config_.max_abs_inventory < 0) {
    config_.max_abs_inventory = 0;
  }
}

void QuoteManager::ResetSlot(trading::Side side) noexcept {
  const std::size_t idx = SideIndex(side);
  slots_[idx] = QuoteSlotSnapshot{};
  recent_trade_ids_[idx].fill(0);
  recent_trade_id_pos_[idx] = 0;
  recent_trade_id_count_[idx] = 0;
}

bool QuoteManager::HasRecentTradeId(trading::Side side,
                                    std::uint64_t trade_id) const noexcept {
  const std::size_t idx = SideIndex(side);
  for (std::size_t i = 0; i < recent_trade_id_count_[idx]; ++i) {
    if (recent_trade_ids_[idx][i] == trade_id) {
      return true;
    }
  }
  return false;
}

void QuoteManager::RecordTradeId(trading::Side side,
                                 std::uint64_t trade_id) noexcept {
  if (trade_id == 0) {
    return;
  }
  const std::size_t idx = SideIndex(side);
  if (recent_trade_id_count_[idx] < kRecentTradeIdCapacity) {
    recent_trade_ids_[idx][recent_trade_id_count_[idx]] = trade_id;
    ++recent_trade_id_count_[idx];
    return;
  }
  recent_trade_ids_[idx][recent_trade_id_pos_[idx]] = trade_id;
  recent_trade_id_pos_[idx] =
      (recent_trade_id_pos_[idx] + 1) % kRecentTradeIdCapacity;
}

std::array<char, gateway::wire::kClientOrderIdBytes>
QuoteManager::MakeClientOrderId(std::uint64_t request_id) noexcept {
  std::array<char, gateway::wire::kClientOrderIdBytes> id{};
  id.fill('0');

  char digits[gateway::wire::kClientOrderIdBytes];
  const auto converted =
      std::to_chars(digits, digits + gateway::wire::kClientOrderIdBytes,
                    request_id, 16);
  if (converted.ec != std::errc{}) {
    return id;
  }
  const auto length = static_cast<std::size_t>(converted.ptr - digits);
  const std::size_t offset = gateway::wire::kClientOrderIdBytes - length;
  for (std::size_t i = 0; i < length; ++i) {
    id[offset + i] = digits[i];
  }
  return id;
}

bool QuoteManager::TrySendNewOrder(trading::Side side, trading::Price price,
                                   trading::Qty qty, std::uint64_t now_ns,
                                   QuoteUpdateResult& result) {
  const std::uint64_t request_id = NextRequestId();
  const gateway::wire::NewOrderMessage message{
      .request_id = request_id,
      .account_id = config_.account_id,
      .timestamp_ns = now_ns,
      .price = price,
      .qty = qty,
      .client_order_id = MakeClientOrderId(request_id),
      .symbol_id = config_.symbol_id,
      .side = side,
      .order_type = trading::OrderType::kLimit,
  };
  if (!transport_.SendNewOrder(message)) {
    return false;
  }

  QuoteSlotSnapshot& slot = slots_[SideIndex(side)];
  slot = QuoteSlotSnapshot{};
  slot.state = QuoteSlotState::kPendingNew;
  slot.request_id = request_id;
  slot.price = price;
  slot.qty = qty;
  slot.leaves_qty = qty;
  slot.timestamp_ns = now_ns;
  if (side == trading::Side::kBuy) {
    result.sent_bid_new = true;
  } else {
    result.sent_ask_new = true;
  }
  return true;
}

bool QuoteManager::TryCancelLiveSlot(trading::Side side, std::uint64_t now_ns,
                                     QuoteUpdateResult& result) {
  QuoteSlotSnapshot& slot = slots_[SideIndex(side)];
  if (slot.state != QuoteSlotState::kLive || slot.order_id == 0) {
    return false;
  }

  const std::uint64_t cancel_request_id = NextRequestId();
  const gateway::wire::CancelOrderMessage message{
      .request_id = cancel_request_id,
      .order_id = slot.order_id,
      .timestamp_ns = now_ns,
      .symbol_id = config_.symbol_id,
  };
  if (!transport_.SendCancelOrder(message)) {
    return false;
  }

  slot.state = QuoteSlotState::kPendingCancel;
  slot.cancel_request_id = cancel_request_id;
  slot.cancel_requested = false;
  slot.timestamp_ns = now_ns;
  if (side == trading::Side::kBuy) {
    result.sent_bid_cancel = true;
  } else {
    result.sent_ask_cancel = true;
  }
  return true;
}

void QuoteManager::SyncSide(trading::Side side, bool target_active,
                            trading::Price target_price,
                            trading::Qty target_qty,
                            bool target_pair_crossed, std::uint64_t now_ns,
                            QuoteUpdateResult& result) {
  QuoteSlotSnapshot& slot = slots_[SideIndex(side)];

  if (slot.state == QuoteSlotState::kIdle) {
    if (!target_active) {
      return;
    }
    if (target_pair_crossed) {
      SetBlockedSelfTrade(side, result);
      return;
    }
    const QuoteSlotSnapshot& opposite = slots_[SideIndex(OppositeSide(side))];
    if (opposite.IsNonTerminal()) {
      const bool crosses =
          side == trading::Side::kBuy ? target_price >= opposite.price
                                      : target_price <= opposite.price;
      if (crosses) {
        SetBlockedSelfTrade(side, result);
        return;
      }
    }
    if (config_.max_abs_inventory.has_value()) {
      const WideInt limit = static_cast<WideInt>(*config_.max_abs_inventory);
      const WideInt pos = static_cast<WideInt>(position_);
      const WideInt nt = static_cast<WideInt>(non_terminal_qty(side));
      const WideInt used =
          side == trading::Side::kBuy ? (pos + nt) : (-pos + nt);
      const WideInt allowed = limit - used;
      if (allowed <= 0) {
        SetBlockedInventoryLimit(side, result);
        return;
      }
      if (allowed < static_cast<WideInt>(target_qty)) {
        target_qty = static_cast<trading::Qty>(allowed);
      }
    }
    (void)TrySendNewOrder(side, target_price, target_qty, now_ns, result);
    return;
  }

  bool matches = target_active && target_price == slot.price &&
                 target_qty == slot.qty;
  if (!matches && target_active && target_price == slot.price &&
      target_qty != slot.qty && config_.max_abs_inventory.has_value()) {
    const WideInt limit = static_cast<WideInt>(*config_.max_abs_inventory);
    const WideInt pos = static_cast<WideInt>(position_);
    const WideInt max_from_pos =
        side == trading::Side::kBuy ? (limit - pos) : (limit + pos);
    if (target_qty > slot.qty && slot.leaves_qty > 0 &&
        static_cast<WideInt>(slot.leaves_qty) == max_from_pos) {
      matches = true;
    }
  }
  switch (slot.state) {
    case QuoteSlotState::kPendingNew:
      if (!matches) {
        slot.cancel_requested = true;
      }
      return;
    case QuoteSlotState::kLive:
      if (matches && !slot.cancel_requested) {
        return;
      }
      (void)TryCancelLiveSlot(side, now_ns, result);
      return;
    case QuoteSlotState::kPendingCancel:
      return;
    case QuoteSlotState::kIdle:
      return;
  }
}

QuoteUpdateResult QuoteManager::UpdateQuotes(const QuoteTarget& target,
                                             std::uint64_t now_ns) {
  QuoteUpdateResult result;
  if (recovery_state_ != RecoveryState::kNormal) {
    return result;
  }
  const bool bid_active = target.bid_price.has_value() &&
                          *target.bid_price > 0 && target.bid_qty > 0;
  const bool ask_active = target.ask_price.has_value() &&
                          *target.ask_price > 0 && target.ask_qty > 0;
  const bool target_pair_crossed =
      bid_active && ask_active && *target.bid_price >= *target.ask_price;

  SyncSide(trading::Side::kBuy, bid_active,
           bid_active ? *target.bid_price : 0, bid_active ? target.bid_qty : 0,
           target_pair_crossed, now_ns, result);
  SyncSide(trading::Side::kSell, ask_active,
           ask_active ? *target.ask_price : 0, ask_active ? target.ask_qty : 0,
           target_pair_crossed, now_ns, result);
  return result;
}

bool QuoteManager::OnExecReport(const gateway::wire::ExecReportMessage& report,
                                std::uint64_t now_ns) {
  if (report.symbol_id != config_.symbol_id || !IsValidSide(report.side)) {
    return false;
  }
  QuoteSlotSnapshot& slot = slots_[SideIndex(report.side)];
  if (slot.state == QuoteSlotState::kIdle) {
    return false;
  }

  const bool order_match = report.order_id != 0 && slot.order_id != 0 &&
                           report.order_id == slot.order_id;
  const bool unbound_request_match = slot.order_id == 0 &&
                                     report.request_id != 0 &&
                                     report.request_id == slot.request_id;
  if (!order_match && !unbound_request_match) {
    return false;
  }

  switch (report.exec_type) {
    case gateway::wire::ExecType::kAck:
      if (report.order_id != 0 && slot.order_id == 0) {
        slot.order_id = report.order_id;
      }
      if (report.leaves_qty > 0) {
        slot.leaves_qty =
            slot.leaves_qty > 0 ? std::min(slot.leaves_qty, report.leaves_qty)
                                : report.leaves_qty;
      } else if (slot.leaves_qty <= 0) {
        slot.leaves_qty = slot.qty;
      }
      slot.timestamp_ns = std::max(slot.timestamp_ns, now_ns);
      if (slot.state == QuoteSlotState::kPendingNew && slot.order_id != 0) {
        slot.state = QuoteSlotState::kLive;
      }
      if (slot.state == QuoteSlotState::kLive && slot.cancel_requested) {
        QuoteUpdateResult deferred;
        (void)TryCancelLiveSlot(report.side, now_ns, deferred);
      }
      return true;

    case gateway::wire::ExecType::kFill:
      if (report.trade_id != 0) {
        if (HasRecentTradeId(report.side, report.trade_id)) {
          return true;
        }
        RecordTradeId(report.side, report.trade_id);
      } else if (report.leaves_qty > 0 && slot.leaves_qty > 0 &&
                 report.leaves_qty >= slot.leaves_qty) {
        return true;
      }
      ApplyFillToPosition(position_, report.side, report.exec_qty);
      if (slot.order_id == 0 && report.order_id != 0) {
        slot.order_id = report.order_id;
      }
      if (report.leaves_qty <= 0) {
        ResetSlot(report.side);
        return true;
      }
      slot.leaves_qty =
          slot.leaves_qty > 0 ? std::min(slot.leaves_qty, report.leaves_qty)
                              : report.leaves_qty;
      slot.timestamp_ns = std::max(slot.timestamp_ns, now_ns);
      if (slot.state == QuoteSlotState::kPendingNew && slot.order_id != 0) {
        slot.state = QuoteSlotState::kLive;
      }
      if (slot.state == QuoteSlotState::kLive && slot.cancel_requested) {
        QuoteUpdateResult deferred;
        (void)TryCancelLiveSlot(report.side, now_ns, deferred);
      }
      return true;

    case gateway::wire::ExecType::kCanceled:
      ResetSlot(report.side);
      return true;
  }
  return false;
}

bool QuoteManager::OnReject(const gateway::wire::RejectMessage& reject,
                            std::uint64_t now_ns) {
  if (reject.symbol_id != config_.symbol_id) {
    return false;
  }

  if (reject.cmd_type == trading::CmdType::kNewOrder) {
    if (!IsValidSide(reject.side)) {
      return false;
    }
    QuoteSlotSnapshot& slot = slots_[SideIndex(reject.side)];
    if (slot.state != QuoteSlotState::kPendingNew || reject.request_id == 0 ||
        slot.request_id != reject.request_id) {
      return false;
    }
    ResetSlot(reject.side);
    return true;
  }

  if (reject.cmd_type == trading::CmdType::kCancelOrder) {
    // The gateway may report reject.side == kBuy even for ask cancels, so
    // locate the in-flight cancel across both slots without side filtering.
    for (QuoteSlotSnapshot& slot : slots_) {
      if (slot.state != QuoteSlotState::kPendingCancel) {
        continue;
      }
      bool matches = false;
      if (reject.request_id != 0) {
        matches = slot.cancel_request_id != 0 &&
                  reject.request_id == slot.cancel_request_id &&
                  (reject.order_id == 0 || slot.order_id == 0 ||
                   reject.order_id == slot.order_id);
      } else {
        matches = reject.order_id != 0 && slot.order_id != 0 &&
                  reject.order_id == slot.order_id;
      }
      if (!matches) {
        continue;
      }
      slot.state = QuoteSlotState::kLive;
      slot.cancel_request_id = 0;
      slot.timestamp_ns = std::max(slot.timestamp_ns, now_ns);
      return true;
    }
    return false;
  }
  return false;
}

bool QuoteManager::RequestResend(std::uint64_t begin_sequence,
                                 std::uint64_t end_sequence,
                                 std::uint64_t now_ns) {
  const gateway::wire::ResendRequestMessage message{
      .session_id = config_.session_id,
      .begin_sequence = begin_sequence,
      .end_sequence = end_sequence,
      .timestamp_ns = now_ns,
  };
  if (!transport_.SendResendRequest(message)) {
    return false;
  }
  recovery_state_ = RecoveryState::kResending;
  resend_in_flight_ = true;
  resend_begin_sequence_ = begin_sequence;
  resend_end_sequence_ = end_sequence;
  return true;
}

SequencedReportStatus QuoteManager::TrackSequence(std::uint64_t sequence,
                                                  std::uint64_t now_ns) {
  if (recovery_state_ == RecoveryState::kDisconnected) {
    return SequencedReportStatus::kNotReady;
  }
  if (sequence <= last_inbound_sequence_) {
    return SequencedReportStatus::kDuplicate;
  }
  if (sequence - last_inbound_sequence_ > 1) {
    const std::uint64_t begin = last_inbound_sequence_ + 1;
    const std::uint64_t end = sequence - 1;
    const bool already_covered =
        resend_in_flight_ && resend_begin_sequence_ <= begin &&
        (resend_end_sequence_ == 0 || resend_end_sequence_ >= end);
    if (!already_covered) {
      const bool open_ended = (recovery_state_ == RecoveryState::kResending &&
                               resend_end_sequence_ == 0);
      if (!RequestResend(begin, end, now_ns)) {
        recovery_state_ = RecoveryState::kResending;
        resend_in_flight_ = false;
        resend_begin_sequence_ = (resend_begin_sequence_ == 0)
                                     ? begin
                                     : std::min(resend_begin_sequence_, begin);
        resend_end_sequence_ =
            open_ended ? 0 : std::max(resend_end_sequence_, end);
      }
    }
    return SequencedReportStatus::kGapDetected;
  }

  last_inbound_sequence_ = sequence;
  if ((recovery_state_ == RecoveryState::kResending || resend_in_flight_) &&
      resend_end_sequence_ != 0 && sequence >= resend_end_sequence_) {
    resend_in_flight_ = false;
    resend_begin_sequence_ = 0;
    resend_end_sequence_ = 0;
    recovery_state_ = RecoveryState::kNormal;
  }
  return SequencedReportStatus::kApplied;
}

SequencedReportStatus QuoteManager::OnExecReport(
    const gateway::wire::ExecReportMessage& report, std::uint64_t sequence,
    std::uint64_t now_ns) {
  if (sequence == 0) {
    if (recovery_state_ == RecoveryState::kDisconnected) {
      return SequencedReportStatus::kNotReady;
    }
    return OnExecReport(report, now_ns)
               ? SequencedReportStatus::kApplied
               : SequencedReportStatus::kIgnoredUnmatched;
  }
  const SequencedReportStatus status = TrackSequence(sequence, now_ns);
  if (status != SequencedReportStatus::kApplied) {
    return status;
  }
  return OnExecReport(report, now_ns)
             ? SequencedReportStatus::kApplied
             : SequencedReportStatus::kIgnoredUnmatched;
}

SequencedReportStatus QuoteManager::OnReject(
    const gateway::wire::RejectMessage& reject, std::uint64_t sequence,
    std::uint64_t now_ns) {
  if (sequence == 0) {
    if (recovery_state_ == RecoveryState::kDisconnected) {
      return SequencedReportStatus::kNotReady;
    }
    return OnReject(reject, now_ns)
               ? SequencedReportStatus::kApplied
               : SequencedReportStatus::kIgnoredUnmatched;
  }
  const SequencedReportStatus status = TrackSequence(sequence, now_ns);
  if (status != SequencedReportStatus::kApplied) {
    return status;
  }
  return OnReject(reject, now_ns)
             ? SequencedReportStatus::kApplied
             : SequencedReportStatus::kIgnoredUnmatched;
}

void QuoteManager::OnSessionSequence(std::uint64_t sequence,
                                     std::uint64_t now_ns) {
  if (sequence == 0) {
    return;
  }
  (void)TrackSequence(sequence, now_ns);
}

void QuoteManager::OnDisconnected(std::uint64_t /*now_ns*/) noexcept {
  recovery_state_ = RecoveryState::kDisconnected;
  resend_in_flight_ = false;
  resend_begin_sequence_ = 0;
  resend_end_sequence_ = 0;
}

bool QuoteManager::OnReconnected(std::uint64_t now_ns,
                                 std::uint64_t expected_end_sequence) {
  if (last_inbound_sequence_ == std::numeric_limits<std::uint64_t>::max()) {
    return false;
  }
  if (expected_end_sequence != 0 &&
      expected_end_sequence <= last_inbound_sequence_) {
    resend_in_flight_ = false;
    resend_begin_sequence_ = 0;
    resend_end_sequence_ = 0;
    recovery_state_ = RecoveryState::kNormal;
    return true;
  }
  return RequestResend(last_inbound_sequence_ + 1, expected_end_sequence,
                       now_ns);
}

void QuoteManager::CompleteResend(std::uint64_t now_ns) {
  if (recovery_state_ == RecoveryState::kDisconnected) {
    return;
  }
  const bool was_resending =
      recovery_state_ == RecoveryState::kResending || resend_in_flight_;
  recovery_state_ = RecoveryState::kNormal;
  resend_in_flight_ = false;
  resend_begin_sequence_ = 0;
  resend_end_sequence_ = 0;
  if (was_resending && config_.cancel_open_on_complete &&
      (slots_[0].IsNonTerminal() || slots_[1].IsNonTerminal())) {
    (void)CancelAll(now_ns);
  }
}

QuoteUpdateResult QuoteManager::CancelSide(trading::Side side,
                                           std::uint64_t now_ns) {
  QuoteUpdateResult result;
  if (!IsValidSide(side)) {
    return result;
  }
  QuoteSlotSnapshot& slot = slots_[SideIndex(side)];
  if (recovery_state_ == RecoveryState::kDisconnected) {
    if (slot.IsNonTerminal()) {
      slot.cancel_requested = true;
    }
    return result;
  }
  switch (slot.state) {
    case QuoteSlotState::kIdle:
      break;
    case QuoteSlotState::kPendingNew:
      slot.cancel_requested = true;
      break;
    case QuoteSlotState::kLive:
      if (!TryCancelLiveSlot(side, now_ns, result)) {
        slot.cancel_requested = true;
      }
      break;
    case QuoteSlotState::kPendingCancel:
      slot.cancel_requested = true;
      break;
  }
  return result;
}

QuoteUpdateResult QuoteManager::CancelAll(std::uint64_t now_ns) {
  QuoteUpdateResult result;
  const QuoteUpdateResult bid = CancelSide(trading::Side::kBuy, now_ns);
  const QuoteUpdateResult ask = CancelSide(trading::Side::kSell, now_ns);
  result.sent_bid_cancel = bid.sent_bid_cancel;
  result.sent_ask_cancel = ask.sent_ask_cancel;
  result.sent_bid_new = bid.sent_bid_new;
  result.sent_ask_new = ask.sent_ask_new;
  result.blocked_self_trade_bid = bid.blocked_self_trade_bid;
  result.blocked_self_trade_ask = ask.blocked_self_trade_ask;
  result.blocked_inventory_limit_bid = bid.blocked_inventory_limit_bid;
  result.blocked_inventory_limit_ask = ask.blocked_inventory_limit_ask;
  return result;
}

const QuoteSlotSnapshot& QuoteManager::slot(trading::Side side) const noexcept {
  return slots_[SideIndex(side)];
}

trading::Qty QuoteManager::non_terminal_qty(trading::Side side) const noexcept {
  const QuoteSlotSnapshot& current = slot(side);
  return current.IsNonTerminal() ? current.leaves_qty : 0;
}

std::optional<trading::Price> QuoteManager::non_terminal_price(
    trading::Side side) const noexcept {
  const QuoteSlotSnapshot& current = slot(side);
  if (!current.IsNonTerminal()) {
    return std::nullopt;
  }
  return current.price;
}

trading::Qty QuoteManager::RemainingBuyCapacity() const noexcept {
  if (!config_.max_abs_inventory.has_value()) {
    return std::numeric_limits<trading::Qty>::max();
  }
  const WideInt cap =
      static_cast<WideInt>(*config_.max_abs_inventory) -
      (static_cast<WideInt>(position_) +
       static_cast<WideInt>(non_terminal_qty(trading::Side::kBuy)));
  if (cap <= 0) {
    return 0;
  }
  constexpr WideInt kMax = std::numeric_limits<trading::Qty>::max();
  if (cap > kMax) {
    return std::numeric_limits<trading::Qty>::max();
  }
  return static_cast<trading::Qty>(cap);
}

trading::Qty QuoteManager::RemainingSellCapacity() const noexcept {
  if (!config_.max_abs_inventory.has_value()) {
    return std::numeric_limits<trading::Qty>::max();
  }
  const WideInt cap =
      static_cast<WideInt>(*config_.max_abs_inventory) -
      (-static_cast<WideInt>(position_) +
       static_cast<WideInt>(non_terminal_qty(trading::Side::kSell)));
  if (cap <= 0) {
    return 0;
  }
  constexpr WideInt kMax = std::numeric_limits<trading::Qty>::max();
  if (cap > kMax) {
    return std::numeric_limits<trading::Qty>::max();
  }
  return static_cast<trading::Qty>(cap);
}

}  // namespace mm
