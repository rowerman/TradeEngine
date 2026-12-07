#include "matchcore/book/order_book.h"

namespace matchcore::detail {

namespace {

[[nodiscard]] bool IsValidSide(trading::Side side) noexcept {
  return side == trading::Side::kBuy || side == trading::Side::kSell;
}

}  // namespace

bool IsValidNewOrderCommand(const trading::OrderCommand& command,
                            trading::SymbolId symbol_id) noexcept {
  if (command.symbol_id != symbol_id || command.order_id == 0 ||
      command.qty <= 0 || !IsValidSide(command.side)) {
    return false;
  }

  switch (command.order_type) {
    case trading::OrderType::kLimit:
    case trading::OrderType::kIOC:
    case trading::OrderType::kFOK:
      return command.price > 0;
    case trading::OrderType::kMarket:
      return command.price == 0;
  }
  return false;
}

bool IsValidCancelCommand(const trading::OrderCommand& command,
                          trading::SymbolId symbol_id) noexcept {
  return command.cmd_type == trading::CmdType::kCancelOrder &&
         command.symbol_id == symbol_id && command.order_id != 0;
}

trading::OrderAckEvent MakeAckEvent(
    const trading::OrderCommand& command) noexcept {
  return {
      .req_id = command.req_id,
      .order_id = command.order_id,
      .account_id = command.account_id,
      .symbol_id = command.symbol_id,
      .side = command.side,
      .order_type = command.order_type,
      .price = command.price,
      .qty = command.qty,
      .timestamp_ns = command.timestamp_ns,
  };
}

trading::OrderRejectedEvent MakeRejectedEvent(
    const trading::OrderCommand& command,
    trading::RejectReason reason) noexcept {
  return {
      .req_id = command.req_id,
      .order_id = command.order_id,
      .account_id = command.account_id,
      .symbol_id = command.symbol_id,
      .side = command.side,
      .reason = reason,
      .cmd_type = command.cmd_type,
      .price = command.price,
      .qty = command.qty,
      .timestamp_ns = command.timestamp_ns,
  };
}

trading::OrderCanceledEvent MakeCanceledEvent(
    const trading::OrderCommand& command, trading::OrderId order_id,
    trading::AccountId account_id, trading::Side side,
    trading::Qty canceled_qty) noexcept {
  return {
      .req_id = command.req_id,
      .order_id = order_id,
      .account_id = account_id,
      .symbol_id = command.symbol_id,
      .side = side,
      .canceled_qty = canceled_qty,
      .timestamp_ns = command.timestamp_ns,
  };
}

}  // namespace matchcore::detail
