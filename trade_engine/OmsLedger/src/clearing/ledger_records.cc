#include "omsledger/clearing/ledger_records.h"

#include <chrono>
#include <limits>
#include <stdexcept>
#include <utility>

namespace oms {
namespace {

constexpr std::string_view kMagic = "OMSR";
constexpr std::uint8_t kVersion = 1;
constexpr std::uint8_t kAccountType = 1;
constexpr std::uint8_t kPositionType = 2;
constexpr std::uint8_t kOrderType = 3;
constexpr std::uint8_t kTradeType = 4;

class Writer {
 public:
  explicit Writer(std::uint8_t type) {
    value_.append(kMagic);
    PutU8(type);
    PutU8(kVersion);
  }

  void PutU8(std::uint8_t value) {
    value_.push_back(static_cast<char>(value));
  }

  void PutU32(std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
      PutU8(static_cast<std::uint8_t>(value >> shift));
    }
  }

  void PutU64(std::uint64_t value) {
    for (int shift = 0; shift < 64; shift += 8) {
      PutU8(static_cast<std::uint8_t>(value >> shift));
    }
  }

  void PutI64(std::int64_t value) {
    PutU64(static_cast<std::uint64_t>(value));
  }

  std::string Finish() && { return std::move(value_); }

 private:
  std::string value_;
};

class Reader {
 public:
  explicit Reader(std::string_view value, std::uint8_t type)
      : value_(value), type_(type) {
    if (!ReadMagicAndHeader()) {
      valid_ = false;
    }
  }

  bool ReadU8(std::uint8_t& value) {
    if (!valid_ || position_ >= value_.size()) {
      valid_ = false;
      return false;
    }
    value = static_cast<std::uint8_t>(value_[position_++]);
    return true;
  }

  bool ReadU32(std::uint32_t& value) {
    value = 0;
    for (int shift = 0; shift < 32; shift += 8) {
      std::uint8_t byte = 0;
      if (!ReadU8(byte)) {
        return false;
      }
      value |= static_cast<std::uint32_t>(byte) << shift;
    }
    return true;
  }

  bool ReadU64(std::uint64_t& value) {
    value = 0;
    for (int shift = 0; shift < 64; shift += 8) {
      std::uint8_t byte = 0;
      if (!ReadU8(byte)) {
        return false;
      }
      value |= static_cast<std::uint64_t>(byte) << shift;
    }
    return true;
  }

  bool ReadI64(std::int64_t& value) {
    std::uint64_t encoded = 0;
    if (!ReadU64(encoded)) {
      return false;
    }
    value = static_cast<std::int64_t>(encoded);
    return true;
  }

  bool Done() const noexcept {
    return valid_ && position_ == value_.size();
  }

 private:
  bool ReadMagicAndHeader() {
    if (value_.size() < kMagic.size() + 2 ||
        value_.substr(0, kMagic.size()) != kMagic) {
      return false;
    }
    position_ = kMagic.size();
    std::uint8_t type = 0;
    std::uint8_t version = 0;
    return ReadU8(type) && ReadU8(version) &&
           type == type_ && version == kVersion;
  }

