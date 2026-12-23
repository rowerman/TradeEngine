#include "omsledger/clearing/settlement_engine.h"

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <gtest/gtest.h>

#include "omsledger/clearing/ledger_records.h"

namespace {

constexpr trading::OrderId kBuyOrderId = 101;
constexpr trading::OrderId kSellOrderId = 202;
constexpr trading::AccountId kBuyerAccountId = 11;
constexpr trading::AccountId kSellerAccountId = 22;
constexpr trading::SymbolId kSymbolId = 7;
constexpr trading::TradeId kTradeId = 42;
constexpr std::uint64_t kTimestampNs = 1'765'000'000'000'000'000ULL;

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
    auto opened = Begin();
    ASSERT_EQ(opened.status, oms::LedgerOpenStatus::kOpened);
    ASSERT_TRUE(opened.transaction->Put(key, std::move(value)));
    ASSERT_EQ(opened.transaction->Commit(),
              oms::LedgerTransaction::CommitStatus::kCommitted);
  }

  const std::string* Find(std::string_view key) const {
    const auto found = entries.find(std::string(key));
    return found == entries.end() ? nullptr : &found->second.value;
  }

  std::map<std::string, Entry> entries;
  std::size_t begin_count{0};
  std::size_t open_retry_count{0};
  std::size_t commit_retry_count{0};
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
    const auto original = versions_.find(key);
    const std::uint64_t original_version =
        original == versions_.end() ? 0 : original->second;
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

