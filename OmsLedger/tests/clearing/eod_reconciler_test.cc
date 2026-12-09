#include "omsledger/clearing/eod_reconciler.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <gtest/gtest.h>

#include "omsledger/clearing/ledger_records.h"

namespace {

using namespace std::chrono_literals;

constexpr std::string_view kDate = "20261209";
constexpr trading::OrderId kBuyOrderId = 101;
constexpr trading::OrderId kSellOrderId = 202;
constexpr trading::AccountId kBuyerAccountId = 11;
constexpr trading::AccountId kSellerAccountId = 22;
constexpr trading::SymbolId kSymbolId = 7;
constexpr trading::TradeId kTradeId = 42;

class FakeTransactionFactory;

class FakeTransaction final : public oms::LedgerTransaction {
 public:
  explicit FakeTransaction(FakeTransactionFactory& factory);

  oms::LedgerReadResult Get(std::string_view key) override;
  bool Put(std::string_view key, std::string value) override;
  oms::LedgerScanResult ScanPrefix(std::string_view prefix) override;
  CommitStatus Commit() override;

 private:
  FakeTransactionFactory& factory_;
  std::map<std::string, std::string> snapshot_;
  std::map<std::string, std::uint64_t> versions_;
  std::map<std::string, std::string> writes_;
};

class FakeTransactionFactory final
    : public oms::LedgerTransactionFactory {
 public:
  struct Entry {
    std::string value;
    std::uint64_t version{0};
  };

  oms::LedgerOpenResult Begin() override {
    ++begin_count;
    if (open_retry_count > 0) {
      --open_retry_count;
      return {
          .status = oms::LedgerOpenStatus::kRetryable,
          .message = "open retry",
          .transaction = nullptr,
      };
    }
    return {
        .status = oms::LedgerOpenStatus::kOpened,
        .message = {},
        .transaction = std::make_unique<FakeTransaction>(*this),
    };
  }

  void Seed(std::string key, std::string value) {
    entries.insert_or_assign(
        std::move(key), Entry{.value = std::move(value), .version = 0});
  }

  const Entry* Find(std::string_view key) const {
    const auto found = entries.find(std::string(key));
    return found == entries.end() ? nullptr : &found->second;
  }

  std::map<std::string, Entry> entries;
  std::size_t begin_count{0};
  std::size_t open_retry_count{0};
  std::size_t commit_retry_count{0};
  std::string scan_retry_prefix;
  std::size_t scan_retry_count{0};
};

FakeTransaction::FakeTransaction(FakeTransactionFactory& factory)
    : factory_(factory) {
  for (const auto& [key, entry] : factory_.entries) {
    snapshot_.emplace(key, entry.value);
    versions_.emplace(key, entry.version);
  }
}

oms::LedgerReadResult FakeTransaction::Get(std::string_view key) {
  const std::string copied_key(key);
  const auto local = writes_.find(copied_key);
  if (local != writes_.end()) {
    return {
        .status = oms::LedgerReadStatus::kFound,
        .value = local->second,
        .message = {},
    };
  }
  const auto found = snapshot_.find(copied_key);
  if (found == snapshot_.end()) {
    return {
        .status = oms::LedgerReadStatus::kNotFound,
        .value = {},
        .message = {},
    };
  }
  return {
      .status = oms::LedgerReadStatus::kFound,
      .value = found->second,
      .message = {},
  };
}

bool FakeTransaction::Put(std::string_view key, std::string value) {
  writes_.insert_or_assign(std::string(key), std::move(value));
  return true;
}

oms::LedgerScanResult FakeTransaction::ScanPrefix(
    std::string_view prefix) {
  if (factory_.scan_retry_count > 0 &&
      prefix == factory_.scan_retry_prefix) {
    --factory_.scan_retry_count;
    return {
        .status = oms::LedgerScanStatus::kRetryable,
        .entries = {},
        .message = "scan retry",
    };
  }

  oms::LedgerScanResult result{
      .status = oms::LedgerScanStatus::kOk,
      .entries = {},
      .message = {},
  };
  for (const auto& [key, value] : snapshot_) {
    if (key.starts_with(prefix)) {
      result.entries.push_back({.key = key, .value = value});
    }
  }
  return result;
}

oms::LedgerTransaction::CommitStatus FakeTransaction::Commit() {
  if (factory_.commit_retry_count > 0) {
    --factory_.commit_retry_count;
    return CommitStatus::kRetryable;
  }
  for (const auto& [key, unused] : writes_) {
    static_cast<void>(unused);
    const auto current = factory_.entries.find(key);
    const std::uint64_t current_version =
        current == factory_.entries.end() ? 0 : current->second.version;
    const std::uint64_t original_version =
        versions_.contains(key) ? versions_.at(key) : 0;
    if (current_version != original_version) {
      return CommitStatus::kRetryable;
    }
  }
  for (const auto& [key, value] : writes_) {
    auto& entry = factory_.entries[key];
    entry.value = value;
    ++entry.version;
  }
  return CommitStatus::kCommitted;
}

std::uint64_t TradeTimestampNs() {
  const std::chrono::year_month_day date{
      std::chrono::year{2026}, std::chrono::month{12},
      std::chrono::day{9}};
  const auto day = std::chrono::sys_days{date};
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          day.time_since_epoch() + 12h)
          .count());
}

