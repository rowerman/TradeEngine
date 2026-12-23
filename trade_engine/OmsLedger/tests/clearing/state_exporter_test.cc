#include "omsledger/clearing/state_exporter.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "matchcore/common/mpsc_queue.h"
#include "omsledger/clearing/ledger_records.h"
#include "riskgate/gateway/risk_gateway.h"

namespace {

constexpr trading::AccountId kAccountId = 9;
constexpr trading::AccountId kOtherAccountId = 10;
constexpr trading::SymbolId kSymbolId = 7;
constexpr trading::OrderId kBuyOrderId = 1;
constexpr trading::OrderId kSellOrderId = 2;
constexpr trading::OrderId kFilledOrderId = 3;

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
};

class FakeTransactionFactory final
    : public oms::LedgerTransactionFactory {
 public:
  oms::LedgerOpenResult Begin() override {
    ++begin_count;
    if (begin_retry_count > 0) {
      --begin_retry_count;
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
    entries.insert_or_assign(std::move(key), std::move(value));
  }

  std::map<std::string, std::string> entries;
  std::size_t begin_count{0};
  std::size_t begin_retry_count{0};
  std::string scan_retry_prefix;
  std::size_t scan_retry_count{0};
};

FakeTransaction::FakeTransaction(FakeTransactionFactory& factory)
    : factory_(factory), snapshot_(factory.entries) {}

oms::LedgerReadResult FakeTransaction::Get(std::string_view key) {
  const auto found = snapshot_.find(std::string(key));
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
  snapshot_.insert_or_assign(std::string(key), std::move(value));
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
  for (const auto& [key, value] : snapshot_) {
    factory_.entries.insert_or_assign(key, value);
  }
  return CommitStatus::kCommitted;
}

oms::OrderRecord MakeOrder(
    trading::OrderId order_id, trading::AccountId account_id,
    trading::Side side, oms::OrderLedgerStatus status,
    trading::Price freeze_price, trading::Qty cum_qty,
    trading::Qty leaves_qty) {
  return {
      .order_id = order_id,
      .account_id = account_id,
      .symbol_id = kSymbolId,
      .side = side,
      .status = status,
      .orig_freeze_price = freeze_price,
      .leaves_qty = leaves_qty,
      .cum_qty = cum_qty,
      .cumulative_notional = 0,
      .avg_price = 0,
      .total_fee = 0,
      .fee_terms =
          {
              .maker_fee_rate_ppm = 1,
              .taker_fee_rate_ppm = 10,
          },
  };
}

void SeedRecoverableLedger(FakeTransactionFactory& factory) {
  factory.Seed(
      oms::BalanceKey(kAccountId),
      oms::EncodeAccountBalance({
          .available_cash = 100'000,
          .frozen_cash = 1'000'010,
          .version = 2,
      }));
  factory.Seed(
      oms::PositionKey(kAccountId, kSymbolId),
      oms::EncodePosition({
          .available_qty = 60,
          .frozen_qty = 40,
          .avg_cost = 8'000,
      }));
  factory.Seed(
      oms::OrderKey(kBuyOrderId),
      oms::EncodeOrder(MakeOrder(
          kBuyOrderId, kAccountId, trading::Side::kBuy,
          oms::OrderLedgerStatus::kWorking, 10'000, 0, 100)));
  factory.Seed(
      oms::OrderKey(kSellOrderId),
      oms::EncodeOrder(MakeOrder(
          kSellOrderId, kAccountId, trading::Side::kSell,
          oms::OrderLedgerStatus::kWorking, 0, 0, 40)));
  factory.Seed(
      oms::OrderKey(kFilledOrderId),
      oms::EncodeOrder(MakeOrder(
          kFilledOrderId, kAccountId, trading::Side::kBuy,
          oms::OrderLedgerStatus::kFilled, 10'000, 40, 0)));

  factory.Seed(
      oms::BalanceKey(kOtherAccountId),
      oms::EncodeAccountBalance({
          .available_cash = 500,
          .frozen_cash = 0,
          .version = 0,
      }));
  factory.Seed(
      oms::PositionKey(kOtherAccountId, 8),
      oms::EncodePosition({
          .available_qty = 5,
          .frozen_qty = 0,
          .avg_cost = 1'000,
      }));
}

class MemoryConfigClient : public riskgate::RiskConfigKvClient {
 public:
  riskgate::ConfigKvGetStatus Get(std::string_view,
                                  std::string*) override {
    return riskgate::ConfigKvGetStatus::kNotFound;
  }

  bool Put(std::string_view, std::string_view) override {
    return true;
  }
};

riskgate::RiskConfig MakeRiskConfig() {
  riskgate::RiskConfig config;
  config.max_orders_per_sec = 100;
  config.symbol_limits.emplace(
      kSymbolId,
      riskgate::SymbolLimitConfig{
          .prev_close_price = trading::ToFixedPrice(10.0),
          .upper_limit_price = trading::ToFixedPrice(11.0),
          .lower_limit_price = trading::ToFixedPrice(9.0),
          .tick_size = trading::kPriceTick,
      });
  return config;
}

using MatchCoreInput =
    matchcore::MpscQueue<trading::OrderCommand, 16>;
using Gateway = riskgate::RiskGateway<4, MatchCoreInput>;

TEST(StateExporterTest, ExportsAccountsPositionsAndWorkingOrders) {
  FakeTransactionFactory factory;
  SeedRecoverableLedger(factory);
  oms::StateExporter exporter(factory);

  const oms::StateExportResult result = exporter.Export();

  ASSERT_EQ(result.status, oms::StateExportStatus::kExported)
      << result.message;
  ASSERT_EQ(result.accounts.size(), 2U);
  const riskgate::AccountInitialState& account = result.accounts[0];
  EXPECT_EQ(account.account_id, kAccountId);
  EXPECT_EQ(account.available_cash, 100'000);
  EXPECT_EQ(account.frozen_cash, 1'000'010);
  ASSERT_EQ(account.positions.size(), 1U);
  EXPECT_EQ(account.positions[0].symbol_id, kSymbolId);
  EXPECT_EQ(account.positions[0].available_qty, 60);
  EXPECT_EQ(account.positions[0].frozen_qty, 40);
  ASSERT_EQ(account.active_orders.size(), 2U);
  EXPECT_EQ(account.active_orders[0].order_id, kBuyOrderId);
  EXPECT_EQ(account.active_orders[0].orig_qty, 100);
  EXPECT_EQ(account.active_orders[0].leaves_qty, 100);
  EXPECT_EQ(account.active_orders[0].estimated_fee, 10);
  EXPECT_EQ(account.active_orders[1].order_id, kSellOrderId);
  EXPECT_EQ(account.active_orders[1].side, trading::Side::kSell);
  EXPECT_EQ(account.active_orders[1].estimated_fee, 0);

  EXPECT_EQ(result.accounts[1].account_id, kOtherAccountId);
  ASSERT_EQ(result.accounts[1].positions.size(), 1U);
  EXPECT_EQ(result.accounts[1].positions[0].available_qty, 5);
  EXPECT_TRUE(result.accounts[1].active_orders.empty());
}

TEST(StateExporterTest, LoadsEmptyRiskGatewayAndReplaysReports) {
  FakeTransactionFactory factory;
  SeedRecoverableLedger(factory);
  oms::StateExporter exporter(factory);
  oms::StateExportResult exported = exporter.Export();
  ASSERT_TRUE(exported.ok()) << exported.message;

  MemoryConfigClient client;
  riskgate::ConfigKvStore config(client, MakeRiskConfig());
  MatchCoreInput matchcore_input;
  auto gateway =
      std::make_unique<Gateway>(config, matchcore_input);
  ASSERT_TRUE(gateway->LoadInitialState(exported.accounts));
  ASSERT_TRUE(gateway->Start());

  const trading::TradeEvent trade{
      .trade_id = 100,
      .symbol_id = kSymbolId,
      .aggressor_side = trading::Side::kBuy,
      .exec_price = 9'000,
      .exec_qty = 60,
      .maker_order_id = 30,
      .maker_account_id = 20,
      .maker_leaves_qty = 100,
      .taker_order_id = kBuyOrderId,
      .taker_account_id = kAccountId,
      .taker_leaves_qty = 40,
      .timestamp_ns = 100,
  };
  ASSERT_TRUE(gateway->EnqueueTrade(trade, trading::Side::kBuy));
  ASSERT_TRUE(gateway->EnqueueOrderEvent(
      trading::OrderCanceledEvent{
          .req_id = 200,
          .order_id = kSellOrderId,
          .account_id = kAccountId,
          .symbol_id = kSymbolId,
          .side = trading::Side::kSell,
          .canceled_qty = 40,
          .timestamp_ns = 200,
      }));
  ASSERT_TRUE(gateway->EnqueueOrderEvent(
      trading::OrderCanceledEvent{
          .req_id = 300,
          .order_id = kBuyOrderId,
          .account_id = kAccountId,
          .symbol_id = kSymbolId,
          .side = trading::Side::kBuy,
          .canceled_qty = 40,
          .timestamp_ns = 300,
      }));
  gateway->Stop();

  const riskgate::AccountContext* account =
      gateway->FindAccount(kAccountId);
  ASSERT_NE(account, nullptr);
  EXPECT_EQ(account->balance.AvailableCash(), 560'004);
  EXPECT_EQ(account->balance.FrozenCash(), 0);
  EXPECT_EQ(account->balance.AvailablePosition(kSymbolId), 160);
  EXPECT_EQ(account->balance.FrozenPosition(kSymbolId), 0);
  EXPECT_EQ(account->balance.ActiveOrderCount(), 0U);
}

TEST(StateExporterTest, RejectsFrozenCashNotBackedByWorkingBuyOrder) {
  FakeTransactionFactory factory;
  SeedRecoverableLedger(factory);
  factory.Seed(
      oms::BalanceKey(kAccountId),
      oms::EncodeAccountBalance({
          .available_cash = 100'001,
          .frozen_cash = 1'000'009,
          .version = 2,
      }));
  oms::StateExporter exporter(factory);

  const oms::StateExportResult result = exporter.Export();

  EXPECT_EQ(result.status,
            oms::StateExportStatus::kInconsistentLedger);
  EXPECT_TRUE(result.accounts.empty());
}

TEST(StateExporterTest, RejectsFrozenPositionNotBackedByWorkingSellOrder) {
  FakeTransactionFactory factory;
  SeedRecoverableLedger(factory);
  factory.Seed(
      oms::OrderKey(kSellOrderId),
      oms::EncodeOrder(MakeOrder(
          kSellOrderId, kAccountId, trading::Side::kSell,
          oms::OrderLedgerStatus::kWorking, 0, 0, 39)));
  oms::StateExporter exporter(factory);

  const oms::StateExportResult result = exporter.Export();

  EXPECT_EQ(result.status,
            oms::StateExportStatus::kInconsistentLedger);
  EXPECT_TRUE(result.accounts.empty());
}

TEST(StateExporterTest, RestoresOriginalQtyForPartiallyFilledOrder) {
  FakeTransactionFactory factory;
  factory.Seed(
      oms::BalanceKey(kAccountId),
      oms::EncodeAccountBalance({
          .available_cash = 0,
          .frozen_cash = 600'006,
          .version = 1,
      }));
  factory.Seed(
      oms::OrderKey(kBuyOrderId),
      oms::EncodeOrder(MakeOrder(
          kBuyOrderId, kAccountId, trading::Side::kBuy,
          oms::OrderLedgerStatus::kWorking, 10'000, 40, 60)));
  oms::StateExporter exporter(factory);

  const oms::StateExportResult result = exporter.Export();

  ASSERT_TRUE(result.ok()) << result.message;
  ASSERT_EQ(result.accounts.size(), 1U);
  ASSERT_EQ(result.accounts[0].active_orders.size(), 1U);
  const riskgate::OrderFreezeRecord& order =
      result.accounts[0].active_orders[0];
  EXPECT_EQ(order.orig_qty, 100);
  EXPECT_EQ(order.leaves_qty, 60);
  EXPECT_EQ(order.estimated_fee, 6);
}

TEST(StateExporterTest, RejectsPositionsWithoutBalance) {
  FakeTransactionFactory factory;
  SeedRecoverableLedger(factory);
  factory.entries.erase(oms::BalanceKey(kOtherAccountId));
  oms::StateExporter exporter(factory);

  const oms::StateExportResult result = exporter.Export();

  EXPECT_EQ(result.status,
            oms::StateExportStatus::kInconsistentLedger);
  EXPECT_TRUE(result.accounts.empty());
}

TEST(StateExporterTest, RejectsCorruptOrUnknownKeys) {
  FakeTransactionFactory factory;
  SeedRecoverableLedger(factory);
  factory.Seed("oms/acct/9/unknown", "value");
  oms::StateExporter exporter(factory);

  const oms::StateExportResult result = exporter.Export();

  EXPECT_EQ(result.status, oms::StateExportStatus::kCorruptLedger);
  EXPECT_TRUE(result.accounts.empty());
}

TEST(StateExporterTest, RetriesWithFreshTransactions) {
  FakeTransactionFactory factory;
  SeedRecoverableLedger(factory);
  factory.begin_retry_count = 1;
  factory.scan_retry_prefix = "oms/acct/";
  factory.scan_retry_count = 1;
  oms::StateExporter exporter(
      factory,
      {
          .max_attempts = 5,
          .retry_delay = std::chrono::milliseconds(0),
      });

  const oms::StateExportResult result = exporter.Export();

  EXPECT_EQ(result.status, oms::StateExportStatus::kExported)
      << result.message;
  EXPECT_EQ(result.attempts, 3U);
  EXPECT_EQ(factory.begin_count, 3U);
  ASSERT_EQ(result.accounts.size(), 2U);
}

}  // namespace
