#include "omsledger/clearing/eod_reconciler.h"

#include <array>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <format>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace oms {
namespace {

__extension__ typedef __int128 WideInt;

constexpr std::uint32_t kFeeDenominator = 1'000'000;
constexpr std::string_view kAccountPrefix = "oms/acct/";
constexpr std::string_view kOrderPrefix = "oms/ord/";
constexpr std::string_view kEodPrefix = "oms/eod/";
constexpr std::string_view kReportFormat = "oms-eod-v1";

struct Baseline {
  bool exists{false};
  std::set<trading::TradeId> trade_ids;
  std::map<trading::AccountId, std::int64_t> cash;
};

struct AttemptResult {
  EodStatus status{EodStatus::kStorageError};
  bool retryable{false};
  EodReport report;
  std::string archived_report;
  std::string message;
};

bool ParseUnsigned(std::string_view value, std::uint64_t& parsed) {
  if (value.empty()) {
    return false;
  }
  parsed = 0;
  const auto [end, error] =
      std::from_chars(value.data(), value.data() + value.size(), parsed);
  return error == std::errc{} && end == value.data() + value.size();
}

bool ParseSigned(std::string_view value, std::int64_t& parsed) {
  if (value.empty()) {
    return false;
  }
  parsed = 0;
  const auto [end, error] =
      std::from_chars(value.data(), value.data() + value.size(), parsed);
  return error == std::errc{} && end == value.data() + value.size();
}

bool ParseDate(std::string_view date) {
  if (date.size() != 8) {
    return false;
  }
  std::uint64_t year = 0;
  std::uint64_t month = 0;
  std::uint64_t day = 0;
  if (!ParseUnsigned(date.substr(0, 4), year) ||
      !ParseUnsigned(date.substr(4, 2), month) ||
      !ParseUnsigned(date.substr(6, 2), day) ||
      month < 1 || month > 12 || day < 1 || day > 31) {
    return false;
  }
  const std::chrono::year_month_day parsed{
      std::chrono::year{static_cast<int>(year)},
      std::chrono::month{static_cast<unsigned>(month)},
      std::chrono::day{static_cast<unsigned>(day)},
  };
  return parsed.ok();
}

std::string TradePrefix(const std::string& date) {
  return "oms/trd/" + date + "/";
}

bool ParseAccountBalanceKey(std::string_view key,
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
  const std::string_view encoded_symbol = key.substr(separator + 5);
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

bool AddSigned(std::int64_t value, std::int64_t& total) {
  const WideInt sum =
      static_cast<WideInt>(total) + static_cast<WideInt>(value);
  if (sum < std::numeric_limits<std::int64_t>::min() ||
      sum > std::numeric_limits<std::int64_t>::max()) {
    return false;
  }
  total = static_cast<std::int64_t>(sum);
  return true;
}

bool AddNonNegative(std::int64_t value, std::int64_t& total) {
  if (value < 0 ||
      total > std::numeric_limits<std::int64_t>::max() - value) {
    return false;
  }
  total += value;
  return true;
}

bool CalculateNotional(trading::Price price, trading::Qty qty,
                       std::int64_t& notional) {
  const WideInt value =
      static_cast<WideInt>(price) * static_cast<WideInt>(qty);
  if (price <= 0 || qty <= 0 || value < 0 ||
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
  if (!CalculateNotional(price, qty, notional) ||
      fee_rate_ppm > kFeeDenominator) {
    return false;
  }
  const WideInt value =
      (static_cast<WideInt>(notional) * fee_rate_ppm +
       kFeeDenominator - 1) /
      kFeeDenominator;
  if (value < 0 ||
      value > std::numeric_limits<std::int64_t>::max()) {
    return false;
  }
  fee = static_cast<std::int64_t>(value);
  return true;
}

bool CalculateFrozenCash(const OrderRecord& order,
                         std::int64_t& frozen_cash) {
  if (order.side != trading::Side::kBuy ||
      order.orig_freeze_price <= 0 || order.leaves_qty <= 0) {
    return false;
  }
  std::int64_t notional = 0;
  std::int64_t fee = 0;
  if (!CalculateNotional(order.orig_freeze_price, order.leaves_qty,
                         notional) ||
      !CalculateFee(order.orig_freeze_price, order.leaves_qty,
                    order.fee_terms.ConservativeFeeRatePpm(), fee)) {
    return false;
  }
  const WideInt total =
      static_cast<WideInt>(notional) + static_cast<WideInt>(fee);
  if (total > std::numeric_limits<std::int64_t>::max()) {
    return false;
  }
  frozen_cash = static_cast<std::int64_t>(total);
  return true;
}

std::vector<std::string_view> Split(std::string_view value,
                                    char separator) {
  std::vector<std::string_view> parts;
  std::size_t begin = 0;
  while (true) {
    const std::size_t end = value.find(separator, begin);
    if (end == std::string_view::npos) {
      parts.push_back(value.substr(begin));
      return parts;
    }
    parts.push_back(value.substr(begin, end - begin));
    begin = end + 1;
  }
}

bool ParseStatus(std::string_view value, EodStatus& status) {
  if (value == "reconciled") {
    status = EodStatus::kReconciled;
    return true;
  }
  if (value == "mismatch") {
    status = EodStatus::kMismatch;
    return true;
  }
  return false;
}

bool ParseArchivedBaseline(std::string_view report,
                           std::string_view expected_date,
                           Baseline& baseline) {
  bool has_format = false;
  bool has_date = false;
  bool has_status = false;
  bool has_trade_count = false;
  bool has_buyer_outflow = false;
  bool has_seller_inflow = false;
  bool has_maker_fee = false;
  bool has_taker_fee = false;
  bool has_account_count = false;
  bool has_total_available = false;
  bool has_total_frozen = false;
  bool has_total_cash = false;
  Baseline parsed;
  parsed.exists = true;

  std::size_t begin = 0;
  while (begin < report.size()) {
    const std::size_t end = report.find('\n', begin);
    const std::string_view line =
        report.substr(begin, end == std::string_view::npos
                                ? report.size() - begin
                                : end - begin);
    begin = end == std::string_view::npos ? report.size() : end + 1;
    if (line.empty()) {
      continue;
    }
    const std::size_t separator = line.find('=');
    if (separator == std::string_view::npos) {
      return false;
    }
    const std::string_view key = line.substr(0, separator);
    const std::string_view value = line.substr(separator + 1);

    auto parse_u64 = [&](bool& seen) {
      if (seen) {
        return false;
      }
      std::uint64_t parsed_value = 0;
      if (!ParseUnsigned(value, parsed_value)) {
        return false;
      }
      seen = true;
      return true;
    };
    auto parse_i64 = [&](bool& seen) {
      if (seen) {
        return false;
      }
      std::int64_t parsed_value = 0;
      if (!ParseSigned(value, parsed_value)) {
        return false;
      }
      seen = true;
      return true;
    };

    if (key == "format") {
      if (has_format || value != kReportFormat) {
        return false;
      }
      has_format = true;
    } else if (key == "date") {
      if (has_date || value != expected_date) {
        return false;
      }
      has_date = true;
    } else if (key == "status") {
      EodStatus status = EodStatus::kStorageError;
      if (has_status || !ParseStatus(value, status)) {
        return false;
      }
      has_status = true;
    } else if (key == "trade_count") {
      if (!parse_u64(has_trade_count)) {
        return false;
      }
    } else if (key == "buyer_outflow") {
      if (!parse_i64(has_buyer_outflow)) {
        return false;
      }
    } else if (key == "seller_inflow") {
      if (!parse_i64(has_seller_inflow)) {
        return false;
      }
    } else if (key == "maker_fee") {
      if (!parse_i64(has_maker_fee)) {
        return false;
      }
    } else if (key == "taker_fee") {
      if (!parse_i64(has_taker_fee)) {
        return false;
      }
    } else if (key == "account_count") {
      if (!parse_u64(has_account_count)) {
        return false;
      }
    } else if (key == "total_available_cash") {
      if (!parse_i64(has_total_available)) {
        return false;
      }
    } else if (key == "total_frozen_cash") {
      if (!parse_i64(has_total_frozen)) {
        return false;
      }
    } else if (key == "total_cash") {
      if (!parse_i64(has_total_cash)) {
        return false;
      }
    } else if (key == "baseline_trade") {
      trading::TradeId trade_id = 0;
      if (!ParseUnsigned(value, trade_id) || trade_id == 0 ||
          !parsed.trade_ids.insert(trade_id).second) {
        return false;
      }
    } else if (key == "baseline_account") {
      const std::vector<std::string_view> parts = Split(value, ',');
      trading::AccountId account_id = 0;
      std::int64_t cash = 0;
      if (parts.size() != 2 ||
          !ParseUnsigned(parts[0], account_id) || account_id == 0 ||
          !ParseSigned(parts[1], cash) || cash < 0 ||
          !parsed.cash.emplace(account_id, cash).second) {
        return false;
      }
    } else if (key == "current_account") {
      const std::vector<std::string_view> parts = Split(value, ',');
      trading::AccountId account_id = 0;
      std::int64_t available = 0;
      std::int64_t frozen = 0;
      std::int64_t total = 0;
      if (parts.size() != 4 ||
          !ParseUnsigned(parts[0], account_id) || account_id == 0 ||
          !ParseSigned(parts[1], available) || available < 0 ||
          !ParseSigned(parts[2], frozen) || frozen < 0 ||
          !ParseSigned(parts[3], total) || total < 0 ||
          static_cast<WideInt>(available) + frozen != total) {
        return false;
      }
    } else if (key == "difference") {
      const std::vector<std::string_view> parts = Split(value, ',');
      trading::AccountId account_id = 0;
      std::array<std::int64_t, 4> values{};
      if (parts.size() != 5 ||
          !ParseUnsigned(parts[0], account_id) || account_id == 0) {
        return false;
      }
      for (std::size_t index = 0; index < values.size(); ++index) {
        if (!ParseSigned(parts[index + 1], values[index])) {
          return false;
        }
      }
    } else {
      return false;
    }
  }

  if (!has_format || !has_date || !has_status ||
      !has_trade_count || !has_buyer_outflow ||
      !has_seller_inflow || !has_maker_fee || !has_taker_fee ||
      !has_account_count || !has_total_available ||
      !has_total_frozen || !has_total_cash) {
    return false;
  }
  baseline = std::move(parsed);
  return true;
}

std::string SerializeReport(const EodReport& report,
                            EodStatus status) {
  std::string value;
  value += std::format("format={}\n", kReportFormat);
  value += std::format("date={}\n", report.date);
  value += std::format(
      "status={}\n",
      status == EodStatus::kReconciled ? "reconciled" : "mismatch");
  value += std::format("trade_count={}\n", report.trade_count);
  value += std::format("buyer_outflow={}\n", report.buyer_outflow);
  value += std::format("seller_inflow={}\n", report.seller_inflow);
  value += std::format("maker_fee={}\n", report.maker_fee);
  value += std::format("taker_fee={}\n", report.taker_fee);
  value += std::format("account_count={}\n", report.account_count);
  value += std::format("total_available_cash={}\n",
                       report.total_available_cash);
  value += std::format("total_frozen_cash={}\n",
                       report.total_frozen_cash);
  value += std::format("total_cash={}\n", report.total_cash);
  for (trading::TradeId trade_id : report.baseline_trade_ids) {
    value += std::format("baseline_trade={}\n", trade_id);
  }
  for (const auto& [account_id, cash] : report.baseline_cash) {
    value += std::format("baseline_account={},{}\n", account_id, cash);
  }
  for (const auto& [account_id, account] : report.accounts) {
    value += std::format(
        "current_account={},{},{},{}\n", account_id,
        account.available_cash, account.frozen_cash,
        account.total_cash);
  }
  for (const EodAccountDifference& difference : report.differences) {
    value += std::format(
        "difference={},{},{},{},{}\n", difference.account_id,
        difference.expected_cash, difference.actual_cash,
        difference.expected_frozen_cash,
        difference.actual_frozen_cash);
  }
  return value;
}

std::string JoinIssues(const std::vector<std::string>& issues) {
  std::string message;
  for (const std::string& issue : issues) {
    if (!message.empty()) {
      message += "; ";
    }
    message += issue;
  }
  return message;
}

AttemptResult ReadFailure(LedgerReadStatus status,
                          std::string message) {
  return {
      .status = EodStatus::kStorageError,
      .retryable = status == LedgerReadStatus::kRetryable,
      .message = std::move(message),
  };
}

AttemptResult ScanFailure(const LedgerScanResult& scan) {
  if (scan.status == LedgerScanStatus::kRetryable) {
    return {
        .status = EodStatus::kStorageError,
        .retryable = true,
        .message = scan.message,
    };
  }
  return {
      .status = scan.status == LedgerScanStatus::kCorruptLedger
                    ? EodStatus::kCorruptLedger
                    : EodStatus::kStorageError,
      .message = scan.message,
  };
}

AttemptResult ArchiveReport(LedgerTransactionFactory& factory,
                            const std::string& key,
                            std::string report) {
  LedgerOpenResult opened = factory.Begin();
  if (opened.status == LedgerOpenStatus::kRetryable) {
    return {
        .status = EodStatus::kStorageError,
        .retryable = true,
        .message = "开启日终报表事务暂时失败: " + opened.message,
    };
  }
  if (opened.status != LedgerOpenStatus::kOpened ||
      opened.transaction == nullptr) {
    return {
        .status = EodStatus::kStorageError,
        .message = "无法开启日终报表事务: " + opened.message,
    };
  }
  if (!opened.transaction->Put(key, std::move(report))) {
    return {
        .status = EodStatus::kStorageError,
        .message = "日终报表写缓冲失败",
    };
  }
  switch (opened.transaction->Commit()) {
    case LedgerTransaction::CommitStatus::kCommitted:
      return {
          .status = EodStatus::kReconciled,
          .message = {},
      };
    case LedgerTransaction::CommitStatus::kRetryable:
      return {
          .status = EodStatus::kStorageError,
          .retryable = true,
          .message = "日终报表提交冲突或暂不可用",
      };
    case LedgerTransaction::CommitStatus::kStorageError:
      return {
          .status = EodStatus::kStorageError,
          .message = "日终报表提交失败",
      };
  }
  return {
      .status = EodStatus::kStorageError,
      .message = "未知日终报表提交状态",
  };
}

AttemptResult AnalyzeOnce(LedgerTransactionFactory& factory,
                          const std::string& date) {
  LedgerOpenResult opened = factory.Begin();
  if (opened.status == LedgerOpenStatus::kRetryable) {
    return {
        .status = EodStatus::kStorageError,
        .retryable = true,
        .message = "开启日终对账事务暂时失败: " + opened.message,
    };
  }
  if (opened.status != LedgerOpenStatus::kOpened ||
      opened.transaction == nullptr) {
    return {
        .status = EodStatus::kStorageError,
        .message = "无法开启日终对账事务: " + opened.message,
    };
  }

  const std::string trade_prefix = TradePrefix(date);
  // 三个前缀和历史报表必须来自同一 MVCC 快照。
  LedgerScanResult trade_scan =
      opened.transaction->ScanPrefix(trade_prefix);
  if (trade_scan.status != LedgerScanStatus::kOk) {
    return ScanFailure(trade_scan);
  }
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

  const std::string report_key = EodReconciler::ReportKey(date);
  LedgerReadResult archived = opened.transaction->Get(report_key);
  if (archived.status == LedgerReadStatus::kRetryable ||
      archived.status == LedgerReadStatus::kStorageError) {
    return ReadFailure(
        archived.status,
        "读取历史日终报表失败: " + report_key +
            (archived.message.empty() ? "" : " (" + archived.message + ")"));
  }
  Baseline baseline;
  if (archived.status == LedgerReadStatus::kFound) {
    if (!ParseArchivedBaseline(archived.value, date, baseline)) {
      return {
          .status = EodStatus::kCorruptLedger,
          .message = "历史日终报表损坏: " + report_key,
      };
    }
  }

  std::map<trading::AccountId, EodAccountSnapshot> accounts;
  for (const LedgerStoredEntry& entry : account_scan.entries) {
    trading::AccountId account_id = 0;
    if (!ParseAccountBalanceKey(entry.key, account_id)) {
      trading::SymbolId symbol_id = 0;
      PositionRecord position;
      if (ParsePositionKey(entry.key, account_id, symbol_id)) {
        if (!DecodePosition(entry.value, position)) {
          return {
              .status = EodStatus::kCorruptLedger,
              .message = "持仓记录损坏: " + entry.key,
          };
        }
        continue;
      }
      return {
          .status = EodStatus::kCorruptLedger,
          .message = "账户 Key 非法: " + entry.key,
      };
    }
    AccountBalanceRecord balance;
    if (!DecodeAccountBalance(entry.value, balance)) {
      return {
          .status = EodStatus::kCorruptLedger,
          .message = "账户余额记录损坏: " + entry.key,
      };
    }
    std::int64_t total_cash = 0;
    if (!AddNonNegative(balance.available_cash, total_cash) ||
        !AddNonNegative(balance.frozen_cash, total_cash)) {
      return {
          .status = EodStatus::kCorruptLedger,
          .message = "账户现金合计溢出: " + entry.key,
      };
    }
    if (!accounts
             .emplace(account_id,
                      EodAccountSnapshot{
                          .available_cash = balance.available_cash,
                          .frozen_cash = balance.frozen_cash,
                          .total_cash = total_cash,
                      })
             .second) {
      return {
          .status = EodStatus::kCorruptLedger,
          .message = "账户余额 Key 重复: " + entry.key,
      };
    }
  }

  std::map<trading::AccountId, std::int64_t> expected_frozen;
  std::map<trading::OrderId, OrderRecord> orders;
  for (const LedgerStoredEntry& entry : order_scan.entries) {
    trading::OrderId key_order_id = 0;
    if (!ParseOrderKey(entry.key, key_order_id)) {
      return {
          .status = EodStatus::kCorruptLedger,
          .message = "订单 Key 非法: " + entry.key,
      };
    }
    OrderRecord order;
    if (!DecodeOrder(entry.value, order) ||
        order.order_id != key_order_id ||
        !orders.emplace(order.order_id, order).second) {
      return {
          .status = EodStatus::kCorruptLedger,
          .message = "订单记录损坏或 Key 不一致: " + entry.key,
      };
    }
    if (!accounts.contains(order.account_id)) {
      return {
          .status = EodStatus::kCorruptLedger,
          .message = "订单缺少账户余额: " + entry.key,
      };
    }
    if (order.status != OrderLedgerStatus::kWorking) {
      continue;
    }
    if (order.side == trading::Side::kSell) {
      if (order.leaves_qty <= 0) {
        return {
            .status = EodStatus::kCorruptLedger,
            .message = "Working 订单数量非法: " + entry.key,
        };
      }
      continue;
    }
    std::int64_t frozen_cash = 0;
    if (!CalculateFrozenCash(order, frozen_cash) ||
        !AddNonNegative(frozen_cash,
                        expected_frozen[order.account_id])) {
      return {
          .status = EodStatus::kCorruptLedger,
          .message = "买单冻结资金计算失败: " + entry.key,
      };
    }
  }

  std::map<trading::TradeId, TradeRecord> trades;
  std::int64_t buyer_outflow = 0;
  std::int64_t seller_inflow = 0;
  std::int64_t maker_fee_total = 0;
  std::int64_t taker_fee_total = 0;
  std::vector<std::string> issues;
  std::map<trading::AccountId, std::int64_t> expected_cash =
      baseline.exists ? baseline.cash
                      : std::map<trading::AccountId, std::int64_t>{};
  for (const LedgerStoredEntry& entry : trade_scan.entries) {
    TradeRecord trade;
    if (!DecodeTrade(entry.value, trade) ||
        TradeKey(trade.timestamp_ns, trade.trade_id) != entry.key ||
        !trades.emplace(trade.trade_id, trade).second) {
      return {
          .status = EodStatus::kCorruptLedger,
          .message = "成交记录损坏或 Key 不一致: " + entry.key,
      };
    }
    if (!accounts.contains(trade.buyer_account_id) ||
        !accounts.contains(trade.seller_account_id)) {
      return {
          .status = EodStatus::kCorruptLedger,
          .message = "成交缺少买卖账户余额: " + entry.key,
      };
    }

    const bool buyer_is_maker =
        trade.buyer_account_id == trade.maker_account_id &&
        trade.seller_account_id == trade.taker_account_id;
    const bool buyer_is_taker =
        trade.buyer_account_id == trade.taker_account_id &&
        trade.seller_account_id == trade.maker_account_id;
    if (buyer_is_maker == buyer_is_taker) {
      return {
          .status = EodStatus::kCorruptLedger,
          .message = "成交买卖账户角色不明确: " +
                     std::to_string(trade.trade_id),
      };
    }
    const auto maker_found = orders.find(trade.maker_order_id);
    const auto taker_found = orders.find(trade.taker_order_id);
    const trading::Side maker_side =
        buyer_is_maker ? trading::Side::kBuy : trading::Side::kSell;
    const trading::Side taker_side =
        buyer_is_maker ? trading::Side::kSell : trading::Side::kBuy;
    if (maker_found == orders.end() || taker_found == orders.end() ||
        maker_found->second.account_id != trade.maker_account_id ||
        taker_found->second.account_id != trade.taker_account_id ||
        maker_found->second.symbol_id != trade.symbol_id ||
        taker_found->second.symbol_id != trade.symbol_id ||
        maker_found->second.side != maker_side ||
        taker_found->second.side != taker_side) {
      return {
          .status = EodStatus::kCorruptLedger,
          .message = "成交订单记录不一致: " +
                     std::to_string(trade.trade_id),
      };
    }
    std::int64_t expected_maker_fee = 0;
    std::int64_t expected_taker_fee = 0;
    if (!CalculateFee(
            trade.exec_price, trade.exec_qty,
            maker_found->second.fee_terms.maker_fee_rate_ppm,
            expected_maker_fee) ||
        !CalculateFee(
            trade.exec_price, trade.exec_qty,
            taker_found->second.fee_terms.taker_fee_rate_ppm,
            expected_taker_fee)) {
      return {
          .status = EodStatus::kCorruptLedger,
          .message = "成交预期手续费计算失败: " +
                     std::to_string(trade.trade_id),
      };
    }
    if (trade.maker_fee != expected_maker_fee ||
        trade.taker_fee != expected_taker_fee) {
      issues.push_back(std::format(
          "成交手续费与订单费率不一致: trade_id={}, maker_fee={}, "
          "expected_maker_fee={}, taker_fee={}, expected_taker_fee={}",
          trade.trade_id, trade.maker_fee, expected_maker_fee,
          trade.taker_fee, expected_taker_fee));
    }
    const std::int64_t buyer_fee =
        buyer_is_maker ? trade.maker_fee : trade.taker_fee;
    const std::int64_t seller_fee =
        buyer_is_maker ? trade.taker_fee : trade.maker_fee;

    std::int64_t notional = 0;
    if (!CalculateNotional(trade.exec_price, trade.exec_qty,
                           notional) ||
        notional < seller_fee ||
        notional >
            std::numeric_limits<std::int64_t>::max() - buyer_fee ||
        !AddNonNegative(notional, buyer_outflow) ||
        !AddNonNegative(buyer_fee, buyer_outflow)) {
      return {
          .status = EodStatus::kCorruptLedger,
          .message = "买方资金流出计算失败: " +
                     std::to_string(trade.trade_id),
      };
    }
    const std::int64_t seller_proceeds = notional - seller_fee;
    if (!AddNonNegative(seller_proceeds, seller_inflow) ||
        !AddNonNegative(trade.maker_fee, maker_fee_total) ||
        !AddNonNegative(trade.taker_fee, taker_fee_total)) {
      return {
          .status = EodStatus::kCorruptLedger,
          .message = "卖方资金流入或手续费合计溢出: " +
                     std::to_string(trade.trade_id),
      };
    }

    // 基线内成交已经计入账户余额，只应用基线后新增成交。
    if (!baseline.exists ||
        !baseline.trade_ids.contains(trade.trade_id)) {
      const std::int64_t buyer_cost = notional + buyer_fee;
      if (!AddSigned(-buyer_cost,
                     expected_cash[trade.buyer_account_id]) ||
          !AddSigned(seller_proceeds,
                     expected_cash[trade.seller_account_id])) {
        return {
            .status = EodStatus::kCorruptLedger,
            .message = "账户成交后现金计算溢出: " +
                       std::to_string(trade.trade_id),
        };
      }
    }
  }

  if (baseline.exists) {
    for (trading::TradeId trade_id : baseline.trade_ids) {
      if (!trades.contains(trade_id)) {
        return {
            .status = EodStatus::kCorruptLedger,
            .message = "历史报表中的成交已从账本缺失: " +
                       std::to_string(trade_id),
        };
      }
    }
  } else {
    expected_cash.clear();
    for (const auto& [account_id, account] : accounts) {
      expected_cash.emplace(account_id, account.total_cash);
    }
  }

  std::int64_t seller_plus_fees = seller_inflow;
  if (!AddNonNegative(maker_fee_total, seller_plus_fees) ||
      !AddNonNegative(taker_fee_total, seller_plus_fees)) {
    return {
        .status = EodStatus::kCorruptLedger,
        .message = "卖方资金流入与手续费合计溢出",
    };
  }
  if (buyer_outflow != seller_plus_fees) {
    issues.push_back(std::format(
        "成交流量不守恒: buyer_outflow={}, seller_inflow_plus_fees={}",
        buyer_outflow, seller_plus_fees));
  }

  std::map<trading::AccountId, EodAccountDifference> differences;
  std::set<trading::AccountId> account_ids;
  for (const auto& [account_id, unused] : accounts) {
    static_cast<void>(unused);
    account_ids.insert(account_id);
  }
  for (const auto& [account_id, unused] : expected_cash) {
    static_cast<void>(unused);
    account_ids.insert(account_id);
  }
  for (trading::AccountId account_id : account_ids) {
    const auto account_found = accounts.find(account_id);
    const auto expected_found = expected_cash.find(account_id);
    const std::int64_t actual_cash =
        account_found == accounts.end() ? 0
                                       : account_found->second.total_cash;
    const std::int64_t expected_account_cash =
        expected_found == expected_cash.end() ? 0
                                              : expected_found->second;
    const std::int64_t actual_frozen =
        account_found == accounts.end()
            ? 0
            : account_found->second.frozen_cash;
    const auto frozen_found = expected_frozen.find(account_id);
    const std::int64_t expected_account_frozen =
        frozen_found == expected_frozen.end() ? 0
                                              : frozen_found->second;
    if (actual_cash != expected_account_cash ||
        actual_frozen != expected_account_frozen) {
      differences.emplace(
          account_id,
          EodAccountDifference{
              .account_id = account_id,
              .expected_cash = expected_account_cash,
              .actual_cash = actual_cash,
              .expected_frozen_cash = expected_account_frozen,
              .actual_frozen_cash = actual_frozen,
          });
      issues.push_back(std::format(
          "账户余额不一致: account_id={}, expected_cash={}, "
          "actual_cash={}, expected_frozen={}, actual_frozen={}",
          account_id, expected_account_cash, actual_cash,
          expected_account_frozen, actual_frozen));
    }
  }

  std::int64_t total_available = 0;
  std::int64_t total_frozen = 0;
  std::int64_t total_cash = 0;
  for (const auto& [account_id, account] : accounts) {
    static_cast<void>(account_id);
    if (!AddNonNegative(account.available_cash, total_available) ||
        !AddNonNegative(account.frozen_cash, total_frozen) ||
        !AddNonNegative(account.total_cash, total_cash)) {
      return {
          .status = EodStatus::kCorruptLedger,
          .message = "全账户现金合计溢出",
      };
    }
  }

  EodReport report{
      .date = date,
      .trade_count = trades.size(),
      .buyer_outflow = buyer_outflow,
      .seller_inflow = seller_inflow,
      .maker_fee = maker_fee_total,
      .taker_fee = taker_fee_total,
      .account_count = accounts.size(),
      .total_available_cash = total_available,
      .total_frozen_cash = total_frozen,
      .total_cash = total_cash,
      .baseline_trade_ids = {},
      .baseline_cash = {},
      .accounts = std::move(accounts),
      .differences = {},
  };
  report.differences.reserve(differences.size());
  for (auto& [account_id, difference] : differences) {
    static_cast<void>(account_id);
    report.differences.push_back(std::move(difference));
  }

  const bool mismatch = !issues.empty();
  // 告警时保留上一份干净基线，确保持续篡改在后续对账中仍会暴露。
  if (!mismatch || !baseline.exists) {
    report.baseline_cash.clear();
    for (const auto& [account_id, account] : report.accounts) {
      report.baseline_cash.emplace(account_id, account.total_cash);
    }
  } else {
    report.baseline_cash = std::move(baseline.cash);
  }
  if (!mismatch || !baseline.exists) {
    report.baseline_trade_ids.reserve(trades.size());
    for (const auto& [trade_id, unused] : trades) {
      static_cast<void>(unused);
      report.baseline_trade_ids.push_back(trade_id);
    }
  } else {
    report.baseline_trade_ids.assign(baseline.trade_ids.begin(),
                                     baseline.trade_ids.end());
  }

  const EodStatus status =
      mismatch ? EodStatus::kMismatch : EodStatus::kReconciled;
  AttemptResult result{
      .status = status,
      .retryable = false,
      .report = std::move(report),
      .archived_report = {},
      .message = mismatch ? JoinIssues(issues) : std::string{},
  };
  result.archived_report =
      SerializeReport(result.report, status);
  return result;
}

}  // namespace

struct EodReconciler::Impl {
  Impl(LedgerTransactionFactory& transaction_factory,
       EodReconcilerOptions reconciler_options)
      : factory(transaction_factory),
        options(std::move(reconciler_options)) {}

  LedgerTransactionFactory& factory;
  EodReconcilerOptions options;
  std::mutex reconcile_mutex;
  mutable std::mutex lifecycle_mutex;
  std::condition_variable_any schedule_cv;
  std::jthread worker;
};

EodReconciler::EodReconciler(
    LedgerTransactionFactory& transaction_factory,
    EodReconcilerOptions options)
    : impl_(std::make_unique<Impl>(
          transaction_factory, std::move(options))) {
  if (impl_->options.max_attempts == 0 ||
      impl_->options.schedule_interval <=
          std::chrono::milliseconds::zero()) {
    throw std::invalid_argument("日终对账配置非法");
  }
}

EodReconciler::~EodReconciler() {
  Stop();
}

EodResult EodReconciler::Reconcile(const std::string& date) {
  if (!ParseDate(date)) {
    return {
        .status = EodStatus::kInvalidDate,
        .message = "日终对账日期必须为有效的 YYYYMMDD: " + date,
    };
  }

  std::lock_guard reconcile_lock{impl_->reconcile_mutex};
  std::string last_message = "日终对账事务未执行";
  for (std::uint32_t attempt = 1;
       attempt <= impl_->options.max_attempts; ++attempt) {
    AttemptResult analyzed = AnalyzeOnce(impl_->factory, date);
    if (analyzed.retryable) {
      last_message = std::move(analyzed.message);
    } else if (analyzed.status == EodStatus::kStorageError ||
               analyzed.status == EodStatus::kCorruptLedger) {
      return {
          .status = analyzed.status,
          .attempts = attempt,
          .report = std::move(analyzed.report),
          .archived_report = {},
          .message = std::move(analyzed.message),
      };
    } else {
      AttemptResult archived = ArchiveReport(
          impl_->factory, ReportKey(date),
          analyzed.archived_report);
      if (!archived.retryable) {
        if (archived.status != EodStatus::kReconciled) {
          return {
              .status = archived.status,
              .attempts = attempt,
              .report = std::move(analyzed.report),
              .archived_report = std::move(analyzed.archived_report),
              .message = std::move(archived.message),
          };
        }
        return {
            .status = analyzed.status,
            .attempts = attempt,
            .report = std::move(analyzed.report),
            .archived_report = std::move(analyzed.archived_report),
            .message = std::move(analyzed.message),
        };
      }
      last_message = std::move(archived.message);
    }

    if (attempt < impl_->options.max_attempts &&
        impl_->options.retry_delay.count() > 0) {
      std::this_thread::sleep_for(impl_->options.retry_delay);
    }
  }
  return {
      .status = EodStatus::kRetryExhausted,
      .attempts = impl_->options.max_attempts,
      .message = std::move(last_message),
  };
}

void EodReconciler::Start() {
  std::lock_guard lifecycle_lock{impl_->lifecycle_mutex};
  if (impl_->worker.joinable()) {
    return;
  }
  impl_->worker = std::jthread([this](std::stop_token stop_token) {
    while (!stop_token.stop_requested()) {
      try {
        const std::string date =
            impl_->options.date_provider
                ? impl_->options.date_provider()
                : TodayUtc();
        static_cast<void>(Reconcile(date));
      } catch (...) {
        // 后台对账不能因单次异常终止后续调度。
      }

      std::unique_lock schedule_lock{impl_->lifecycle_mutex};
      // stop_token 会打断等待，Close 后无需额外轮询。
      impl_->schedule_cv.wait_for(
          schedule_lock, stop_token,
          impl_->options.schedule_interval,
          [] { return false; });
    }
  });
}

void EodReconciler::Stop() {
  std::jthread worker;
  {
    std::lock_guard lifecycle_lock{impl_->lifecycle_mutex};
    if (!impl_->worker.joinable()) {
      return;
    }
    impl_->worker.request_stop();
    worker = std::move(impl_->worker);
  }
  impl_->schedule_cv.notify_all();
  worker.join();
}

bool EodReconciler::IsRunning() const noexcept {
  std::lock_guard lifecycle_lock{impl_->lifecycle_mutex};
  return impl_->worker.joinable();
}

std::string EodReconciler::TodayUtc() {
  const auto today = std::chrono::floor<std::chrono::days>(
      std::chrono::system_clock::now());
  const std::chrono::year_month_day date{today};
  return std::format(
      "{:04}{:02}{:02}", static_cast<int>(date.year()),
      static_cast<unsigned>(date.month()),
      static_cast<unsigned>(date.day()));
}

std::string EodReconciler::ReportKey(const std::string& date) {
  return std::string(kEodPrefix) + date;
}

}  // namespace oms