oms::TradeRecord MakeTrade() {
  return {
      .trade_id = kTradeId,
      .symbol_id = kSymbolId,
      .maker_order_id = kSellOrderId,
      .maker_account_id = kSellerAccountId,
      .taker_order_id = kBuyOrderId,
      .taker_account_id = kBuyerAccountId,
      .buyer_account_id = kBuyerAccountId,
      .seller_account_id = kSellerAccountId,
      .exec_price = 9'900,
      .exec_qty = 10,
      .maker_fee = 1,
      .taker_fee = 4,
      .timestamp_ns = TradeTimestampNs(),
  };
}

void SeedCleanLedger(FakeTransactionFactory& factory) {
  factory.Seed(
      oms::BalanceKey(kBuyerAccountId),
      oms::EncodeAccountBalance({
          .available_cash = 1'000,
          .frozen_cash = 0,
          .version = 1,
      }));
  factory.Seed(
      oms::BalanceKey(kSellerAccountId),
      oms::EncodeAccountBalance({
          .available_cash = 98'999,
          .frozen_cash = 0,
          .version = 1,
      }));
  factory.Seed(
      oms::PositionKey(kBuyerAccountId, kSymbolId),
      oms::EncodePosition({
          .available_qty = 10,
          .frozen_qty = 0,
          .avg_cost = 9'900,
      }));
  factory.Seed(
      oms::PositionKey(kSellerAccountId, kSymbolId),
      oms::EncodePosition({
          .available_qty = 0,
          .frozen_qty = 0,
          .avg_cost = 8'000,
      }));
  factory.Seed(
      oms::OrderKey(kBuyOrderId),
      oms::EncodeOrder({
          .order_id = kBuyOrderId,
          .account_id = kBuyerAccountId,
          .symbol_id = kSymbolId,
          .side = trading::Side::kBuy,
          .status = oms::OrderLedgerStatus::kFilled,
          .orig_freeze_price = 10'000,
          .leaves_qty = 0,
          .cum_qty = 10,
          .cumulative_notional = 99'000,
          .avg_price = 9'900,
          .total_fee = 4,
          .fee_terms =
              {
                  .maker_fee_rate_ppm = 30,
                  .taker_fee_rate_ppm = 40,
              },
      }));
  factory.Seed(
      oms::OrderKey(kSellOrderId),
      oms::EncodeOrder({
          .order_id = kSellOrderId,
          .account_id = kSellerAccountId,
          .symbol_id = kSymbolId,
          .side = trading::Side::kSell,
          .status = oms::OrderLedgerStatus::kFilled,
          .orig_freeze_price = 0,
          .leaves_qty = 0,
          .cum_qty = 10,
          .cumulative_notional = 99'000,
          .avg_price = 9'900,
          .total_fee = 1,
          .fee_terms =
              {
                  .maker_fee_rate_ppm = 10,
                  .taker_fee_rate_ppm = 20,
              },
      }));
  const oms::TradeRecord trade = MakeTrade();
  factory.Seed(
      oms::TradeKey(trade.timestamp_ns, trade.trade_id),
      oms::EncodeTrade(trade));
}

