#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "omsledger/clearing/eod_reconciler.h"
#include "omsledger/clearing/ledger_records.h"
#include "omsledger/clearing/settlement_engine.h"
#include "omsledger/clearing/state_exporter.h"

namespace {

using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

constexpr std::size_t kTradeCount = 1'000;
constexpr std::size_t kWorkerCount = 8;
constexpr trading::OrderId kBuyOrderBase = 500'000;
constexpr trading::OrderId kSellOrderBase = 1'000'000;
constexpr trading::AccountId kBuyerAccountBase = 10'000;
constexpr trading::AccountId kSellerAccountBase = 100'000;
constexpr trading::SymbolId kSymbolId = 7;
constexpr trading::Price kFreezePrice = 10'000;
constexpr trading::Price kExecPrice = 9'900;
constexpr trading::Qty kTradeQty = 1;
constexpr std::int64_t kBuyerFrozenCash = 10'001;
constexpr std::int64_t kBuyerFee = 1;
constexpr std::int64_t kSellerFee = 1;
constexpr std::int64_t kExpectedBuyerAvailable =
    kBuyerFrozenCash - kExecPrice * kTradeQty - kBuyerFee;
constexpr std::int64_t kExpectedSellerAvailable =
    kExecPrice * kTradeQty - kSellerFee;
constexpr std::int64_t kExpectedTotalAvailable =
    (kExpectedBuyerAvailable + kExpectedSellerAvailable) *
    static_cast<std::int64_t>(kTradeCount);
constexpr std::uint64_t kTimestampBase =
    1'767'331'200'000'000'000ULL;
constexpr std::string_view kTradeDate = "20260102";

struct Options {
  std::string pd_endpoint;
  fs::path fault_ready;
  fs::path fault_done;
  std::chrono::seconds timeout{600};
};

void Log(std::string_view message) {
  std::cerr << "[settlement-integration] " << message << '\n';
}

Options ParseOptions(int argc, char** argv) {
  Options options;
  for (int index = 1; index < argc; ++index) {
    const std::string_view argument(argv[index]);
    const auto value_after = [&](std::string_view prefix) {
      return std::string(argument.substr(prefix.size()));
    };
    if (argument.starts_with("--pd-endpoint=")) {
      options.pd_endpoint = value_after("--pd-endpoint=");
    } else if (argument.starts_with("--fault-ready=")) {
      options.fault_ready = value_after("--fault-ready=");
    } else if (argument.starts_with("--fault-done=")) {
      options.fault_done = value_after("--fault-done=");
    } else if (argument.starts_with("--timeout-seconds=")) {
      options.timeout = std::chrono::seconds(
          std::stoul(value_after("--timeout-seconds=")));
    } else {
      throw std::invalid_argument(
          "未知参数: " + std::string(argument));
    }
  }
  if (options.pd_endpoint.empty() || options.fault_ready.empty() ||
      options.fault_done.empty() || options.timeout.count() <= 0) {
    throw std::invalid_argument("集成测试参数不完整");
  }
  return options;
}

trading::OrderId BuyOrderId(std::size_t index) {
  return kBuyOrderBase + index;
}

trading::OrderId SellOrderId(std::size_t index) {
  return kSellOrderBase + index;
}

trading::AccountId BuyerAccountId(std::size_t index) {
  return kBuyerAccountBase + index;
}

trading::AccountId SellerAccountId(std::size_t index) {
  return kSellerAccountBase + index;
}

trading::TradeEvent MakeTrade(std::size_t index) {
  return {
      .trade_id = index + 1,
      .symbol_id = kSymbolId,
      .aggressor_side = trading::Side::kBuy,
      .exec_price = kExecPrice,
      .exec_qty = kTradeQty,
      .maker_order_id = SellOrderId(index),
      .maker_account_id = SellerAccountId(index),
      .maker_leaves_qty = 0,
      .taker_order_id = BuyOrderId(index),
      .taker_account_id = BuyerAccountId(index),
      .taker_leaves_qty = 0,
      .timestamp_ns = kTimestampBase + index,
  };
}

oms::OrderRecord MakeBuyOrder(std::size_t index) {
  return {
      .order_id = BuyOrderId(index),
      .account_id = BuyerAccountId(index),
      .symbol_id = kSymbolId,
      .side = trading::Side::kBuy,
      .status = oms::OrderLedgerStatus::kWorking,
      .orig_freeze_price = kFreezePrice,
      .leaves_qty = kTradeQty,
      .cum_qty = 0,
      .cumulative_notional = 0,
      .avg_price = 0,
      .total_fee = 0,
      .fee_terms =
          {
              .maker_fee_rate_ppm = 30,
              .taker_fee_rate_ppm = 40,
          },
  };
}

oms::OrderRecord MakeSellOrder(std::size_t index) {
  return {
      .order_id = SellOrderId(index),
      .account_id = SellerAccountId(index),
      .symbol_id = kSymbolId,
      .side = trading::Side::kSell,
      .status = oms::OrderLedgerStatus::kWorking,
      .orig_freeze_price = 0,
      .leaves_qty = kTradeQty,
      .cum_qty = 0,
      .cumulative_notional = 0,
      .avg_price = 0,
      .total_fee = 0,
      .fee_terms =
          {
              .maker_fee_rate_ppm = 10,
              .taker_fee_rate_ppm = 20,
          },
  };
}

void WriteMarker(const fs::path& path) {
  std::ofstream marker(path, std::ios::binary | std::ios::trunc);
  if (!marker) {
    throw std::runtime_error("无法创建故障同步文件: " + path.string());
  }
}

bool WaitForMarker(const fs::path& path, Clock::time_point deadline) {
  while (Clock::now() < deadline) {
    if (fs::exists(path)) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return false;
}

void CommitEntries(
    oms::LedgerTransactionFactory& factory,
    const std::vector<std::pair<std::string, std::string>>& entries,
    Clock::time_point deadline) {
  std::size_t attempts = 0;
  while (Clock::now() < deadline) {
    ++attempts;
    oms::LedgerOpenResult opened = factory.Begin();
    if (opened.status == oms::LedgerOpenStatus::kRetryable) {
      if (attempts == 1 || attempts % 20 == 0) {
        Log("seed BEGIN retry: " + opened.message);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      continue;
    }
    if (opened.status != oms::LedgerOpenStatus::kOpened ||
        opened.transaction == nullptr) {
      throw std::runtime_error("无法开启初始化事务");
    }
    for (const auto& [key, value] : entries) {
      if (!opened.transaction->Put(key, value)) {
        throw std::runtime_error("初始化事务写缓冲失败");
      }
    }
    const oms::LedgerTransaction::CommitStatus status =
        opened.transaction->Commit();
    if (status == oms::LedgerTransaction::CommitStatus::kCommitted) {
      return;
    }
    if (status == oms::LedgerTransaction::CommitStatus::kStorageError) {
      throw std::runtime_error("初始化事务提交失败");
    }
    if (attempts == 1 || attempts % 20 == 0) {
      Log("seed COMMIT retry");
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  throw std::runtime_error("初始化事务重试超时");
}

void SeedLedger(oms::LedgerTransactionFactory& factory,
                Clock::time_point deadline) {
  std::vector<std::pair<std::string, std::string>> entries;
  for (std::size_t index = 0; index < kTradeCount; ++index) {
    const trading::AccountId buyer_account_id =
        BuyerAccountId(index);
    const trading::AccountId seller_account_id =
        SellerAccountId(index);
    entries.emplace_back(
        oms::BalanceKey(buyer_account_id),
        oms::EncodeAccountBalance({
            .available_cash = 0,
            .frozen_cash = kBuyerFrozenCash,
            .version = 0,
        }));
    entries.emplace_back(
        oms::BalanceKey(seller_account_id),
        oms::EncodeAccountBalance({
            .available_cash = 0,
            .frozen_cash = 0,
            .version = 0,
        }));
    entries.emplace_back(
        oms::PositionKey(seller_account_id, kSymbolId),
        oms::EncodePosition({
            .available_qty = 0,
            .frozen_qty = kTradeQty,
            .avg_cost = 8'000,
        }));
    entries.emplace_back(
        oms::OrderKey(BuyOrderId(index)),
        oms::EncodeOrder(MakeBuyOrder(index)));
    entries.emplace_back(
        oms::OrderKey(SellOrderId(index)),
        oms::EncodeOrder(MakeSellOrder(index)));
  }

  constexpr std::size_t kBatchSize = 400;
  for (std::size_t begin = 0; begin < entries.size();
       begin += kBatchSize) {
    const std::size_t end =
        std::min(begin + kBatchSize, entries.size());
    CommitEntries(
        factory,
        std::vector<std::pair<std::string, std::string>>(
            entries.begin() + static_cast<std::ptrdiff_t>(begin),
            entries.begin() + static_cast<std::ptrdiff_t>(end)),
        deadline);
    Log("seeded keys through " + std::to_string(end));
  }
}

oms::TradeSettlementRequest MakeRequest(std::size_t index) {
  return {
      .trade = MakeTrade(index),
      .maker_fee_terms = MakeSellOrder(index).fee_terms,
      .taker_fee_terms = MakeBuyOrder(index).fee_terms,
      .buyer_orig_freeze_price = kFreezePrice,
  };
}

class SettlementWorkload {
 public:
  SettlementWorkload(oms::SettlementEngine& engine,
                     std::size_t worker_count)
      : results_(kTradeCount) {
    workers_.reserve(worker_count);
    for (std::size_t worker = 0; worker < worker_count; ++worker) {
      workers_.emplace_back([this, &engine, worker, worker_count] {
        for (std::size_t index = worker; index < kTradeCount;
             index += worker_count) {
          results_[index] = engine.Settle(MakeRequest(index));
          completed_.fetch_add(1, std::memory_order_release);
        }
      });
    }
  }

  std::size_t completed() const noexcept {
    return completed_.load(std::memory_order_acquire);
  }

  void Join() {
    for (std::jthread& worker : workers_) {
      worker.join();
    }
  }

  const std::vector<oms::SettlementResult>& results() const noexcept {
    return results_;
  }

 private:
  std::vector<oms::SettlementResult> results_;
  std::vector<std::jthread> workers_;
  std::atomic<std::size_t> completed_{0};
};

std::unique_ptr<oms::LedgerTransaction> OpenReadTransaction(
    oms::LedgerTransactionFactory& factory,
    Clock::time_point deadline) {
  while (Clock::now() < deadline) {
    oms::LedgerOpenResult opened = factory.Begin();
    if (opened.status == oms::LedgerOpenStatus::kRetryable) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      continue;
    }
    if (opened.status != oms::LedgerOpenStatus::kOpened ||
        opened.transaction == nullptr) {
      throw std::runtime_error("无法开启校验事务");
    }
    return std::move(opened.transaction);
  }
  throw std::runtime_error("校验事务开启重试超时");
}

std::string ReadValue(oms::LedgerTransaction& transaction,
                      std::string_view key) {
  oms::LedgerReadResult result = transaction.Get(key);
  if (result.status != oms::LedgerReadStatus::kFound) {
    throw std::runtime_error(
        "账本 Key 不可读: " + std::string(key) + " " +
        result.message);
  }
  return std::move(result.value);
}

std::string DescribeSettlement(oms::LedgerTransaction& transaction,
                               std::size_t index) {
  std::string description;
  const auto append_order = [&](std::string_view label,
                                trading::OrderId order_id) {
    description += ", ";
    description += label;
    description += "=";
    oms::LedgerReadResult read =
        transaction.Get(oms::OrderKey(order_id));
    if (read.status != oms::LedgerReadStatus::kFound) {
      description += read.status == oms::LedgerReadStatus::kNotFound
                         ? "missing"
                         : "unreadable";
      return;
    }
    oms::OrderRecord order;
    if (!oms::DecodeOrder(read.value, order)) {
      description += "corrupt";
      return;
    }
    switch (order.status) {
      case oms::OrderLedgerStatus::kWorking:
        description += "Working";
        break;
      case oms::OrderLedgerStatus::kFilled:
        description += "Filled";
        break;
      case oms::OrderLedgerStatus::kCanceled:
        description += "Canceled";
        break;
      case oms::OrderLedgerStatus::kRejected:
        description += "Rejected";
        break;
    }
  };

  append_order("maker_order", SellOrderId(index));
  append_order("taker_order", BuyOrderId(index));
  description += ", trade_record=";

  oms::LedgerReadResult trade_read =
      transaction.Get(oms::TradeKey(MakeTrade(index)));
  if (trade_read.status != oms::LedgerReadStatus::kFound) {
    description +=
        trade_read.status == oms::LedgerReadStatus::kNotFound
            ? "missing"
            : "unreadable";
    return description;
  }
  oms::TradeRecord trade;
  if (!oms::DecodeTrade(trade_read.value, trade)) {
    description += "corrupt";
    return description;
  }
  description += "present(trade_id=" +
                 std::to_string(trade.trade_id) + ")";
  return description;
}

void VerifyFinalLedger(oms::LedgerTransactionFactory& factory,
                       Clock::time_point deadline) {
  std::unique_ptr<oms::LedgerTransaction> transaction =
      OpenReadTransaction(factory, deadline);
  std::int64_t total_available_cash = 0;
  std::int64_t total_frozen_cash = 0;

  for (std::size_t index = 0; index < kTradeCount; ++index) {
    oms::AccountBalanceRecord balance;
    if (!oms::DecodeAccountBalance(
            ReadValue(*transaction,
                      oms::BalanceKey(BuyerAccountId(index))),
            balance)) {
      throw std::runtime_error(
          "买方账户余额记录损坏: index=" + std::to_string(index) +
          ", account_id=" +
          std::to_string(BuyerAccountId(index)) +
          DescribeSettlement(*transaction, index));
    }
    total_available_cash += balance.available_cash;
    total_frozen_cash += balance.frozen_cash;
    if (balance.available_cash != kExpectedBuyerAvailable ||
        balance.frozen_cash != 0) {
      throw std::runtime_error(
          "买方账户余额不守恒: index=" + std::to_string(index) +
          ", account_id=" +
          std::to_string(BuyerAccountId(index)) +
          ", expected_available=" +
          std::to_string(kExpectedBuyerAvailable) +
          ", actual_available=" +
          std::to_string(balance.available_cash) +
          ", expected_frozen=0, actual_frozen=" +
          std::to_string(balance.frozen_cash) +
          DescribeSettlement(*transaction, index));
    }

    oms::PositionRecord position;
    if (!oms::DecodePosition(
            ReadValue(
                *transaction,
                oms::PositionKey(BuyerAccountId(index),
                                 kSymbolId)),
            position)) {
      throw std::runtime_error(
          "买方持仓记录损坏: index=" + std::to_string(index) +
          ", account_id=" +
          std::to_string(BuyerAccountId(index)) +
          DescribeSettlement(*transaction, index));
    }
    if (position.available_qty != kTradeQty ||
        position.frozen_qty != 0) {
      throw std::runtime_error(
          "买方持仓不正确: index=" + std::to_string(index) +
          ", account_id=" +
          std::to_string(BuyerAccountId(index)) +
          ", expected_available_qty=" +
          std::to_string(kTradeQty) +
          ", actual_available_qty=" +
          std::to_string(position.available_qty) +
          ", expected_frozen_qty=0, actual_frozen_qty=" +
          std::to_string(position.frozen_qty) +
          DescribeSettlement(*transaction, index));
    }

    oms::AccountBalanceRecord seller_balance;
    if (!oms::DecodeAccountBalance(
            ReadValue(*transaction,
                      oms::BalanceKey(SellerAccountId(index))),
            seller_balance)) {
      throw std::runtime_error(
          "卖方账户余额记录损坏: index=" + std::to_string(index) +
          ", account_id=" +
          std::to_string(SellerAccountId(index)) +
          DescribeSettlement(*transaction, index));
    }
    total_available_cash += seller_balance.available_cash;
    total_frozen_cash += seller_balance.frozen_cash;
    if (seller_balance.available_cash != kExpectedSellerAvailable ||
        seller_balance.frozen_cash != 0) {
      throw std::runtime_error(
          "卖方账户余额不守恒: index=" + std::to_string(index) +
          ", account_id=" +
          std::to_string(SellerAccountId(index)) +
          ", expected_available=" +
          std::to_string(kExpectedSellerAvailable) +
          ", actual_available=" +
          std::to_string(seller_balance.available_cash) +
          ", expected_frozen=0, actual_frozen=" +
          std::to_string(seller_balance.frozen_cash) +
          DescribeSettlement(*transaction, index));
    }

    oms::PositionRecord seller_position;
    if (!oms::DecodePosition(
            ReadValue(
                *transaction,
                oms::PositionKey(SellerAccountId(index),
                                 kSymbolId)),
            seller_position)) {
      throw std::runtime_error(
          "卖方持仓记录损坏: index=" + std::to_string(index) +
          ", account_id=" +
          std::to_string(SellerAccountId(index)) +
          DescribeSettlement(*transaction, index));
    }
    if (seller_position.frozen_qty != 0) {
      throw std::runtime_error(
          "卖方冻结持仓未释放: index=" + std::to_string(index) +
          ", account_id=" +
          std::to_string(SellerAccountId(index)) +
          ", expected_frozen_qty=0, actual_frozen_qty=" +
          std::to_string(seller_position.frozen_qty) +
          DescribeSettlement(*transaction, index));
    }
  }

  if (total_frozen_cash != 0 ||
      total_available_cash != kExpectedTotalAvailable) {
    throw std::runtime_error(
        "全账户资金不守恒: expected_available=" +
        std::to_string(kExpectedTotalAvailable) +
        ", actual_available=" +
        std::to_string(total_available_cash) +
        ", expected_frozen=0, actual_frozen=" +
        std::to_string(total_frozen_cash));
  }

  for (std::size_t index = 0; index < kTradeCount; ++index) {
    oms::TradeRecord trade;
    if (!oms::DecodeTrade(
            ReadValue(*transaction,
                      oms::TradeKey(MakeTrade(index))),
            trade)) {
      throw std::runtime_error(
          "成交明细损坏: index=" + std::to_string(index) +
          ", trade_id=" + std::to_string(index + 1) +
          DescribeSettlement(*transaction, index));
    }
    if (trade.trade_id != index + 1 ||
        trade.maker_fee != kSellerFee ||
        trade.taker_fee != kBuyerFee) {
      throw std::runtime_error(
          "成交明细不完整: index=" + std::to_string(index) +
          ", trade_id=" + std::to_string(index + 1) +
          ", expected_maker_fee=" +
          std::to_string(kSellerFee) +
          ", actual_maker_fee=" +
          std::to_string(trade.maker_fee) +
          ", expected_taker_fee=" +
          std::to_string(kBuyerFee) +
          ", actual_taker_fee=" +
          std::to_string(trade.taker_fee) +
          DescribeSettlement(*transaction, index));
    }
  }
}

void VerifyRecoveredState(oms::LedgerTransactionFactory& factory) {
  oms::StateExporter exporter(
      factory,
      {
          .max_attempts = 800,
          .retry_delay = std::chrono::milliseconds(50),
      });
  oms::StateExportResult result = exporter.Export();
  if (!result.ok()) {
    throw std::runtime_error(
        "启动状态导出失败: " + result.message);
  }
  if (result.accounts.size() != kTradeCount * 2) {
    throw std::runtime_error(
        "启动状态账户数量不正确: expected=" +
        std::to_string(kTradeCount * 2) +
        ", actual=" + std::to_string(result.accounts.size()));
  }
  for (const riskgate::AccountInitialState& account :
       result.accounts) {
    if (account.available_cash < 0 || account.frozen_cash != 0 ||
        !account.active_orders.empty() ||
        account.positions.size() != 1 ||
        account.positions.front().symbol_id != kSymbolId ||
        account.positions.front().frozen_qty != 0) {
      throw std::runtime_error(
          "启动状态账户内容不正确: account_id=" +
          std::to_string(account.account_id));
    }
  }
  Log("state export verified for " +
      std::to_string(result.accounts.size()) + " accounts");
}

void VerifyEodReconciliation(oms::LedgerTransactionFactory& factory) {
  oms::EodReconcilerOptions options;
  options.max_attempts = 800;
  options.retry_delay = std::chrono::milliseconds(50);
  oms::EodReconciler reconciler(factory, std::move(options));

  const oms::EodResult baseline =
      reconciler.Reconcile(std::string(kTradeDate));
  if (!baseline.ok() || baseline.report.trade_count != kTradeCount ||
      baseline.report.account_count != kTradeCount * 2 ||
      baseline.report.buyer_outflow != 9'901'000 ||
      baseline.report.seller_inflow != 9'899'000 ||
      baseline.report.maker_fee != 1'000 ||
      baseline.report.taker_fee != 1'000 ||
      baseline.report.total_cash != 9'999'000) {
    throw std::runtime_error(
        "首次日终对账失败: " + baseline.message);
  }

  const oms::EodResult repeated =
      reconciler.Reconcile(std::string(kTradeDate));
  if (!repeated.ok() || repeated.report.trade_count != kTradeCount ||
      repeated.report.differences.size() != 0 ||
      repeated.report.baseline_cash.size() != kTradeCount * 2) {
    throw std::runtime_error(
        "归档基线复核失败: " + repeated.message);
  }
  Log("EOD reconciliation verified for " +
      std::to_string(repeated.report.trade_count) + " trades");
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const Options options = ParseOptions(argc, argv);
    fs::remove(options.fault_ready);
    fs::remove(options.fault_done);
    const Clock::time_point deadline =
        Clock::now() + options.timeout;

    oms::RaftProxyTransactionOptions store_options;
    store_options.pd_endpoint = options.pd_endpoint;
    store_options.rpc_timeout_ms = 1'500;
    store_options.max_attempts = 100;
    store_options.initial_backoff_ms = 10;
    store_options.max_backoff_ms = 500;
    store_options.lock_ttl_ms = 3'000;
    std::unique_ptr<oms::LedgerTransactionFactory> factory =
        oms::CreateRaftProxyTransactionFactory(store_options);
    Log("RaftProxy transaction factory created");

    SeedLedger(*factory, deadline);
    Log("ledger seed completed");
    oms::SettlementEngine engine(
        *factory,
        {
            .max_attempts = 800,
            .retry_delay = std::chrono::milliseconds(50),
        });

    SettlementWorkload workload(engine, kWorkerCount);
    std::size_t last_completed = 0;
    while (workload.completed() < 50 && Clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      const std::size_t completed = workload.completed();
      if (completed / 10 != last_completed / 10) {
        Log("completed settlements: " + std::to_string(completed));
        last_completed = completed;
      }
    }
    if (workload.completed() < 50) {
      throw std::runtime_error("清算负载未进入故障屏障");
    }
    WriteMarker(options.fault_ready);
    Log("fault-ready marker written");
    if (!WaitForMarker(options.fault_done, deadline)) {
      throw std::runtime_error("等待 Leader 故障完成超时");
    }
    Log("leader fault completed");
    workload.Join();
    Log("settlement workload joined");

    for (std::size_t index = 0;
         index < workload.results().size(); ++index) {
      if (!workload.results()[index].ok()) {
        throw std::runtime_error(
            "第 " + std::to_string(index) +
            " 笔成交清算失败: " +
            workload.results()[index].message);
      }
    }
    VerifyFinalLedger(*factory, deadline);

    SettlementWorkload duplicates(engine, kWorkerCount);
    duplicates.Join();
    for (const oms::SettlementResult& result :
         duplicates.results()) {
      if (result.status != oms::SettlementStatus::kDuplicate) {
        throw std::runtime_error("重复成交未被事务幂等吸收");
      }
    }
    VerifyFinalLedger(*factory, deadline);
    VerifyRecoveredState(*factory);
    VerifyEodReconciliation(*factory);
    std::cout << "settlement cluster integration passed: "
              << kTradeCount << " trades\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "settlement integration failed: "
              << error.what() << '\n';
    return 1;
  }
}
