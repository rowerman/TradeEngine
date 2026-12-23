#include "omsledger/clearing/state_exporter.h"

#include <charconv>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "omsledger/clearing/ledger_records.h"

namespace oms {
namespace {

__extension__ typedef __int128 WideInt;
constexpr std::uint32_t kFeeDenominator = 1'000'000;
constexpr std::string_view kAccountPrefix = "oms/acct/";
constexpr std::string_view kOrderPrefix = "oms/ord/";

bool ParseUnsigned(std::string_view value, std::uint64_t& parsed) {
  if (value.empty()) {
    return false;
  }
  parsed = 0;
  const auto [end, error] =
      std::from_chars(value.data(), value.data() + value.size(), parsed);
  return error == std::errc{} && end == value.data() + value.size();
}

bool ParseBalanceKey(std::string_view key,
                     trading::AccountId& account_id) {
  if (!key.starts_with(kAccountPrefix) || !key.ends_with("/bal")) {
    return false;
  }
  const std::string_view encoded = key.substr(
      kAccountPrefix.size(),
      key.size() - kAccountPrefix.size() - 4);
  return ParseUnsigned(encoded, account_id) && account_id != 0 &&
         BalanceKey(account_id) == key;
}

bool ParsePositionKey(std::string_view key,
                      trading::AccountId& account_id,
                      trading::SymbolId& symbol_id) {
  if (!key.starts_with(kAccountPrefix)) {
    return false;
  }
  const std::size_t separator = key.find("/pos/", kAccountPrefix.size());
  if (separator == std::string_view::npos) {
    return false;
  }
  const std::string_view encoded_account =
      key.substr(kAccountPrefix.size(),
                 separator - kAccountPrefix.size());
  const std::string_view encoded_symbol =
      key.substr(separator + 5);
  std::uint64_t parsed_account = 0;
  std::uint64_t parsed_symbol = 0;
  if (!ParseUnsigned(encoded_account, parsed_account) ||
      !ParseUnsigned(encoded_symbol, parsed_symbol) ||
      parsed_symbol >
          std::numeric_limits<trading::SymbolId>::max()) {
    return false;
  }
  account_id = parsed_account;
  symbol_id = static_cast<trading::SymbolId>(parsed_symbol);
  return account_id != 0 && symbol_id != 0 &&
         PositionKey(account_id, symbol_id) == key;
}

bool ParseOrderKey(std::string_view key,
                   trading::OrderId& order_id) {
  if (!key.starts_with(kOrderPrefix)) {
    return false;
  }
  return ParseUnsigned(key.substr(kOrderPrefix.size()), order_id) &&
         OrderKey(order_id) == key;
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

bool CalculateEstimatedFee(trading::Price price, trading::Qty qty,
                           std::uint32_t fee_rate_ppm,
                           std::int64_t& estimated_fee) {
  if (price <= 0 || qty <= 0 || fee_rate_ppm > kFeeDenominator) {
    return false;
  }
  const WideInt notional =
      static_cast<WideInt>(price) * static_cast<WideInt>(qty);
  const WideInt fee =
      (notional * fee_rate_ppm + kFeeDenominator - 1) /
      kFeeDenominator;
  if (fee < 0 ||
      fee > std::numeric_limits<std::int64_t>::max()) {
    return false;
  }
  estimated_fee = static_cast<std::int64_t>(fee);
  return true;
}

}  // namespace

StateExporter::AttemptResult StateExporter::ScanFailure(
    const LedgerScanResult& scan) {
  StateExportStatus status = StateExportStatus::kStorageError;
  bool retryable = false;
  switch (scan.status) {
    case LedgerScanStatus::kRetryable:
      retryable = true;
      break;
    case LedgerScanStatus::kCorruptLedger:
      status = StateExportStatus::kCorruptLedger;
      break;
    case LedgerScanStatus::kStorageError:
      break;
    case LedgerScanStatus::kOk:
      break;
  }
  return {
      .status = status,
      .retryable = retryable,
      .accounts = {},
      .message = scan.message,
  };
}

StateExporter::AttemptResult StateExporter::BuildAccounts(
    std::map<trading::AccountId, AccountBalanceRecord> balances,
    std::map<trading::AccountId,
             std::map<trading::SymbolId, PositionRecord>> positions,
    std::map<trading::AccountId, std::vector<OrderRecord>> orders) {
  for (const auto& [account_id, unused] : positions) {
    static_cast<void>(unused);
    if (!balances.contains(account_id)) {
      return {
          .status = StateExportStatus::kInconsistentLedger,
          .accounts = {},
          .message =
              "持仓缺少账户余额: " + std::to_string(account_id),
      };
    }
  }
  for (const auto& [account_id, account_orders] : orders) {
    if (!balances.contains(account_id)) {
      return {
          .status = StateExportStatus::kInconsistentLedger,
          .accounts = {},
          .message =
              "活跃订单缺少账户余额: " + std::to_string(account_id),
      };
    }
    static_cast<void>(account_orders);
  }

  StateExporter::AttemptResult result{
      .status = StateExportStatus::kExported,
      .retryable = false,
      .accounts = {},
      .message = {},
  };
  result.accounts.reserve(balances.size());
  // 每个账户的冻结资金和冻结持仓必须能由活跃挂单完整解释。
  for (const auto& [account_id, balance] : balances) {
    riskgate::AccountInitialState state{
        .account_id = account_id,
        .available_cash = balance.available_cash,
        .frozen_cash = balance.frozen_cash,
        .positions = {},
        .active_orders = {},
    };

    const auto account_positions = positions.find(account_id);
    if (account_positions != positions.end()) {
      state.positions.reserve(account_positions->second.size());
      for (const auto& [symbol_id, position] :
           account_positions->second) {
        state.positions.push_back({
            .symbol_id = symbol_id,
            .available_qty = position.available_qty,
            .frozen_qty = position.frozen_qty,
        });
      }
    }

    std::map<trading::SymbolId, trading::Qty> sold_frozen;
    std::int64_t buy_frozen_cash = 0;
    const auto account_orders = orders.find(account_id);
    if (account_orders != orders.end()) {
      state.active_orders.reserve(account_orders->second.size());
      for (const OrderRecord& order : account_orders->second) {
        if (order.leaves_qty <= 0 ||
            order.cum_qty >
                std::numeric_limits<trading::Qty>::max() -
                    order.leaves_qty) {
          return {
              .status = StateExportStatus::kInconsistentLedger,
              .accounts = {},
              .message =
                  "活跃订单数量非法: " +
                  std::to_string(order.order_id),
          };
        }
        const trading::Qty original_qty =
            order.cum_qty + order.leaves_qty;
        if (order.side == trading::Side::kBuy) {
          std::int64_t estimated_fee = 0;
          if (order.orig_freeze_price <= 0 ||
              !CalculateEstimatedFee(
                  order.orig_freeze_price, order.leaves_qty,
                  order.fee_terms.ConservativeFeeRatePpm(),
                  estimated_fee)) {
            return {
                .status = StateExportStatus::kInconsistentLedger,
                .accounts = {},
                .message =
                    "活跃买单冻结参数非法: " +
                    std::to_string(order.order_id),
            };
          }
          const WideInt notional =
              static_cast<WideInt>(order.orig_freeze_price) *
              order.leaves_qty;
          const WideInt frozen_cash = notional + estimated_fee;
          if (frozen_cash >
              std::numeric_limits<std::int64_t>::max()) {
            return {
                .status = StateExportStatus::kInconsistentLedger,
                .accounts = {},
                .message =
                    "活跃买单冻结金额溢出: " +
                    std::to_string(order.order_id),
            };
          }
          if (!AddCash(static_cast<std::int64_t>(frozen_cash),
                       buy_frozen_cash)) {
            return {
                .status = StateExportStatus::kInconsistentLedger,
                .accounts = {},
                .message =
                    "账户买单冻结总额溢出: " +
                    std::to_string(account_id),
            };
          }
          state.active_orders.push_back({
              .order_id = order.order_id,
              .symbol_id = order.symbol_id,
              .side = order.side,
              .orig_freeze_price = order.orig_freeze_price,
              .orig_qty = original_qty,
              .leaves_qty = order.leaves_qty,
              .fee_terms = order.fee_terms,
              .estimated_fee = estimated_fee,
          });
        } else if (order.side == trading::Side::kSell) {
          if (order.orig_freeze_price != 0 ||
              !AddQty(order.leaves_qty,
                      sold_frozen[order.symbol_id])) {
            return {
                .status = StateExportStatus::kInconsistentLedger,
                .accounts = {},
                .message =
                    "活跃卖单冻结数量非法: " +
                    std::to_string(order.order_id),
            };
          }
          state.active_orders.push_back({
              .order_id = order.order_id,
              .symbol_id = order.symbol_id,
              .side = order.side,
              .orig_freeze_price = 0,
              .orig_qty = original_qty,
              .leaves_qty = order.leaves_qty,
              .fee_terms = order.fee_terms,
              .estimated_fee = 0,
          });
        } else {
          return {
              .status = StateExportStatus::kCorruptLedger,
              .accounts = {},
              .message =
                  "活跃订单方向非法: " +
                  std::to_string(order.order_id),
          };
        }
      }
    }
    if (buy_frozen_cash != balance.frozen_cash) {
      return {
          .status = StateExportStatus::kInconsistentLedger,
          .accounts = {},
          .message =
              "账户冻结资金与活跃买单不一致: " +
              std::to_string(account_id),
      };
    }

    const auto account_position_map = positions.find(account_id);
    if (account_position_map != positions.end()) {
      for (const auto& [symbol_id, position] :
           account_position_map->second) {
        const trading::Qty expected =
            sold_frozen.contains(symbol_id)
                ? sold_frozen.at(symbol_id)
                : 0;
        if (position.frozen_qty != expected) {
          return {
              .status = StateExportStatus::kInconsistentLedger,
              .accounts = {},
              .message =
                  "持仓冻结数量与活跃卖单不一致: account=" +
                  std::to_string(account_id) +
                  ", symbol=" + std::to_string(symbol_id),
          };
        }
      }
    }
    for (const auto& [symbol_id, frozen_qty] : sold_frozen) {
      const auto found_positions = positions.find(account_id);
      const bool found =
          found_positions != positions.end() &&
          found_positions->second.contains(symbol_id);
      if (frozen_qty > 0 && !found) {
        return {
            .status = StateExportStatus::kInconsistentLedger,
            .accounts = {},
            .message =
                "活跃卖单缺少冻结持仓: account=" +
                std::to_string(account_id) +
                ", symbol=" + std::to_string(symbol_id),
        };
      }
    }
    result.accounts.push_back(std::move(state));
  }
  return result;
}

StateExporter::StateExporter(
    LedgerTransactionFactory& transaction_factory,
    StateExportOptions options)
    : transaction_factory_(transaction_factory),
      options_(std::move(options)) {
  if (options_.max_attempts == 0) {
    throw std::invalid_argument("状态导出最大尝试次数不能为 0");
  }
}

StateExportResult StateExporter::Export() {
  std::string last_message = "状态导出事务未执行";
  for (std::uint32_t attempt = 1;
       attempt <= options_.max_attempts; ++attempt) {
    AttemptResult result = ExportAttempt();
    if (!result.retryable) {
      return {
          .status = result.status,
          .attempts = attempt,
          .accounts = std::move(result.accounts),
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
      .status = StateExportStatus::kRetryExhausted,
      .attempts = options_.max_attempts,
      .accounts = {},
      .message = std::move(last_message),
  };
}

StateExporter::AttemptResult StateExporter::ExportAttempt() {
  LedgerOpenResult opened = transaction_factory_.Begin();
  if (opened.status == LedgerOpenStatus::kRetryable) {
    return {
        .status = StateExportStatus::kStorageError,
        .retryable = true,
        .accounts = {},
        .message = "开启状态导出事务暂时失败: " + opened.message,
    };
  }
  if (opened.status != LedgerOpenStatus::kOpened ||
      opened.transaction == nullptr) {
    return {
        .status = StateExportStatus::kStorageError,
        .accounts = {},
        .message = "无法开启状态导出事务: " + opened.message,
    };
  }

  // 两类前缀共用同一事务快照，避免账户与订单跨时点撕裂。
  LedgerScanResult account_scan =
      opened.transaction->ScanPrefix(kAccountPrefix);
  if (account_scan.status != LedgerScanStatus::kOk) {
    return ScanFailure(account_scan);
  }
  LedgerScanResult order_scan =
      opened.transaction->ScanPrefix(kOrderPrefix);
  if (order_scan.status != LedgerScanStatus::kOk) {
    return ScanFailure(order_scan);
  }

  std::map<trading::AccountId, AccountBalanceRecord> balances;
  std::map<trading::AccountId,
           std::map<trading::SymbolId, PositionRecord>>
      positions;
  for (const LedgerStoredEntry& entry : account_scan.entries) {
    trading::AccountId account_id = 0;
    if (ParseBalanceKey(entry.key, account_id)) {
      AccountBalanceRecord record;
      if (!DecodeAccountBalance(entry.value, record)) {
        return {
            .status = StateExportStatus::kCorruptLedger,
            .accounts = {},
            .message = "账户余额记录损坏: " + entry.key,
        };
      }
      if (!balances.emplace(account_id, record).second) {
        return {
            .status = StateExportStatus::kCorruptLedger,
            .accounts = {},
            .message = "账户余额键重复: " + entry.key,
        };
      }
      continue;
    }

    trading::SymbolId symbol_id = 0;
    if (ParsePositionKey(entry.key, account_id, symbol_id)) {
      PositionRecord record;
      if (!DecodePosition(entry.value, record)) {
        return {
            .status = StateExportStatus::kCorruptLedger,
            .accounts = {},
            .message = "持仓记录损坏: " + entry.key,
        };
      }
      if (!positions[account_id]
               .emplace(symbol_id, record)
               .second) {
        return {
            .status = StateExportStatus::kCorruptLedger,
            .accounts = {},
            .message = "持仓键重复: " + entry.key,
        };
      }
      continue;
    }

    return {
        .status = StateExportStatus::kCorruptLedger,
        .accounts = {},
        .message = "未知账户键: " + entry.key,
    };
  }

  std::map<trading::AccountId, std::vector<OrderRecord>> orders;
  std::set<trading::OrderId> order_ids;
  for (const LedgerStoredEntry& entry : order_scan.entries) {
    trading::OrderId key_order_id = 0;
    if (!ParseOrderKey(entry.key, key_order_id)) {
      return {
          .status = StateExportStatus::kCorruptLedger,
          .accounts = {},
          .message = "订单键非法: " + entry.key,
      };
    }
    OrderRecord order;
    if (!DecodeOrder(entry.value, order)) {
      return {
          .status = StateExportStatus::kCorruptLedger,
          .accounts = {},
          .message = "订单记录损坏: " + entry.key,
      };
    }
    if (order.order_id != key_order_id ||
        !order_ids.insert(order.order_id).second) {
      return {
          .status = StateExportStatus::kCorruptLedger,
          .accounts = {},
          .message = "订单键与记录不一致: " + entry.key,
      };
    }
    if (order.status == OrderLedgerStatus::kWorking) {
      orders[order.account_id].push_back(std::move(order));
    }
  }

  return BuildAccounts(
      std::move(balances), std::move(positions), std::move(orders));
}

}  // namespace oms