  std::string_view value_;
  std::size_t position_{0};
  std::uint8_t type_{0};
  bool valid_{true};
};

std::string Pad20(std::uint64_t value) {
  std::string result = std::to_string(value);
  if (result.size() < 20) {
    result.insert(result.begin(), 20 - result.size(), '0');
  }
  return result;
}

bool IsValidSide(trading::Side side) noexcept {
  return side == trading::Side::kBuy || side == trading::Side::kSell;
}

bool IsValidOrderStatus(OrderLedgerStatus status) noexcept {
  switch (status) {
    case OrderLedgerStatus::kWorking:
    case OrderLedgerStatus::kFilled:
    case OrderLedgerStatus::kCanceled:
    case OrderLedgerStatus::kRejected:
      return true;
  }
  return false;
}

template <typename Enum>
bool ReadEnum(Reader& reader, Enum& value) {
  std::uint8_t encoded = 0;
  if (!reader.ReadU8(encoded)) {
    return false;
  }
  value = static_cast<Enum>(encoded);
  return true;
}

std::string UtcDate(std::uint64_t timestamp_ns) {
  if (timestamp_ns == 0) {
    throw std::invalid_argument("成交时间不能为 0");
  }
  const std::chrono::sys_seconds time_point{
      std::chrono::duration_cast<std::chrono::seconds>(
          std::chrono::nanoseconds(timestamp_ns))};
  const std::chrono::sys_days day_point =
      std::chrono::floor<std::chrono::days>(time_point);
  const std::chrono::year_month_day date{day_point};
  if (!date.ok()) {
    throw std::invalid_argument("成交时间无法转换为日期");
  }

  const int year = static_cast<int>(date.year());
  const unsigned month = static_cast<unsigned>(date.month());
  const unsigned day = static_cast<unsigned>(date.day());
  std::string result = std::to_string(year);
  result.push_back(static_cast<char>('0' + (month / 10)));
  result.push_back(static_cast<char>('0' + (month % 10)));
  result.push_back(static_cast<char>('0' + (day / 10)));
  result.push_back(static_cast<char>('0' + (day % 10)));
  return result;
}

}  // namespace

std::string BalanceKey(trading::AccountId account_id) {
  return "oms/acct/" + std::to_string(account_id) + "/bal";
}

std::string PositionKey(trading::AccountId account_id,
                        trading::SymbolId symbol_id) {
  return "oms/acct/" + std::to_string(account_id) + "/pos/" +
         std::to_string(symbol_id);
}

std::string OrderKey(trading::OrderId order_id) {
  return "oms/ord/" + Pad20(order_id);
}

std::string TradeKey(std::uint64_t timestamp_ns,
                     trading::TradeId trade_id) {
  return "oms/trd/" + UtcDate(timestamp_ns) + "/" +
         Pad20(trade_id);
}

std::string TradeKey(const trading::TradeEvent& trade) {
  return TradeKey(trade.timestamp_ns, trade.trade_id);
}

std::string EncodeAccountBalance(
    const AccountBalanceRecord& record) {
  Writer writer(kAccountType);
  writer.PutI64(record.available_cash);
  writer.PutI64(record.frozen_cash);
  writer.PutU64(record.version);
  return std::move(writer).Finish();
}

std::string EncodePosition(const PositionRecord& record) {
  Writer writer(kPositionType);
  writer.PutI64(record.available_qty);
  writer.PutI64(record.frozen_qty);
  writer.PutI64(record.avg_cost);
  return std::move(writer).Finish();
}

std::string EncodeOrder(const OrderRecord& record) {
  Writer writer(kOrderType);
  writer.PutU64(record.order_id);
  writer.PutU64(record.account_id);
  writer.PutU32(record.symbol_id);
  writer.PutU8(static_cast<std::uint8_t>(record.side));
  writer.PutU8(static_cast<std::uint8_t>(record.status));
  writer.PutI64(record.orig_freeze_price);
  writer.PutI64(record.leaves_qty);
  writer.PutI64(record.cum_qty);
  writer.PutI64(record.cumulative_notional);
  writer.PutI64(record.avg_price);
  writer.PutI64(record.total_fee);
  writer.PutU32(record.fee_terms.maker_fee_rate_ppm);
  writer.PutU32(record.fee_terms.taker_fee_rate_ppm);
  return std::move(writer).Finish();
}

std::string EncodeTrade(const TradeRecord& record) {
  Writer writer(kTradeType);
  writer.PutU64(record.trade_id);
  writer.PutU32(record.symbol_id);
  writer.PutU64(record.maker_order_id);
  writer.PutU64(record.maker_account_id);
  writer.PutU64(record.taker_order_id);
  writer.PutU64(record.taker_account_id);
  writer.PutU64(record.buyer_account_id);
  writer.PutU64(record.seller_account_id);
  writer.PutI64(record.exec_price);
  writer.PutI64(record.exec_qty);
  writer.PutI64(record.maker_fee);
  writer.PutI64(record.taker_fee);
  writer.PutU64(record.timestamp_ns);
  return std::move(writer).Finish();
}

