#include "omsledger/storage/ledger_working_order_store.h"

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "omsledger/clearing/ledger_records.h"

namespace {

struct MemoryLedger {
  std::map<std::string, std::string> values;
  std::uint32_t begin_failures{0};
  std::uint32_t commit_failures{0};
  std::uint32_t begins{0};
  std::uint32_t commits{0};
};

class MemoryLedgerTransaction final : public oms::LedgerTransaction {
 public:
  explicit MemoryLedgerTransaction(MemoryLedger& ledger)
      : ledger_(ledger) {}

  oms::LedgerReadResult Get(std::string_view key) override {
    const std::string owned(key);
    if (const auto iterator = writes_.find(owned);
        iterator != writes_.end()) {
      return {
          .status = oms::LedgerReadStatus::kFound,
          .value = iterator->second,
          .message = {},
      };
    }
    const auto iterator = ledger_.values.find(owned);
    if (iterator == ledger_.values.end()) {
      return {
          .status = oms::LedgerReadStatus::kNotFound,
          .value = {},
          .message = {},
      };
    }
    return {
        .status = oms::LedgerReadStatus::kFound,
        .value = iterator->second,
        .message = {},
    };
  }

  bool Put(std::string_view key, std::string value) override {
    writes_.insert_or_assign(std::string(key), std::move(value));
    return true;
  }

  oms::LedgerScanResult ScanPrefix(std::string_view) override {
    return {
        .status = oms::LedgerScanStatus::kStorageError,
        .entries = {},
        .message = "测试事务不支持前缀扫描",
    };
  }

  CommitStatus Commit() override {
    ++ledger_.commits;
    if (ledger_.commit_failures > 0) {
      --ledger_.commit_failures;
      return CommitStatus::kRetryable;
    }
    for (auto& [key, value] : writes_) {
      ledger_.values.insert_or_assign(std::move(key), std::move(value));
    }
    writes_.clear();
    return CommitStatus::kCommitted;
  }

 private:
  MemoryLedger& ledger_;
  std::map<std::string, std::string> writes_;
};

class MemoryLedgerFactory final : public oms::LedgerTransactionFactory {
 public:
  oms::LedgerOpenResult Begin() override {
    ++ledger_.begins;
    if (ledger_.begin_failures > 0) {
      --ledger_.begin_failures;
      return {
          .status = oms::LedgerOpenStatus::kRetryable,
          .message = "暂时失败",
          .transaction = nullptr,
      };
    }
    return {
        .status = oms::LedgerOpenStatus::kOpened,
        .message = {},
        .transaction =
            std::make_unique<MemoryLedgerTransaction>(ledger_),
    };
  }

  MemoryLedger ledger_;
};

oms::WorkingOrderCommit BuyCommit(trading::OrderId order_id,
                                  std::int64_t frozen_cash) {
  return {
      .command =
          trading::OrderCommand{
              .cmd_type = trading::CmdType::kNewOrder,
              .side = trading::Side::kBuy,
              .order_type = trading::OrderType::kLimit,
              .symbol_id = 7,
              .order_id = order_id,
              .account_id = 11,
              .price = 100,
              .qty = 10,
          },
      .fee_terms =
          trading::OrderFeeTerms{
              .maker_fee_rate_ppm = 20,
              .taker_fee_rate_ppm = 50,
          },
      .orig_freeze_price = 100,
      .frozen_cash = frozen_cash,
  };
}

oms::OrderCommitStatus RunTask(
    raftproxy::Task<oms::OrderCommitStatus> task) {
  task.Resume();
  EXPECT_TRUE(task.Done());
  return std::move(task).Result();
}

}  // namespace

TEST(LedgerWorkingOrderStoreTest,
     CommitsOneBatchAtomicallyAndSkipsReplayedOrders) {
  MemoryLedgerFactory factory;
  factory.ledger_.values.emplace(
      oms::BalanceKey(11),
      oms::EncodeAccountBalance({
          .available_cash = 1000,
          .frozen_cash = 100,
          .version = 3,
      }));
  oms::LedgerWorkingOrderStore store(
      factory, {.max_attempts = 3, .retry_delay = std::chrono::milliseconds(0)});
  const std::array commits{
      BuyCommit(101, 100),
      BuyCommit(102, 200),
      BuyCommit(103, 300),
  };

  EXPECT_EQ(RunTask(store.CommitWorkingBatch(commits)),
            oms::OrderCommitStatus::kCommitted);
  EXPECT_EQ(factory.ledger_.begins, 1U);
  EXPECT_EQ(factory.ledger_.commits, 1U);

  oms::AccountBalanceRecord balance;
  ASSERT_TRUE(oms::DecodeAccountBalance(
      factory.ledger_.values.at(oms::BalanceKey(11)), balance));
  EXPECT_EQ(balance.available_cash, 400);
  EXPECT_EQ(balance.frozen_cash, 700);
  EXPECT_EQ(balance.version, 6U);
  for (const trading::OrderId order_id : {101, 102, 103}) {
    oms::OrderRecord order;
    ASSERT_TRUE(oms::DecodeOrder(
        factory.ledger_.values.at(oms::OrderKey(order_id)), order));
    EXPECT_EQ(order.status, oms::OrderLedgerStatus::kWorking);
    EXPECT_EQ(order.leaves_qty, 10);
  }

  EXPECT_EQ(RunTask(store.CommitWorkingBatch(commits)),
            oms::OrderCommitStatus::kCommitted);
  EXPECT_EQ(factory.ledger_.commits, 1U);
  ASSERT_TRUE(oms::DecodeAccountBalance(
      factory.ledger_.values.at(oms::BalanceKey(11)), balance));
  EXPECT_EQ(balance.available_cash, 400);
  EXPECT_EQ(balance.frozen_cash, 700);
}

