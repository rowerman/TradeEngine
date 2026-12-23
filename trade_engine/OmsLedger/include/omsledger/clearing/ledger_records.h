#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "trading_common/events.h"

namespace oms {

enum class OrderLedgerStatus : std::uint8_t {
  kWorking = 0,
  kFilled = 1,
  kCanceled = 2,
  kRejected = 3,
};

struct AccountBalanceRecord {
  std::int64_t available_cash{0};
  std::int64_t frozen_cash{0};
  std::uint64_t version{0};
};

struct PositionRecord {
  std::int64_t available_qty{0};
  std::int64_t frozen_qty{0};
  std::int64_t avg_cost{0};
};

struct OrderRecord {
  trading::OrderId order_id{0};
  trading::AccountId account_id{0};
  trading::SymbolId symbol_id{0};
  trading::Side side{trading::Side::kBuy};
  OrderLedgerStatus status{OrderLedgerStatus::kWorking};
  trading::Price orig_freeze_price{0};
  trading::Qty leaves_qty{0};
  trading::Qty cum_qty{0};
  std::int64_t cumulative_notional{0};
  trading::Price avg_price{0};
  std::int64_t total_fee{0};
  trading::OrderFeeTerms fee_terms;
};

struct TradeRecord {
  trading::TradeId trade_id{0};
  trading::SymbolId symbol_id{0};
  trading::OrderId maker_order_id{0};
  trading::AccountId maker_account_id{0};
  trading::OrderId taker_order_id{0};
  trading::AccountId taker_account_id{0};
  trading::AccountId buyer_account_id{0};
  trading::AccountId seller_account_id{0};
  trading::Price exec_price{0};
  trading::Qty exec_qty{0};
  std::int64_t maker_fee{0};
  std::int64_t taker_fee{0};
  std::uint64_t timestamp_ns{0};
};

std::string BalanceKey(trading::AccountId account_id);
std::string PositionKey(trading::AccountId account_id,
                        trading::SymbolId symbol_id);
std::string OrderKey(trading::OrderId order_id);
std::string TradeKey(std::uint64_t timestamp_ns,
                     trading::TradeId trade_id);
std::string TradeKey(const trading::TradeEvent& trade);

std::string EncodeAccountBalance(const AccountBalanceRecord& record);
std::string EncodePosition(const PositionRecord& record);
std::string EncodeOrder(const OrderRecord& record);
std::string EncodeTrade(const TradeRecord& record);

bool DecodeAccountBalance(std::string_view value,
                          AccountBalanceRecord& record);
bool DecodePosition(std::string_view value, PositionRecord& record);
bool DecodeOrder(std::string_view value, OrderRecord& record);
bool DecodeTrade(std::string_view value, TradeRecord& record);

}  // namespace oms