bool DecodeAccountBalance(std::string_view value,
                          AccountBalanceRecord& record) {
  Reader reader(value, kAccountType);
  AccountBalanceRecord decoded;
  if (!reader.ReadI64(decoded.available_cash) ||
      !reader.ReadI64(decoded.frozen_cash) ||
      !reader.ReadU64(decoded.version) || !reader.Done() ||
      decoded.available_cash < 0 || decoded.frozen_cash < 0) {
    return false;
  }
  record = decoded;
  return true;
}

bool DecodePosition(std::string_view value, PositionRecord& record) {
  Reader reader(value, kPositionType);
  PositionRecord decoded;
  if (!reader.ReadI64(decoded.available_qty) ||
      !reader.ReadI64(decoded.frozen_qty) ||
      !reader.ReadI64(decoded.avg_cost) || !reader.Done() ||
      decoded.available_qty < 0 || decoded.frozen_qty < 0 ||
      decoded.avg_cost < 0) {
    return false;
  }
  record = decoded;
  return true;
}

bool DecodeOrder(std::string_view value, OrderRecord& record) {
  Reader reader(value, kOrderType);
  OrderRecord decoded;
  if (!reader.ReadU64(decoded.order_id) ||
      !reader.ReadU64(decoded.account_id) ||
      !reader.ReadU32(decoded.symbol_id) ||
      !ReadEnum(reader, decoded.side) ||
      !ReadEnum(reader, decoded.status) ||
      !reader.ReadI64(decoded.orig_freeze_price) ||
      !reader.ReadI64(decoded.leaves_qty) ||
      !reader.ReadI64(decoded.cum_qty) ||
      !reader.ReadI64(decoded.cumulative_notional) ||
      !reader.ReadI64(decoded.avg_price) ||
      !reader.ReadI64(decoded.total_fee) ||
      !reader.ReadU32(decoded.fee_terms.maker_fee_rate_ppm) ||
      !reader.ReadU32(decoded.fee_terms.taker_fee_rate_ppm) ||
      !reader.Done() || decoded.order_id == 0 ||
      decoded.account_id == 0 || decoded.symbol_id == 0 ||
      !IsValidSide(decoded.side) ||
      !IsValidOrderStatus(decoded.status) ||
      decoded.orig_freeze_price < 0 || decoded.leaves_qty < 0 ||
      decoded.cum_qty < 0 || decoded.cumulative_notional < 0 ||
      decoded.avg_price < 0 || decoded.total_fee < 0 ||
      !decoded.fee_terms.IsValid()) {
    return false;
  }
  record = decoded;
  return true;
}

bool DecodeTrade(std::string_view value, TradeRecord& record) {
  Reader reader(value, kTradeType);
  TradeRecord decoded;
  if (!reader.ReadU64(decoded.trade_id) ||
      !reader.ReadU32(decoded.symbol_id) ||
      !reader.ReadU64(decoded.maker_order_id) ||
      !reader.ReadU64(decoded.maker_account_id) ||
      !reader.ReadU64(decoded.taker_order_id) ||
      !reader.ReadU64(decoded.taker_account_id) ||
      !reader.ReadU64(decoded.buyer_account_id) ||
      !reader.ReadU64(decoded.seller_account_id) ||
      !reader.ReadI64(decoded.exec_price) ||
      !reader.ReadI64(decoded.exec_qty) ||
      !reader.ReadI64(decoded.maker_fee) ||
      !reader.ReadI64(decoded.taker_fee) ||
      !reader.ReadU64(decoded.timestamp_ns) || !reader.Done() ||
      decoded.trade_id == 0 || decoded.symbol_id == 0 ||
      decoded.maker_order_id == 0 ||
      decoded.maker_account_id == 0 ||
      decoded.taker_order_id == 0 ||
      decoded.taker_account_id == 0 ||
      decoded.buyer_account_id == 0 ||
      decoded.seller_account_id == 0 ||
      decoded.exec_price <= 0 || decoded.exec_qty <= 0 ||
      decoded.maker_fee < 0 || decoded.taker_fee < 0 ||
      decoded.timestamp_ns == 0) {
    return false;
  }
  record = decoded;
  return true;
}

}  // namespace oms
