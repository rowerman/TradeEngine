#include "omsledger/clearing/settlement_engine.h"

#include <chrono>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "omsledger/clearing/ledger_records.h"

namespace oms {
namespace {

__extension__ typedef __int128 WideInt;
constexpr std::int64_t kFeeDenominator = 1'000'000;

bool IsValidSide(trading::Side side) noexcept {
  return side == trading::Side::kBuy ||
         side == trading::Side::kSell;
}

bool CalculateNotional(trading::Price price, trading::Qty qty,
                       std::int64_t& notional) {
  const WideInt value =
      static_cast<WideInt>(price) * static_cast<WideInt>(qty);
  if (value < 0 ||
      value > std::numeric_limits<std::int64_t>::max()) {
    return false;
  }
  notional = static_cast<std::int64_t>(value);
  return true;
}

bool CalculateFee(trading::Price price, trading::Qty qty,
                  std::uint32_t fee_rate_ppm,
                  std::int64_t& fee) {
  std::int64_t notional = 0;
  if (!CalculateNotional(price, qty, notional)) {
    return false;
  }
  const WideInt value =
      (static_cast<WideInt>(notional) * fee_rate_ppm +
       kFeeDenominator - 1) /
      kFeeDenominator;
  if (value > std::numeric_limits<std::int64_t>::max()) {
    return false;
  }
  fee = static_cast<std::int64_t>(value);
  return true;
}

bool CalculateBuyerFrozenCash(trading::Price freeze_price,
                              trading::Qty qty,
                              std::uint32_t fee_rate_ppm,
                              std::int64_t& frozen_cash) {
  std::int64_t notional = 0;
  std::int64_t fee = 0;
  if (!CalculateNotional(freeze_price, qty, notional) ||
      !CalculateFee(freeze_price, qty, fee_rate_ppm, fee) ||
      notional >
          std::numeric_limits<std::int64_t>::max() - fee) {
    return false;
  }
  frozen_cash = notional + fee;
  return true;
}

bool AddCash(std::int64_t value, std::int64_t& total) {
  if (value < 0 ||
      total > std::numeric_limits<std::int64_t>::max() - value) {
    return false;
  }
  total += value;
  return true;
}

bool AddQty(trading::Qty value, trading::Qty& total) {
  if (value < 0 ||
      total > std::numeric_limits<trading::Qty>::max() - value) {
    return false;
  }
  total += value;
  return true;
}

bool SameEconomicTrade(const TradeRecord& record,
                       const trading::TradeEvent& trade) {
  return record.trade_id == trade.trade_id &&
         record.symbol_id == trade.symbol_id &&
         record.maker_order_id == trade.maker_order_id &&
         record.maker_account_id == trade.maker_account_id &&
         record.taker_order_id == trade.taker_order_id &&
         record.taker_account_id == trade.taker_account_id &&
         record.buyer_account_id == trade.BuyerAccountId() &&
         record.seller_account_id == trade.SellerAccountId() &&
         record.exec_price == trade.exec_price &&
         record.exec_qty == trade.exec_qty &&
         record.timestamp_ns == trade.timestamp_ns;
}

}  // namespace

SettlementEngine::SettlementEngine(
    LedgerTransactionFactory& transaction_factory,
    SettlementOptions options)
    : transaction_factory_(transaction_factory),
      options_(std::move(options)) {
  if (options_.max_attempts == 0) {
    throw std::invalid_argument("清算最大尝试次数不能为 0");
  }
}

SettlementEngine::AttemptResult SettlementEngine::ReadFailure(
    LedgerReadStatus status, std::string key, std::string detail) {
  std::string message = "账本读取失败: " + key;
  if (!detail.empty()) {
    message += " (" + detail + ")";
  }
  if (status == LedgerReadStatus::kRetryable) {
    return {
        .status = SettlementStatus::kStorageError,
        .retryable = true,
        .message = std::move(message),
    };
  }
  return {
      .status = SettlementStatus::kStorageError,
      .retryable = false,
      .message = std::move(message),
  };
}

SettlementResult SettlementEngine::Settle(
    const TradeSettlementRequest& request) {
  std::string last_message = "清算事务未执行";
  for (std::uint32_t attempt = 1;
       attempt <= options_.max_attempts; ++attempt) {
    AttemptResult result = SettleAttempt(request);
    if (!result.retryable) {
      return {
          .status = result.status,
          .attempts = attempt,
          .message = std::move(result.message),
      };
    }
    last_message = std::move(result.message);
    if (attempt < options_.max_attempts &&
        options_.retry_delay.count() > 0) {
      std::this_thread::sleep_for(options_.retry_delay);
    }
  }
  return {
      .status = SettlementStatus::kRetryExhausted,
      .attempts = options_.max_attempts,
      .message = std::move(last_message),
  };
}

SettlementEngine::AttemptResult SettlementEngine::SettleAttempt(
    const TradeSettlementRequest& request) {
  const trading::TradeEvent& trade = request.trade;
  if (trade.trade_id == 0 || trade.symbol_id == 0 ||
      !IsValidSide(trade.aggressor_side) ||
      trade.exec_price <= 0 || trade.exec_qty <= 0 ||
      trade.maker_leaves_qty < 0 || trade.taker_leaves_qty < 0 ||
      trade.maker_order_id == 0 || trade.taker_order_id == 0 ||
      trade.maker_order_id == trade.taker_order_id ||
      trade.maker_account_id == 0 ||
      trade.taker_account_id == 0 || trade.timestamp_ns == 0) {
    return {
        .status = SettlementStatus::kInvalidRequest,
        .message = "成交事件字段非法",
    };
  }

  std::string trade_key;
  try {
    trade_key = TradeKey(trade);
  } catch (const std::exception&) {
    return {
        .status = SettlementStatus::kInvalidRequest,
        .message = "成交时间无法生成账本日期",
    };
  }

  LedgerOpenResult opened = transaction_factory_.Begin();
  if (opened.status == LedgerOpenStatus::kRetryable) {
    return {
        .status = SettlementStatus::kStorageError,
        .retryable = true,
        .message = "开启清算事务暂时失败: " + opened.message,
    };
  }
  if (opened.status != LedgerOpenStatus::kOpened ||
      opened.transaction == nullptr) {
    return {
        .status = SettlementStatus::kStorageError,
        .message = "无法开启清算事务: " + opened.message,
    };
  }
  LedgerTransaction& transaction = *opened.transaction;

  LedgerReadResult existing = transaction.Get(trade_key);
  if (existing.status == LedgerReadStatus::kRetryable ||
      existing.status == LedgerReadStatus::kStorageError) {
    return ReadFailure(existing.status, trade_key, existing.message);
  }
  if (existing.status == LedgerReadStatus::kFound) {
    TradeRecord record;
    if (!DecodeTrade(existing.value, record) ||
        !SameEconomicTrade(record, trade)) {
      return {
          .status = SettlementStatus::kInconsistentLedger,
          .message = "成交幂等键内容与当前成交不一致",
      };
    }
    return {
        .status = SettlementStatus::kDuplicate,
        .retryable = false,
        .message = {},
    };
  }

  const trading::OrderId buyer_order_id = trade.BuyerOrderId();
  const trading::AccountId buyer_account_id = trade.BuyerAccountId();
  const trading::AccountId seller_account_id = trade.SellerAccountId();
  const trading::Side maker_side =
      trade.aggressor_side == trading::Side::kBuy
          ? trading::Side::kSell
          : trading::Side::kBuy;

  const std::string maker_order_key = OrderKey(trade.maker_order_id);
  const std::string taker_order_key = OrderKey(trade.taker_order_id);
  LedgerReadResult maker_read = transaction.Get(maker_order_key);
  if (maker_read.status != LedgerReadStatus::kFound) {
    return maker_read.status == LedgerReadStatus::kNotFound
               ? ReadFailure(LedgerReadStatus::kRetryable,
                             maker_order_key, "maker 订单暂不可见")
               : ReadFailure(maker_read.status, maker_order_key,
                             maker_read.message);
  }
  LedgerReadResult taker_read = transaction.Get(taker_order_key);
  if (taker_read.status != LedgerReadStatus::kFound) {
    return taker_read.status == LedgerReadStatus::kNotFound
               ? ReadFailure(LedgerReadStatus::kRetryable,
                             taker_order_key, "taker 订单暂不可见")
               : ReadFailure(taker_read.status, taker_order_key,
                             taker_read.message);
  }

  OrderRecord maker_order;
  OrderRecord taker_order;
  if (!DecodeOrder(maker_read.value, maker_order) ||
      !DecodeOrder(taker_read.value, taker_order) ||
      maker_order.order_id != trade.maker_order_id ||
      taker_order.order_id != trade.taker_order_id ||
      maker_order.account_id != trade.maker_account_id ||
      taker_order.account_id != trade.taker_account_id ||
      maker_order.symbol_id != trade.symbol_id ||
      taker_order.symbol_id != trade.symbol_id ||
      maker_order.side != maker_side ||
      taker_order.side != trade.aggressor_side ||
      maker_order.status != OrderLedgerStatus::kWorking ||
      taker_order.status != OrderLedgerStatus::kWorking ||
      maker_order.leaves_qty < trade.exec_qty ||
      taker_order.leaves_qty < trade.exec_qty ||
      maker_order.leaves_qty - trade.exec_qty !=
          trade.maker_leaves_qty ||
      taker_order.leaves_qty - trade.exec_qty !=
          trade.taker_leaves_qty) {
    return {
        .status = SettlementStatus::kInconsistentLedger,
        .message = "订单记录与成交事件不一致",
    };
  }

  const OrderRecord& buyer_order =
      buyer_order_id == maker_order.order_id ? maker_order
                                             : taker_order;
  if (buyer_order.side != trading::Side::kBuy ||
      buyer_order.orig_freeze_price <= 0) {
    return {
        .status = SettlementStatus::kInconsistentLedger,
        .message = "买方订单缺少有效冻结价",
    };
  }

  std::int64_t notional = 0;
  std::int64_t maker_fee = 0;
  std::int64_t taker_fee = 0;
  if (!CalculateNotional(trade.exec_price, trade.exec_qty,
                         notional) ||
      !CalculateFee(trade.exec_price, trade.exec_qty,
                    maker_order.fee_terms.maker_fee_rate_ppm,
                    maker_fee) ||
      !CalculateFee(trade.exec_price, trade.exec_qty,
                    taker_order.fee_terms.taker_fee_rate_ppm,
                    taker_fee)) {
    return {
        .status = SettlementStatus::kInconsistentLedger,
        .message = "成交金额或手续费计算溢出",
    };
  }
  const std::int64_t buyer_fee =
      trade.aggressor_side == trading::Side::kBuy ? taker_fee
                                                  : maker_fee;
  const std::int64_t seller_fee =
      trade.aggressor_side == trading::Side::kBuy ? maker_fee
                                                  : taker_fee;

  std::map<std::string, AccountBalanceRecord> balances;
  const auto load_balance =
      [&](trading::AccountId account_id)
      -> std::optional<AttemptResult> {
    const std::string key = BalanceKey(account_id);
    if (balances.contains(key)) {
      return std::nullopt;
    }
    LedgerReadResult read = transaction.Get(key);
    if (read.status == LedgerReadStatus::kRetryable ||
        read.status == LedgerReadStatus::kStorageError) {
      return ReadFailure(read.status, key, read.message);
    }
    if (read.status == LedgerReadStatus::kNotFound) {
      return ReadFailure(LedgerReadStatus::kRetryable, key,
                         "账户余额暂不可见");
    }
    AccountBalanceRecord record;
    if (!DecodeAccountBalance(read.value, record)) {
      return AttemptResult{
          .status = SettlementStatus::kInconsistentLedger,
          .message = "账户余额记录损坏: " + key,
      };
    }
    balances.emplace(key, record);
    return std::nullopt;
  };

  if (const auto failure = load_balance(buyer_account_id)) {
    return *failure;
  }
  if (const auto failure = load_balance(seller_account_id)) {
    return *failure;
  }

  const std::string buyer_balance_key = BalanceKey(buyer_account_id);
  const std::string seller_balance_key =
      BalanceKey(seller_account_id);
  AccountBalanceRecord& buyer_balance =
      balances.at(buyer_balance_key);
  AccountBalanceRecord& seller_balance =
      balances.at(seller_balance_key);

  const std::uint32_t conservative_buyer_fee_rate =
      buyer_order.fee_terms.ConservativeFeeRatePpm();
  const trading::Qty buyer_leaves_after =
      buyer_order_id == trade.maker_order_id
          ? trade.maker_leaves_qty
          : trade.taker_leaves_qty;
  std::int64_t old_frozen_cash = 0;
  std::int64_t new_frozen_cash = 0;
  if (!CalculateBuyerFrozenCash(
          buyer_order.orig_freeze_price, buyer_order.leaves_qty,
          conservative_buyer_fee_rate, old_frozen_cash) ||
      !CalculateBuyerFrozenCash(
          buyer_order.orig_freeze_price, buyer_leaves_after,
          conservative_buyer_fee_rate, new_frozen_cash) ||
      old_frozen_cash < new_frozen_cash) {
    return {
        .status = SettlementStatus::kInconsistentLedger,
        .message = "买方冻结资金计算失败",
    };
  }
  const std::int64_t released_cash =
      old_frozen_cash - new_frozen_cash;
  if (notional >
      std::numeric_limits<std::int64_t>::max() - buyer_fee) {
    return {
        .status = SettlementStatus::kInconsistentLedger,
        .message = "买方实际支出溢出",
    };
  }
  const std::int64_t buyer_cost = notional + buyer_fee;
  if (released_cash < buyer_cost ||
      buyer_balance.frozen_cash < released_cash) {
    return {
        .status = SettlementStatus::kInconsistentLedger,
        .message = "买方冻结资金不足",
    };
  }
  const std::int64_t buyer_refund = released_cash - buyer_cost;
  if (!AddCash(buyer_refund, buyer_balance.available_cash)) {
    return {
        .status = SettlementStatus::kInconsistentLedger,
        .message = "买方可用资金溢出",
    };
  }
  buyer_balance.frozen_cash -= released_cash;
  ++buyer_balance.version;

  if (notional < seller_fee) {
    return {
        .status = SettlementStatus::kInconsistentLedger,
        .message = "卖方成交收入不足以支付手续费",
    };
  }
  const std::int64_t seller_proceeds = notional - seller_fee;
  if (!AddCash(seller_proceeds, seller_balance.available_cash)) {
    return {
        .status = SettlementStatus::kInconsistentLedger,
        .message = "卖方可用资金溢出",
    };
  }
  ++seller_balance.version;

  std::map<std::string, PositionRecord> positions;
  const std::string buyer_position_key =
      PositionKey(buyer_account_id, trade.symbol_id);
  const std::string seller_position_key =
      PositionKey(seller_account_id, trade.symbol_id);
  const auto load_position =
      [&](const std::string& key,
          bool required) -> std::optional<AttemptResult> {
    if (positions.contains(key)) {
      return std::nullopt;
    }
    LedgerReadResult read = transaction.Get(key);
    if (read.status == LedgerReadStatus::kRetryable ||
        read.status == LedgerReadStatus::kStorageError) {
      return ReadFailure(read.status, key, read.message);
    }
    if (read.status == LedgerReadStatus::kNotFound) {
      if (required) {
        return ReadFailure(LedgerReadStatus::kRetryable, key,
                           "卖方持仓暂不可见");
      }
      positions.emplace(key, PositionRecord{});
      return std::nullopt;
    }
    PositionRecord record;
    if (!DecodePosition(read.value, record)) {
      return AttemptResult{
          .status = SettlementStatus::kInconsistentLedger,
          .message = "持仓记录损坏: " + key,
      };
    }
    positions.emplace(key, record);
    return std::nullopt;
  };

  const bool same_position =
      buyer_position_key == seller_position_key;
  if (const auto failure = load_position(seller_position_key, true)) {
    return *failure;
  }
  if (!same_position) {
    if (const auto failure = load_position(buyer_position_key, false)) {
      return *failure;
    }
  } else {
    positions.emplace(buyer_position_key,
                      positions.at(seller_position_key));
  }

  PositionRecord& seller_position =
      positions.at(seller_position_key);
  if (seller_position.frozen_qty < trade.exec_qty) {
    return {
        .status = SettlementStatus::kInconsistentLedger,
        .message = "卖方冻结持仓不足",
    };
  }
  seller_position.frozen_qty -= trade.exec_qty;

  if (same_position) {
    if (!AddQty(trade.exec_qty, seller_position.available_qty)) {
      return {
          .status = SettlementStatus::kInconsistentLedger,
          .message = "买方可用持仓溢出",
      };
    }
  } else {
    PositionRecord& buyer_position =
        positions.at(buyer_position_key);
    const WideInt old_total =
        static_cast<WideInt>(buyer_position.available_qty) +
        buyer_position.frozen_qty;
    if (old_total < 0 ||
        old_total >
            std::numeric_limits<std::int64_t>::max()) {
      return {
          .status = SettlementStatus::kInconsistentLedger,
          .message = "买方原持仓数量非法",
      };
    }
    const WideInt new_total = old_total + trade.exec_qty;
    const WideInt weighted_cost =
        static_cast<WideInt>(buyer_position.avg_cost) * old_total +
        notional;
    const WideInt new_avg_cost =
        new_total == 0 ? 0 : weighted_cost / new_total;
    if (new_avg_cost < 0 ||
        new_avg_cost > std::numeric_limits<std::int64_t>::max() ||
        !AddQty(trade.exec_qty, buyer_position.available_qty)) {
      return {
          .status = SettlementStatus::kInconsistentLedger,
          .message = "买方持仓更新溢出",
      };
    }
    buyer_position.avg_cost =
        static_cast<std::int64_t>(new_avg_cost);
  }

  const auto update_order =
      [&](OrderRecord& order, trading::Qty leaves_qty,
          std::int64_t fee) -> bool {
    if (!AddQty(trade.exec_qty, order.cum_qty) ||
        !AddCash(notional, order.cumulative_notional) ||
        !AddCash(fee, order.total_fee)) {
      return false;
    }
    order.leaves_qty = leaves_qty;
    order.avg_price =
        order.cum_qty == 0
            ? 0
            : order.cumulative_notional / order.cum_qty;
    order.status = leaves_qty == 0
                       ? OrderLedgerStatus::kFilled
                       : OrderLedgerStatus::kWorking;
    return true;
  };

  if (!update_order(maker_order, trade.maker_leaves_qty, maker_fee) ||
      !update_order(taker_order, trade.taker_leaves_qty, taker_fee)) {
    return {
        .status = SettlementStatus::kInconsistentLedger,
        .message = "订单累计成交数据溢出",
    };
  }

  const TradeRecord trade_record{
      .trade_id = trade.trade_id,
      .symbol_id = trade.symbol_id,
      .maker_order_id = trade.maker_order_id,
      .maker_account_id = trade.maker_account_id,
      .taker_order_id = trade.taker_order_id,
      .taker_account_id = trade.taker_account_id,
      .buyer_account_id = buyer_account_id,
      .seller_account_id = seller_account_id,
      .exec_price = trade.exec_price,
      .exec_qty = trade.exec_qty,
      .maker_fee = maker_fee,
      .taker_fee = taker_fee,
      .timestamp_ns = trade.timestamp_ns,
  };

  if (!transaction.Put(maker_order_key, EncodeOrder(maker_order)) ||
      !transaction.Put(taker_order_key, EncodeOrder(taker_order)) ||
      !transaction.Put(trade_key, EncodeTrade(trade_record))) {
    return {
        .status = SettlementStatus::kStorageError,
        .message = "清算事务写缓冲失败",
    };
  }
  for (const auto& [key, balance] : balances) {
    if (!transaction.Put(key, EncodeAccountBalance(balance))) {
      return {
          .status = SettlementStatus::kStorageError,
          .message = "账户余额写缓冲失败: " + key,
      };
    }
  }
  for (const auto& [key, position] : positions) {
    if (!transaction.Put(key, EncodePosition(position))) {
      return {
          .status = SettlementStatus::kStorageError,
          .message = "持仓写缓冲失败: " + key,
      };
    }
  }

  switch (transaction.Commit()) {
    case LedgerTransaction::CommitStatus::kCommitted:
      return {
          .status = SettlementStatus::kApplied,
          .retryable = false,
          .message = {},
      };
    case LedgerTransaction::CommitStatus::kRetryable:
      return {
          .status = SettlementStatus::kStorageError,
          .retryable = true,
          .message = "清算事务提交冲突或暂不可用",
      };
    case LedgerTransaction::CommitStatus::kStorageError:
      return {
          .status = SettlementStatus::kStorageError,
          .message = "清算事务提交失败",
      };
  }
  return {
      .status = SettlementStatus::kStorageError,
      .message = "未知清算事务状态",
  };
}

}  // namespace oms