oms::OrderRecord MakeWorkingBuyOrder() {
  return {
      .order_id = kBuyOrderId,
      .account_id = kBuyerAccountId,
      .symbol_id = kSymbolId,
      .side = trading::Side::kBuy,
      .status = oms::OrderLedgerStatus::kWorking,
      .orig_freeze_price = 10'000,
      .leaves_qty = 10,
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

TEST(EodReconcilerTest, ReconcilesCashFlowsAndArchivesBaseline) {
  FakeTransactionFactory factory;
  SeedCleanLedger(factory);
  oms::EodReconciler reconciler(factory);

  const oms::EodResult result =
      reconciler.Reconcile(std::string(kDate));

  ASSERT_EQ(result.status, oms::EodStatus::kReconciled)
      << result.message;
  EXPECT_EQ(result.attempts, 1U);
  EXPECT_EQ(result.report.trade_count, 1U);
  EXPECT_EQ(result.report.buyer_outflow, 99'004);
  EXPECT_EQ(result.report.seller_inflow, 98'999);
  EXPECT_EQ(result.report.maker_fee, 1);
  EXPECT_EQ(result.report.taker_fee, 4);
  EXPECT_EQ(result.report.total_cash, 99'999);
  ASSERT_EQ(result.report.baseline_cash.size(), 2U);
  EXPECT_EQ(result.report.baseline_cash.at(kBuyerAccountId), 1'000);
  EXPECT_EQ(result.report.baseline_cash.at(kSellerAccountId), 98'999);
  const auto* archived =
      factory.Find(oms::EodReconciler::ReportKey(std::string(kDate)));
  ASSERT_NE(archived, nullptr);
  EXPECT_NE(archived->value.find("format=oms-eod-v1\n"),
            std::string::npos);
  EXPECT_NE(archived->value.find("baseline_account=11,1000\n"),
            std::string::npos);
}

TEST(EodReconcilerTest, LocatesAccountAfterOneCentTampering) {
  FakeTransactionFactory factory;
  SeedCleanLedger(factory);
  oms::EodReconciler reconciler(factory);
  const std::string date(kDate);
  ASSERT_TRUE(reconciler.Reconcile(date).ok());

  auto& buyer =
      factory.entries.at(oms::BalanceKey(kBuyerAccountId));
  buyer.value = oms::EncodeAccountBalance({
      .available_cash = 1'001,
      .frozen_cash = 0,
      .version = 2,
  });
  ++buyer.version;

  const oms::EodResult tampered = reconciler.Reconcile(date);

  EXPECT_EQ(tampered.status, oms::EodStatus::kMismatch);
  ASSERT_EQ(tampered.report.differences.size(), 1U);
  EXPECT_EQ(tampered.report.differences[0].account_id,
            kBuyerAccountId);
  EXPECT_EQ(tampered.report.differences[0].expected_cash, 1'000);
  EXPECT_EQ(tampered.report.differences[0].actual_cash, 1'001);
  EXPECT_NE(tampered.message.find("account_id=11"),
            std::string::npos);

  const oms::EodResult repeated = reconciler.Reconcile(date);
  EXPECT_EQ(repeated.status, oms::EodStatus::kMismatch);
  ASSERT_EQ(repeated.report.differences.size(), 1U);
  EXPECT_EQ(repeated.report.differences[0].account_id,
            kBuyerAccountId);
}

TEST(EodReconcilerTest, AppliesOnlyNewTradesAfterEstablishedBaseline) {
  FakeTransactionFactory factory;
  SeedCleanLedger(factory);
  oms::EodReconciler reconciler(factory);
  const std::string date(kDate);
  ASSERT_TRUE(reconciler.Reconcile(date).ok());

  factory.Seed(
      oms::BalanceKey(kBuyerAccountId),
      oms::EncodeAccountBalance({
          .available_cash = 900,
          .frozen_cash = 0,
          .version = 2,
      }));
  factory.Seed(
      oms::BalanceKey(kSellerAccountId),
      oms::EncodeAccountBalance({
          .available_cash = 99'099,
          .frozen_cash = 0,
          .version = 2,
      }));
  const oms::TradeRecord second_trade{
      .trade_id = kTradeId + 1,
      .symbol_id = kSymbolId,
      .maker_order_id = kSellOrderId + 1,
      .maker_account_id = kSellerAccountId,
      .taker_order_id = kBuyOrderId + 1,
      .taker_account_id = kBuyerAccountId,
      .buyer_account_id = kBuyerAccountId,
      .seller_account_id = kSellerAccountId,
      .exec_price = 100,
      .exec_qty = 1,
      .maker_fee = 0,
      .taker_fee = 0,
      .timestamp_ns = TradeTimestampNs() + 1,
  };
  factory.Seed(
      oms::TradeKey(second_trade.timestamp_ns, second_trade.trade_id),
      oms::EncodeTrade(second_trade));
  factory.Seed(
      oms::OrderKey(second_trade.taker_order_id),
      oms::EncodeOrder({
          .order_id = second_trade.taker_order_id,
          .account_id = kBuyerAccountId,
          .symbol_id = kSymbolId,
          .side = trading::Side::kBuy,
          .status = oms::OrderLedgerStatus::kFilled,
          .orig_freeze_price = 100,
          .leaves_qty = 0,
          .cum_qty = 1,
          .cumulative_notional = 100,
          .avg_price = 100,
          .total_fee = 0,
          .fee_terms =
              {
                  .maker_fee_rate_ppm = 0,
                  .taker_fee_rate_ppm = 0,
              },
      }));
  factory.Seed(
      oms::OrderKey(second_trade.maker_order_id),
      oms::EncodeOrder({
          .order_id = second_trade.maker_order_id,
          .account_id = kSellerAccountId,
          .symbol_id = kSymbolId,
          .side = trading::Side::kSell,
          .status = oms::OrderLedgerStatus::kFilled,
          .orig_freeze_price = 0,
          .leaves_qty = 0,
          .cum_qty = 1,
          .cumulative_notional = 100,
          .avg_price = 100,
          .total_fee = 0,
          .fee_terms =
              {
                  .maker_fee_rate_ppm = 0,
                  .taker_fee_rate_ppm = 0,
              },
      }));

  const oms::EodResult result = reconciler.Reconcile(date);

  ASSERT_EQ(result.status, oms::EodStatus::kReconciled)
      << result.message;
  EXPECT_EQ(result.report.trade_count, 2U);
  ASSERT_EQ(result.report.baseline_trade_ids.size(), 2U);
  EXPECT_EQ(result.report.baseline_cash.at(kBuyerAccountId), 900);
  EXPECT_EQ(result.report.baseline_cash.at(kSellerAccountId), 99'099);
}

TEST(EodReconcilerTest, RejectsFrozenCashNotBackedByWorkingBuyOrder) {
  FakeTransactionFactory factory;
  SeedCleanLedger(factory);
  factory.Seed(
      oms::BalanceKey(kBuyerAccountId),
      oms::EncodeAccountBalance({
          .available_cash = 1'000,
          .frozen_cash = 100'000,
          .version = 2,
      }));
  factory.Seed(
      oms::OrderKey(kBuyOrderId),
      oms::EncodeOrder(MakeWorkingBuyOrder()));
  oms::EodReconciler reconciler(factory);

  const oms::EodResult result =
      reconciler.Reconcile(std::string(kDate));

  EXPECT_EQ(result.status, oms::EodStatus::kMismatch);
  ASSERT_EQ(result.report.differences.size(), 1U);
  EXPECT_EQ(result.report.differences[0].account_id,
            kBuyerAccountId);
  EXPECT_EQ(result.report.differences[0].expected_frozen_cash,
            100'004);
  EXPECT_EQ(result.report.differences[0].actual_frozen_cash,
            100'000);
}

TEST(EodReconcilerTest, RejectsTradeWhoseAccountRoleIsInconsistent) {
  FakeTransactionFactory factory;
  SeedCleanLedger(factory);
  oms::TradeRecord trade = MakeTrade();
  trade.maker_account_id = kBuyerAccountId;
  factory.Seed(
      oms::TradeKey(trade.timestamp_ns, trade.trade_id),
      oms::EncodeTrade(trade));
  oms::EodReconciler reconciler(factory);

  const oms::EodResult result =
      reconciler.Reconcile(std::string(kDate));

  EXPECT_EQ(result.status, oms::EodStatus::kCorruptLedger);
  EXPECT_TRUE(result.report.differences.empty());
}

TEST(EodReconcilerTest, DetectsTradeFeeNotMatchingOrderTerms) {
  FakeTransactionFactory factory;
  SeedCleanLedger(factory);
  oms::TradeRecord trade = MakeTrade();
  trade.maker_fee = 2;
  factory.Seed(
      oms::TradeKey(trade.timestamp_ns, trade.trade_id),
      oms::EncodeTrade(trade));
  oms::EodReconciler reconciler(factory);

  const oms::EodResult result =
      reconciler.Reconcile(std::string(kDate));

  EXPECT_EQ(result.status, oms::EodStatus::kMismatch);
  EXPECT_NE(result.message.find("expected_maker_fee=1"),
            std::string::npos);
}

TEST(EodReconcilerTest, RejectsCorruptArchivedReportWithoutOverwriting) {
  FakeTransactionFactory factory;
  SeedCleanLedger(factory);
  const std::string report_key =
      oms::EodReconciler::ReportKey(std::string(kDate));
  factory.Seed(report_key, "not-an-eod-report");
  oms::EodReconciler reconciler(factory);

  const oms::EodResult result =
      reconciler.Reconcile(std::string(kDate));

  EXPECT_EQ(result.status, oms::EodStatus::kCorruptLedger);
  ASSERT_NE(factory.Find(report_key), nullptr);
  EXPECT_EQ(factory.Find(report_key)->value, "not-an-eod-report");
}

TEST(EodReconcilerTest, RetriesOpenScanAndCommitWithFreshTransactions) {
  FakeTransactionFactory factory;
  SeedCleanLedger(factory);
  factory.open_retry_count = 1;
  factory.scan_retry_prefix = "oms/acct/";
  factory.scan_retry_count = 1;
  factory.commit_retry_count = 1;
  oms::EodReconcilerOptions options;
  options.max_attempts = 5;
  options.retry_delay = 0ms;
  oms::EodReconciler reconciler(factory, std::move(options));

  const oms::EodResult result =
      reconciler.Reconcile(std::string(kDate));

  EXPECT_EQ(result.status, oms::EodStatus::kReconciled)
      << result.message;
  EXPECT_EQ(result.attempts, 4U);
  EXPECT_NE(factory.Find(oms::EodReconciler::ReportKey(
                std::string(kDate))),
            nullptr);
}

TEST(EodReconcilerTest, RejectsInvalidDateBeforeOpeningTransaction) {
  FakeTransactionFactory factory;
  oms::EodReconciler reconciler(factory);

  const oms::EodResult result = reconciler.Reconcile("20260230");

  EXPECT_EQ(result.status, oms::EodStatus::kInvalidDate);
  EXPECT_EQ(factory.begin_count, 0U);
}

TEST(EodReconcilerTest, ScheduledThreadRunsAndStops) {
  FakeTransactionFactory factory;
  SeedCleanLedger(factory);
  std::atomic<int> runs{0};
  oms::EodReconcilerOptions options;
  options.max_attempts = 3;
  options.retry_delay = 0ms;
  options.schedule_interval = 2ms;
  options.date_provider = [&runs] {
    runs.fetch_add(1, std::memory_order_release);
    return std::string(kDate);
  };
  oms::EodReconciler reconciler(factory, std::move(options));

  reconciler.Start();
  reconciler.Start();
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  while (runs.load(std::memory_order_acquire) < 2 &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
  }
  EXPECT_TRUE(reconciler.IsRunning());
  reconciler.Stop();

  EXPECT_FALSE(reconciler.IsRunning());
  EXPECT_GE(runs.load(std::memory_order_acquire), 2);
  EXPECT_NE(factory.Find(oms::EodReconciler::ReportKey(
                std::string(kDate))),
            nullptr);
}

}  // namespace