TEST(LedgerWorkingOrderStoreTest, RetriesWholeTransactionOnStorageConflict) {
  MemoryLedgerFactory factory;
  factory.ledger_.commit_failures = 1;
  factory.ledger_.values.emplace(
      oms::BalanceKey(11),
      oms::EncodeAccountBalance({
          .available_cash = 500,
          .frozen_cash = 0,
          .version = 0,
      }));
  oms::LedgerWorkingOrderStore store(
      factory, {.max_attempts = 2, .retry_delay = std::chrono::milliseconds(0)});
  const oms::WorkingOrderCommit commit = BuyCommit(201, 125);

  EXPECT_EQ(RunTask(store.CommitWorking(commit)),
            oms::OrderCommitStatus::kCommitted);
  EXPECT_EQ(factory.ledger_.begins, 2U);
  EXPECT_EQ(factory.ledger_.commits, 2U);
  oms::AccountBalanceRecord balance;
  ASSERT_TRUE(oms::DecodeAccountBalance(
      factory.ledger_.values.at(oms::BalanceKey(11)), balance));
  EXPECT_EQ(balance.available_cash, 375);
  EXPECT_TRUE(factory.ledger_.values.contains(oms::OrderKey(201)));
}

TEST(LedgerWorkingOrderStoreTest,
     RejectsBatchWithoutPartialFreezeWhenBalanceIsInsufficient) {
  MemoryLedgerFactory factory;
  factory.ledger_.values.emplace(
      oms::BalanceKey(11),
      oms::EncodeAccountBalance({
          .available_cash = 250,
          .frozen_cash = 0,
          .version = 0,
      }));
  oms::LedgerWorkingOrderStore store(
      factory, {.max_attempts = 1, .retry_delay = std::chrono::milliseconds(0)});
  const std::array commits{
      BuyCommit(301, 100),
      BuyCommit(302, 200),
  };

  EXPECT_EQ(RunTask(store.CommitWorkingBatch(commits)),
            oms::OrderCommitStatus::kError);
  EXPECT_EQ(factory.ledger_.commits, 0U);
  oms::AccountBalanceRecord balance;
  ASSERT_TRUE(oms::DecodeAccountBalance(
      factory.ledger_.values.at(oms::BalanceKey(11)), balance));
  EXPECT_EQ(balance.available_cash, 250);
  EXPECT_FALSE(factory.ledger_.values.contains(oms::OrderKey(301)));
  EXPECT_FALSE(factory.ledger_.values.contains(oms::OrderKey(302)));
}

TEST(LedgerWorkingOrderStoreTest,
     FreezesSellerPositionsForAllOrdersInBatch) {
  MemoryLedgerFactory factory;
  const oms::PositionRecord initial_position{
      .available_qty = 100,
      .frozen_qty = 0,
      .avg_cost = 900,
  };
  factory.ledger_.values.emplace(
      oms::PositionKey(11, 7),
      oms::EncodePosition(initial_position));
  oms::LedgerWorkingOrderStore store(
      factory, {.max_attempts = 1, .retry_delay = std::chrono::milliseconds(0)});

  const std::array commits{
      oms::WorkingOrderCommit{
          .command =
              trading::OrderCommand{
                  .cmd_type = trading::CmdType::kNewOrder,
                  .side = trading::Side::kSell,
                  .order_type = trading::OrderType::kLimit,
                  .symbol_id = 7,
                  .order_id = 401,
                  .account_id = 11,
                  .price = 100,
                  .qty = 10,
              },
          .fee_terms = {},
          .orig_freeze_price = 100,
          .frozen_cash = 0,
      },
      oms::WorkingOrderCommit{
          .command =
              trading::OrderCommand{
                  .cmd_type = trading::CmdType::kNewOrder,
                  .side = trading::Side::kSell,
                  .order_type = trading::OrderType::kLimit,
                  .symbol_id = 7,
                  .order_id = 402,
                  .account_id = 11,
                  .price = 100,
                  .qty = 20,
              },
          .fee_terms = {},
          .orig_freeze_price = 100,
          .frozen_cash = 0,
      },
  };

  EXPECT_EQ(RunTask(store.CommitWorkingBatch(commits)),
            oms::OrderCommitStatus::kCommitted);
  oms::PositionRecord position;
  ASSERT_TRUE(oms::DecodePosition(
      factory.ledger_.values.at(oms::PositionKey(11, 7)), position));
  EXPECT_EQ(position.available_qty, 70);
  EXPECT_EQ(position.frozen_qty, 30);

  oms::OrderRecord order;
  ASSERT_TRUE(oms::DecodeOrder(
      factory.ledger_.values.at(oms::OrderKey(401)), order));
  EXPECT_EQ(order.orig_freeze_price, 0);
  EXPECT_FALSE(factory.ledger_.values.contains(oms::BalanceKey(11)));
}
