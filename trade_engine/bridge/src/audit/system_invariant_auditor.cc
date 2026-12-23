#include "tradebridge/audit/system_invariant_auditor.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "omsledger/clearing/ledger_records.h"

namespace tradebridge {
namespace {

__extension__ typedef __int128 WideInt;

bool ParseUnsigned(std::string_view text, std::uint64_t* value) {
  if (value == nullptr || text.empty()) {
    return false;
  }
  std::uint64_t parsed = 0;
  const auto result = std::from_chars(
      text.data(), text.data() + text.size(), parsed);
  if (result.ec != std::errc{} ||
      result.ptr != text.data() + text.size()) {
    return false;
  }
  *value = parsed;
  return true;
}

bool ParseAccountBalanceKey(std::string_view key,
                            trading::AccountId* account_id) {
  constexpr std::string_view kPrefix = "oms/acct/";
  constexpr std::string_view kSuffix = "/bal";
  if (!key.starts_with(kPrefix) || !key.ends_with(kSuffix)) {
    return false;
  }
  key.remove_prefix(kPrefix.size());
  key.remove_suffix(kSuffix.size());
  std::uint64_t parsed = 0;
  if (!ParseUnsigned(key, &parsed) || parsed == 0) {
    return false;
  }
  *account_id = parsed;
  return true;
}

bool ParsePositionKey(std::string_view key,
                      trading::AccountId* account_id,
                      trading::SymbolId* symbol_id) {
  constexpr std::string_view kPrefix = "oms/acct/";
  constexpr std::string_view kSeparator = "/pos/";
  if (!key.starts_with(kPrefix)) {
    return false;
  }
  key.remove_prefix(kPrefix.size());
  const std::size_t separator = key.find(kSeparator);
  if (separator == std::string_view::npos) {
    return false;
  }
  std::uint64_t account = 0;
  std::uint64_t symbol = 0;
  if (!ParseUnsigned(key.substr(0, separator), &account) ||
      !ParseUnsigned(key.substr(separator + kSeparator.size()), &symbol) ||
      account == 0 || symbol == 0 ||
      symbol > std::numeric_limits<trading::SymbolId>::max()) {
    return false;
  }
  *account_id = account;
  *symbol_id = static_cast<trading::SymbolId>(symbol);
  return true;
}

std::map<trading::AccountId, const AuditAccountSnapshot*> IndexAccounts(
    const std::vector<AuditAccountSnapshot>& accounts) {
  std::map<trading::AccountId, const AuditAccountSnapshot*> indexed;
  for (const AuditAccountSnapshot& account : accounts) {
    indexed.emplace(account.account_id, &account);
  }
  return indexed;
}

bool SameAccountIds(
    const std::vector<AuditAccountSnapshot>& left,
    const std::vector<AuditAccountSnapshot>& right) {
  if (left.size() != right.size()) {
    return false;
  }
  const auto left_index = IndexAccounts(left);
  const auto right_index = IndexAccounts(right);
  if (left_index.size() != left.size() ||
      right_index.size() != right.size()) {
    return false;
  }
  for (const auto& [account_id, account] : left_index) {
    static_cast<void>(account);
    if (!right_index.contains(account_id)) {
      return false;
    }
  }
  return true;
}

bool AddQty(trading::Qty value, trading::Qty* total) {
  if (*total > std::numeric_limits<trading::Qty>::max() - value) {
    return false;
  }
  *total += value;
  return true;
}

std::string AccountMismatch(trading::AccountId account_id,
                            std::string_view detail) {
  return "account=" + std::to_string(account_id) + ", " +
         std::string(detail);
}

std::string WideIntToString(WideInt value) {
  if (value == 0) {
    return "0";
  }
  const bool negative = value < 0;
  if (negative) {
    value = -value;
  }
  std::string digits;
  while (value > 0) {
    digits.push_back(
        static_cast<char>('0' + static_cast<int>(value % 10)));
    value /= 10;
  }
  if (negative) {
    digits.push_back('-');
  }
  std::reverse(digits.begin(), digits.end());
  return digits;
}

bool CompareAccounts(const std::vector<AuditAccountSnapshot>& expected,
                     const std::vector<AuditAccountSnapshot>& actual,
                     std::string* detail) {
  const auto expected_index = IndexAccounts(expected);
  const auto actual_index = IndexAccounts(actual);
  if (expected_index.size() != expected.size() ||
      actual_index.size() != actual.size()) {
    *detail = "账户快照存在重复 account_id";
    return false;
  }
  if (expected_index.size() != actual_index.size()) {
    *detail = "账户数量不一致";
    return false;
  }
  for (const auto& [account_id, expected_account] : expected_index) {
    const auto actual_account = actual_index.find(account_id);
    if (actual_account == actual_index.end()) {
      *detail = AccountMismatch(account_id, "缺失");
      return false;
    }
    if (expected_account->available_cash !=
            actual_account->second->available_cash ||
        expected_account->frozen_cash !=
            actual_account->second->frozen_cash) {
      *detail = AccountMismatch(account_id, "资金不一致");
      return false;
    }
    if (expected_account->positions.size() !=
        actual_account->second->positions.size()) {
      *detail = AccountMismatch(account_id, "持仓标的数量不一致");
      return false;
    }
    for (const auto& [symbol_id, expected_position] :
         expected_account->positions) {
      const auto actual_position =
          actual_account->second->positions.find(symbol_id);
      if (actual_position == actual_account->second->positions.end() ||
          expected_position.available_qty !=
              actual_position->second.available_qty ||
          expected_position.frozen_qty !=
              actual_position->second.frozen_qty) {
        *detail = AccountMismatch(
            account_id,
            "symbol=" + std::to_string(symbol_id) + " 持仓不一致");
        return false;
      }
    }
  }
  return true;
}

bool CompareCashAccounts(
    const std::vector<AuditAccountSnapshot>& expected,
    const std::vector<AuditAccountSnapshot>& actual,
    std::string* detail) {
  const auto expected_index = IndexAccounts(expected);
  const auto actual_index = IndexAccounts(actual);
  if (expected_index.size() != expected.size() ||
      actual_index.size() != actual.size()) {
    *detail = "账户快照存在重复 account_id";
    return false;
  }
  if (expected_index.size() != actual_index.size()) {
    *detail = "账户数量不一致";
    return false;
  }
  for (const auto& [account_id, expected_account] : expected_index) {
    const auto actual_account = actual_index.find(account_id);
    if (actual_account == actual_index.end() ||
        expected_account->available_cash !=
            actual_account->second->available_cash ||
        expected_account->frozen_cash !=
            actual_account->second->frozen_cash) {
      *detail = AccountMismatch(account_id, "资金不一致");
      return false;
    }
  }
  return true;
}

bool TotalPositions(
    const std::vector<AuditAccountSnapshot>& accounts,
    std::map<trading::SymbolId, trading::Qty>* totals) {
  for (const AuditAccountSnapshot& account : accounts) {
    for (const auto& [symbol_id, position] : account.positions) {
      const WideInt total =
          static_cast<WideInt>(position.available_qty) +
          position.frozen_qty;
      if (total < 0 ||
          total > std::numeric_limits<trading::Qty>::max() ||
          !AddQty(static_cast<trading::Qty>(total),
                  &(*totals)[symbol_id])) {
        return false;
      }
    }
  }
  return true;
}

bool CompareL2Snapshot(const feedhub::L2Snapshot& expected,
                       const feedhub::L2Snapshot& actual,
                       trading::SymbolId symbol_id,
                       std::string* detail) {
  if (expected.bid_count != actual.bid_count ||
      expected.ask_count != actual.ask_count) {
    *detail = "symbol=" + std::to_string(symbol_id) + " 档位数量不一致";
    return false;
  }
  for (std::size_t index = 0; index < expected.bid_count; ++index) {
    if (expected.bids[index].price != actual.bids[index].price ||
        expected.bids[index].total_qty !=
            actual.bids[index].total_qty ||
        expected.bids[index].order_count !=
            actual.bids[index].order_count) {
      *detail = "symbol=" + std::to_string(symbol_id) +
                " 买盘不一致";
      return false;
    }
  }
  for (std::size_t index = 0; index < expected.ask_count; ++index) {
    if (expected.asks[index].price != actual.asks[index].price ||
        expected.asks[index].total_qty !=
            actual.asks[index].total_qty ||
        expected.asks[index].order_count !=
            actual.asks[index].order_count) {
      *detail = "symbol=" + std::to_string(symbol_id) +
                " 卖盘不一致";
      return false;
    }
  }
  return true;
}

bool CompareTradeQty(
    const std::map<trading::SymbolId, trading::Qty>& expected,
    const std::map<trading::SymbolId, trading::Qty>& actual,
    std::string_view expected_name, std::string_view actual_name,
    std::string* detail) {
  std::set<trading::SymbolId> symbols;
  for (const auto& [symbol_id, qty] : expected) {
    static_cast<void>(qty);
    symbols.insert(symbol_id);
  }
  for (const auto& [symbol_id, qty] : actual) {
    static_cast<void>(qty);
    symbols.insert(symbol_id);
  }
  for (const trading::SymbolId symbol_id : symbols) {
    const auto expected_qty = expected.find(symbol_id);
    const auto actual_qty = actual.find(symbol_id);
    const trading::Qty expected_value =
        expected_qty == expected.end() ? 0 : expected_qty->second;
    const trading::Qty actual_value =
        actual_qty == actual.end() ? 0 : actual_qty->second;
    if (expected_value != actual_value) {
      *detail = std::string(expected_name) + "=" +
                std::to_string(expected_value) + " 与 " +
                std::string(actual_name) + "=" +
                std::to_string(actual_value) +
                " 不一致, symbol=" + std::to_string(symbol_id);
      return false;
    }
  }
  return true;
}

}  // namespace

std::optional<OmsLedgerAuditSnapshot>
SystemInvariantAuditor::CaptureLedger(
    oms::LedgerTransactionFactory& transaction_factory,
    std::string* error) {
  const auto fail = [error](std::string message)
      -> std::optional<OmsLedgerAuditSnapshot> {
    if (error != nullptr) {
      *error = std::move(message);
    }
    return std::nullopt;
  };
  oms::LedgerOpenResult opened = transaction_factory.Begin();
  if (opened.status != oms::LedgerOpenStatus::kOpened ||
      opened.transaction == nullptr) {
    return fail("无法开启 OMS 审计事务");
  }

  const oms::LedgerScanResult account_scan =
      opened.transaction->ScanPrefix("oms/acct/");
  if (account_scan.status != oms::LedgerScanStatus::kOk) {
    return fail("扫描 OMS 账户失败: " + account_scan.message);
  }
  const oms::LedgerScanResult trade_scan =
      opened.transaction->ScanPrefix("oms/trd/");
  if (trade_scan.status != oms::LedgerScanStatus::kOk) {
    return fail("扫描 OMS 成交失败: " + trade_scan.message);
  }

  std::map<trading::AccountId, AuditAccountSnapshot> accounts;
  std::set<trading::AccountId> balance_accounts;
  for (const oms::LedgerStoredEntry& entry : account_scan.entries) {
    trading::AccountId account_id = 0;
    if (ParseAccountBalanceKey(entry.key, &account_id)) {
      oms::AccountBalanceRecord balance;
      if (!oms::DecodeAccountBalance(entry.value, balance) ||
          !accounts
               .emplace(account_id,
                        AuditAccountSnapshot{
                            .account_id = account_id,
                            .available_cash = balance.available_cash,
                            .frozen_cash = balance.frozen_cash,
                            .positions = {},
                        })
               .second) {
        return fail("OMS 账户记录损坏或重复: " + entry.key);
      }
      balance_accounts.insert(account_id);
      continue;
    }

    trading::SymbolId symbol_id = 0;
    if (ParsePositionKey(entry.key, &account_id, &symbol_id)) {
      oms::PositionRecord position;
      if (!oms::DecodePosition(entry.value, position)) {
        return fail("OMS 持仓记录损坏: " + entry.key);
      }
      AuditAccountSnapshot& account = accounts[account_id];
      account.account_id = account_id;
      if (!account.positions
               .emplace(symbol_id,
                        AuditPositionSnapshot{
                            .available_qty =
                                position.available_qty,
                            .frozen_qty = position.frozen_qty,
                        })
               .second) {
        return fail("OMS 持仓记录重复: " + entry.key);
      }
    }
  }

  OmsLedgerAuditSnapshot snapshot;
  WideInt total_fees = 0;
  for (const oms::LedgerStoredEntry& entry : trade_scan.entries) {
    oms::TradeRecord trade;
    if (!oms::DecodeTrade(entry.value, trade)) {
      return fail("OMS 成交记录损坏: " + entry.key);
    }
    if (!AddQty(trade.exec_qty,
                &snapshot.trade_qty[trade.symbol_id])) {
      return fail("OMS 成交数量汇总溢出");
    }
    total_fees += static_cast<WideInt>(trade.maker_fee) + trade.taker_fee;
  }
  if (total_fees < std::numeric_limits<std::int64_t>::min() ||
      total_fees > std::numeric_limits<std::int64_t>::max()) {
    return fail("OMS 手续费汇总溢出");
  }
  snapshot.total_fees = static_cast<std::int64_t>(total_fees);
  for (const auto& [account_id, account] : accounts) {
    if (!balance_accounts.contains(account_id)) {
      return fail("OMS 持仓缺少账户余额: " +
                  std::to_string(account_id));
    }
    if (account.available_cash < 0 || account.frozen_cash < 0) {
      return fail("OMS 账户资金为负: " +
                  std::to_string(account_id));
    }
    snapshot.accounts.push_back(account);
  }
  if (error != nullptr) {
    error->clear();
  }
  return snapshot;
}

SystemAuditReport SystemInvariantAuditor::Audit(
    const SystemAuditInput& input) {
  SystemAuditReport report;

  WideInt initial_cash = 0;
  WideInt risk_cash = 0;
  WideInt ledger_cash = 0;
  for (const AuditAccountSnapshot& account : input.initial_accounts) {
    initial_cash += account.available_cash;
    initial_cash += account.frozen_cash;
  }
  for (const AuditAccountSnapshot& account : input.runtime.risk_accounts) {
    risk_cash += account.available_cash;
    risk_cash += account.frozen_cash;
  }
  for (const AuditAccountSnapshot& account : input.ledger.accounts) {
    ledger_cash += account.available_cash;
    ledger_cash += account.frozen_cash;
  }
  const bool risk_cash_matches =
      risk_cash + input.ledger.total_fees == initial_cash;
  const bool ledger_cash_matches =
      ledger_cash + input.ledger.total_fees == initial_cash;
  std::string account_mismatch;
  const bool cash_matches_ledger =
      CompareCashAccounts(input.runtime.risk_accounts,
                          input.ledger.accounts, &account_mismatch);
  report.cash_conservation.passed =
      risk_cash_matches && ledger_cash_matches &&
      cash_matches_ledger &&
      SameAccountIds(input.initial_accounts,
                     input.runtime.risk_accounts) &&
      SameAccountIds(input.runtime.risk_accounts,
                     input.ledger.accounts);
  if (!report.cash_conservation.passed) {
    report.cash_conservation.detail =
        "initial=" + WideIntToString(initial_cash) +
        ", risk=" + WideIntToString(risk_cash) +
        ", ledger=" + WideIntToString(ledger_cash) +
        ", fees=" + std::to_string(input.ledger.total_fees);
    if (!cash_matches_ledger) {
      report.cash_conservation.detail += ", " + account_mismatch;
    }
  }

  std::map<trading::SymbolId, trading::Qty> initial_positions;
  std::map<trading::SymbolId, trading::Qty> risk_positions;
  std::map<trading::SymbolId, trading::Qty> ledger_positions;
  const bool positions_valid =
      TotalPositions(input.initial_accounts, &initial_positions) &&
      TotalPositions(input.runtime.risk_accounts, &risk_positions) &&
      TotalPositions(input.ledger.accounts, &ledger_positions);
  std::string position_mismatch;
  const bool positions_match_ledger =
      CompareAccounts(input.runtime.risk_accounts,
                      input.ledger.accounts, &position_mismatch);
  const bool totals_match =
      CompareTradeQty(initial_positions, risk_positions,
                      "initial_position", "risk_position",
                      &position_mismatch) &&
      CompareTradeQty(initial_positions, ledger_positions,
                      "initial_position", "ledger_position",
                      &position_mismatch);
  report.position_conservation.passed =
      positions_valid && totals_match && positions_match_ledger &&
      SameAccountIds(input.initial_accounts,
                     input.runtime.risk_accounts) &&
      SameAccountIds(input.runtime.risk_accounts,
                     input.ledger.accounts);
  if (!report.position_conservation.passed) {
    report.position_conservation.detail =
        !positions_valid
            ? "持仓汇总溢出或包含负值"
            : (position_mismatch.empty() ? account_mismatch
                                         : position_mismatch);
  }

  std::set<trading::SymbolId> l2_symbols;
  for (const auto& [symbol_id, snapshot] : input.runtime.feedhub_l2) {
    static_cast<void>(snapshot);
    l2_symbols.insert(symbol_id);
  }
  for (const auto& [symbol_id, snapshot] : input.runtime.matchcore_l2) {
    static_cast<void>(snapshot);
    l2_symbols.insert(symbol_id);
  }
  report.l2_mirror.passed = true;
  for (const trading::SymbolId symbol_id : l2_symbols) {
    const auto feed = input.runtime.feedhub_l2.find(symbol_id);
    const auto match = input.runtime.matchcore_l2.find(symbol_id);
    if (feed == input.runtime.feedhub_l2.end() ||
        match == input.runtime.matchcore_l2.end()) {
      report.l2_mirror.passed = false;
      report.l2_mirror.detail =
          "symbol=" + std::to_string(symbol_id) + " 缺少盘口快照";
      break;
    }
    if (!CompareL2Snapshot(match->second, feed->second, symbol_id,
                           &report.l2_mirror.detail)) {
      report.l2_mirror.passed = false;
      break;
    }
  }

  std::string volume_mismatch;
  const bool oms_feed = CompareTradeQty(
      input.ledger.trade_qty, input.runtime.feedhub_trade_qty,
      "oms", "feedhub", &volume_mismatch);
  const bool oms_match = CompareTradeQty(
      input.ledger.trade_qty, input.runtime.matchcore_trade_qty,
      "oms", "matchcore", &volume_mismatch);
  report.trade_volume.passed = oms_feed && oms_match;
  report.trade_volume.detail = volume_mismatch;
  return report;
}

}  // namespace tradebridge