oms::OrderRecord MakeBuyOrder() {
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

oms::OrderRecord MakeSellOrder() {
  return {
      .order_id = kSellOrderId,
      .account_id = kSellerAccountId,
      .symbol_id = kSymbolId,
      .side = trading::Side::kSell,
      .status = oms::OrderLedgerStatus::kWorking,
      .orig_freeze_price = 0,
      .leaves_qty = 10,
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

trading::TradeEvent MakeTrade() {
  return {
      .trade_id = kTradeId,
      .symbol_id = kSymbolId,
      .aggressor_side = trading::Side::kBuy,
      .exec_price = 9'900,
      .exec_qty = 10,
      .maker_order_id = kSellOrderId,
      .maker_account_id = kSellerAccountId,
      .maker_leaves_qty = 0,
      .taker_order_id = kBuyOrderId,
      .taker_account_id = kBuyerAccountId,
      .taker_leaves_qty = 0,
      .timestamp_ns = kTimestampNs,
  };
}

oms::TradeSettlementRequest MakeRequest() {
  return {
      .trade = MakeTrade(),
      .maker_fee_terms = MakeSellOrder().fee_terms,
      .taker_fee_terms = MakeBuyOrder().fee_terms,
      .buyer_orig_freeze_price = 10'000,
  };
}

void SeedStandardLedger(FakeTransactionFactory& factory) {
  factory.Seed(
      oms::BalanceKey(kBuyerAccountId),
      oms::EncodeAccountBalance({
          .available_cash = 0,
          .frozen_cash = 100'004,
          .version = 0,
      }));
  factory.Seed(
      oms::BalanceKey(kSellerAccountId),
      oms::EncodeAccountBalance({
          .available_cash = 0,
          .frozen_cash = 0,
          .version = 0,
      }));
  factory.Seed(
      oms::PositionKey(kSellerAccountId, kSymbolId),
      oms::EncodePosition({
          .available_qty = 0,
          .frozen_qty = 10,
          .avg_cost = 8'000,
      }));
  factory.Seed(oms::OrderKey(kBuyOrderId),
               oms::EncodeOrder(MakeBuyOrder()));
  factory.Seed(oms::OrderKey(kSellOrderId),
               oms::EncodeOrder(MakeSellOrder()));
}

TEST(SettlementEngineTest, SettlesCashPositionFeesAndTradeAtomically) {
  FakeTransactionFactory factory;
  SeedStandardLedger(factory);
  oms::SettlementEngine engine(factory);

  const oms::SettlementResult result = engine.Settle(MakeRequest());

  ASSERT_EQ(result.status, oms::SettlementStatus::kApplied)
      << result.message;
  EXPECT_EQ(result.attempts, 1U);

  oms::AccountBalanceRecord buyer_balance;
  oms::AccountBalanceRecord seller_balance;
  ASSERT_TRUE(oms::DecodeAccountBalance(
      *factory.Find(oms::BalanceKey(kBuyerAccountId)),
      buyer_balance));
  ASSERT_TRUE(oms::DecodeAccountBalance(
      *factory.Find(oms::BalanceKey(kSellerAccountId)),
      seller_balance));
  EXPECT_EQ(buyer_balance.available_cash, 1'000);
  EXPECT_EQ(buyer_balance.frozen_cash, 0);
  EXPECT_EQ(buyer_balance.version, 1U);
  EXPECT_EQ(seller_balance.available_cash, 98'999);
  EXPECT_EQ(seller_balance.frozen_cash, 0);
  EXPECT_EQ(seller_balance.version, 1U);

  oms::PositionRecord buyer_position;
  oms::PositionRecord seller_position;
  ASSERT_TRUE(oms::DecodePosition(
      *factory.Find(oms::PositionKey(kBuyerAccountId, kSymbolId)),
      buyer_position));
  ASSERT_TRUE(oms::DecodePosition(
      *factory.Find(oms::PositionKey(kSellerAccountId, kSymbolId)),
      seller_position));
  EXPECT_EQ(buyer_position.available_qty, 10);
  EXPECT_EQ(buyer_position.frozen_qty, 0);
  EXPECT_EQ(buyer_position.avg_cost, 9'900);
  EXPECT_EQ(seller_position.available_qty, 0);
  EXPECT_EQ(seller_position.frozen_qty, 0);

  oms::OrderRecord buyer_order;
  oms::OrderRecord seller_order;
  ASSERT_TRUE(oms::DecodeOrder(
      *factory.Find(oms::OrderKey(kBuyOrderId)), buyer_order));
  ASSERT_TRUE(oms::DecodeOrder(
      *factory.Find(oms::OrderKey(kSellOrderId)), seller_order));
  EXPECT_EQ(buyer_order.status, oms::OrderLedgerStatus::kFilled);
  EXPECT_EQ(buyer_order.cum_qty, 10);
  EXPECT_EQ(buyer_order.total_fee, 4);
  EXPECT_EQ(buyer_order.avg_price, 9'900);
  EXPECT_EQ(seller_order.status, oms::OrderLedgerStatus::kFilled);
  EXPECT_EQ(seller_order.cum_qty, 10);
  EXPECT_EQ(seller_order.total_fee, 1);

  oms::TradeRecord trade;
  ASSERT_TRUE(oms::DecodeTrade(
      *factory.Find(oms::TradeKey(MakeTrade())), trade));
  EXPECT_EQ(trade.trade_id, kTradeId);
  EXPECT_EQ(trade.maker_fee, 1);
  EXPECT_EQ(trade.taker_fee, 4);
  EXPECT_EQ(trade.buyer_account_id, kBuyerAccountId);
  EXPECT_EQ(trade.seller_account_id, kSellerAccountId);
}

TEST(SettlementEngineTest, DuplicateTradeDoesNotSettleTwice) {
  FakeTransactionFactory factory;
  SeedStandardLedger(factory);
  oms::SettlementEngine engine(factory);

  const oms::SettlementResult first = engine.Settle(MakeRequest());
  ASSERT_EQ(first.status, oms::SettlementStatus::kApplied)
      << first.message;
  const oms::SettlementResult duplicate =
      engine.Settle(MakeRequest());

  EXPECT_EQ(duplicate.status, oms::SettlementStatus::kDuplicate);
  oms::AccountBalanceRecord buyer_balance;
  ASSERT_TRUE(oms::DecodeAccountBalance(
      *factory.Find(oms::BalanceKey(kBuyerAccountId)),
      buyer_balance));
  EXPECT_EQ(buyer_balance.available_cash, 1'000);
  EXPECT_EQ(buyer_balance.version, 1U);
}

TEST(SettlementEngineTest, RetriesOpenAndCommitConflicts) {
  FakeTransactionFactory factory;
  SeedStandardLedger(factory);
  factory.open_retry_count = 1;
  factory.commit_retry_count = 1;
  oms::SettlementEngine engine(
      factory,
      {
          .max_attempts = 4,
          .retry_delay = std::chrono::milliseconds(0),
      });

  const oms::SettlementResult result = engine.Settle(MakeRequest());

  EXPECT_EQ(result.status, oms::SettlementStatus::kApplied);
  EXPECT_EQ(result.attempts, 3U);
  EXPECT_NE(factory.Find(oms::TradeKey(MakeTrade())), nullptr);
}

TEST(SettlementEngineTest, InvalidLeavesDoNotPartiallyWrite) {
  FakeTransactionFactory factory;
  SeedStandardLedger(factory);
  oms::SettlementEngine engine(factory);
  oms::TradeSettlementRequest request = MakeRequest();
  request.trade.taker_leaves_qty = 1;

  const oms::SettlementResult result = engine.Settle(request);

  EXPECT_EQ(result.status, oms::SettlementStatus::kInconsistentLedger);
  EXPECT_EQ(factory.Find(oms::TradeKey(MakeTrade())), nullptr);
  oms::AccountBalanceRecord buyer_balance;
  ASSERT_TRUE(oms::DecodeAccountBalance(
      *factory.Find(oms::BalanceKey(kBuyerAccountId)),
      buyer_balance));
  EXPECT_EQ(buyer_balance.available_cash, 0);
  EXPECT_EQ(buyer_balance.version, 0U);
}

TEST(SettlementEngineTest, MissingSellerPositionRejectsWholeTrade) {
  FakeTransactionFactory factory;
  SeedStandardLedger(factory);
  factory.entries.erase(
      oms::PositionKey(kSellerAccountId, kSymbolId));
  oms::SettlementEngine engine(
      factory,
      {
          .max_attempts = 2,
          .retry_delay = std::chrono::milliseconds(0),
      });

  EXPECT_EQ(engine.Settle(MakeRequest()).status,
            oms::SettlementStatus::kRetryExhausted);
  EXPECT_EQ(factory.Find(oms::TradeKey(MakeTrade())), nullptr);
}

TEST(SettlementEngineTest, RejectsSameTradeIdWithDifferentFields) {
  FakeTransactionFactory factory;
  SeedStandardLedger(factory);
  oms::SettlementEngine engine(factory);
  const oms::SettlementResult first = engine.Settle(MakeRequest());
  ASSERT_EQ(first.status, oms::SettlementStatus::kApplied)
      << first.message;

  oms::TradeSettlementRequest changed = MakeRequest();
  changed.trade.exec_qty = 9;
  changed.trade.maker_leaves_qty = 1;
  changed.trade.taker_leaves_qty = 1;

  EXPECT_EQ(engine.Settle(changed).status,
            oms::SettlementStatus::kInconsistentLedger);
}

TEST(SettlementEngineTest, RejectsInvalidRequestBeforeOpeningTransaction) {
  FakeTransactionFactory factory;
  oms::SettlementEngine engine(factory);
  oms::TradeSettlementRequest request = MakeRequest();
  request.trade.trade_id = 0;

  EXPECT_EQ(engine.Settle(request).status,
            oms::SettlementStatus::kInvalidRequest);
  EXPECT_EQ(factory.begin_count, 0U);
}

TEST(LedgerRecordsTest, RoundTripsAllPersistentRecordTypes) {
  const oms::AccountBalanceRecord balance{
      .available_cash = 10,
      .frozen_cash = 20,
      .version = 3,
  };
  const oms::PositionRecord position{
      .available_qty = 30,
      .frozen_qty = 40,
      .avg_cost = 50,
  };
  const oms::OrderRecord order = MakeBuyOrder();
  const oms::TradeRecord trade{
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
      .timestamp_ns = kTimestampNs,
  };

  oms::AccountBalanceRecord decoded_balance;
  oms::PositionRecord decoded_position;
  oms::OrderRecord decoded_order;
  oms::TradeRecord decoded_trade;
  ASSERT_TRUE(oms::DecodeAccountBalance(
      oms::EncodeAccountBalance(balance), decoded_balance));
  ASSERT_TRUE(oms::DecodePosition(
      oms::EncodePosition(position), decoded_position));
  ASSERT_TRUE(oms::DecodeOrder(
      oms::EncodeOrder(order), decoded_order));
  ASSERT_TRUE(oms::DecodeTrade(
      oms::EncodeTrade(trade), decoded_trade));

  EXPECT_EQ(decoded_balance.available_cash, 10);
  EXPECT_EQ(decoded_balance.frozen_cash, 20);
  EXPECT_EQ(decoded_balance.version, 3U);
  EXPECT_EQ(decoded_position.available_qty, 30);
  EXPECT_EQ(decoded_position.frozen_qty, 40);
  EXPECT_EQ(decoded_position.avg_cost, 50);
  EXPECT_EQ(decoded_order.leaves_qty, 10);
  EXPECT_EQ(decoded_order.fee_terms.taker_fee_rate_ppm, 40U);
  EXPECT_EQ(decoded_trade.trade_id, kTradeId);
  EXPECT_EQ(decoded_trade.taker_fee, 4);
}

}  // namespace
