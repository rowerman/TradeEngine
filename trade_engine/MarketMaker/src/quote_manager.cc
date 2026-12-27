#include "mm/quote_manager.h"

#include <algorithm>
#include <charconv>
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

}  // namespace

QuoteManager::QuoteManager(QuoteManagerConfig config,
                           IStrategyTransport& transport) noexcept
    : config_(config), transport_(transport) {}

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
    (void)TrySendNewOrder(side, target_price, target_qty, now_ns, result);
    return;
  }

  const bool matches = target_active && target_price == slot.price &&
                       target_qty == slot.qty;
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
      if (slot.order_id == 0 && report.order_id != 0) {
        slot.order_id = report.order_id;
      }
      if (report.leaves_qty <= 0) {
        slot = QuoteSlotSnapshot{};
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
      slot = QuoteSlotSnapshot{};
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
    slot = QuoteSlotSnapshot{};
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

QuoteUpdateResult QuoteManager::CancelSide(trading::Side side,
                                           std::uint64_t now_ns) {
  QuoteUpdateResult result;
  if (!IsValidSide(side)) {
    return result;
  }
  QuoteSlotSnapshot& slot = slots_[SideIndex(side)];
  switch (slot.state) {
    case QuoteSlotState::kIdle:
      break;
    case QuoteSlotState::kPendingNew:
      slot.cancel_requested = true;
      break;
    case QuoteSlotState::kLive:
      (void)TryCancelLiveSlot(side, now_ns, result);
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

}  // namespace mm
