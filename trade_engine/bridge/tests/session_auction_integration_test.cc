#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "omsledger/clearing/ledger_records.h"
#include "omsledger/clearing/settlement_engine.h"
#include "raftkv/common/status.h"
#include "raftpd/metadata/id_allocator.h"
#include "tradebridge/audit/system_invariant_auditor.h"
#include "tradebridge/replay/ashare_replay_driver.h"
#include "tradebridge/runtime/trading_runtime.h"

namespace {

constexpr trading::AccountId kBuyerAccount = 1;
constexpr trading::AccountId kSellerAccount = 2;
constexpr trading::AccountId kUnderfundedAccount = 3;
constexpr trading::SymbolId kSymbolId = 7;
constexpr std::int64_t kBuyerCash = 100'000'000'000'000;
constexpr trading::Qty kSellerPosition = 1'000'000;

class MemoryDailyBarSource final : public trading::IDailyBarSource {
 public:
  bool LoadDailyBars(
      std::string_view stock_code,
      std::chrono::year_month_day start_date,
      std::chrono::year_month_day end_date,
      std::vector<trading::DailyBarRecord>* bars) override {
    if (bars == nullptr || !start_date.ok() || !end_date.ok() ||
        start_date > end_date) {
      return false;
    }
    bars->clear();
    for (const trading::DailyBarRecord& bar : bars_) {
      if (bar.stock_code == stock_code &&
          bar.trade_date >= start_date &&
          bar.trade_date <= end_date) {
        bars->push_back(bar);
      }
    }
    return true;
  }

  std::vector<trading::DailyBarRecord> bars_;
};

class MemoryConfigClient final : public riskgate::RiskConfigKvClient {
 public:
  riskgate::ConfigKvGetStatus Get(
      std::string_view,
      std::string* value) override {
    if (!value_.has_value()) {
      return riskgate::ConfigKvGetStatus::kNotFound;
    }
    *value = *value_;
    return riskgate::ConfigKvGetStatus::kOk;
  }

  bool Put(std::string_view, std::string_view value) override {
    value_ = std::string(value);
    return true;
  }

 private:
  std::optional<std::string> value_;
};

class MemoryIdempotencyStore final : public oms::IdempotencyStore {
 public:
  oms::IdempotencyReadStatus Get(
      std::string_view key, std::string* value) override {
    std::lock_guard lock(mutex_);
    const auto iterator = values_.find(std::string(key));
    if (iterator == values_.end()) {
      return oms::IdempotencyReadStatus::kNotFound;
    }
    if (value != nullptr) {
      *value = iterator->second;
    }
    return oms::IdempotencyReadStatus::kFound;
  }

  oms::IdempotencyInsertStatus PutIfAbsent(
      std::string_view key, std::string_view value,
      std::string* existing_value) override {
    std::lock_guard lock(mutex_);
    const auto [iterator, inserted] =
        values_.emplace(std::string(key), std::string(value));
    if (!inserted && existing_value != nullptr) {
      *existing_value = iterator->second;
    }
    return inserted ? oms::IdempotencyInsertStatus::kInserted
                    : oms::IdempotencyInsertStatus::kAlreadyExists;
  }

 private:
  std::mutex mutex_;
  std::unordered_map<std::string, std::string> values_;
};

class MemoryIdReserver {
 public:
  raftkv::Status Reserve(std::uint32_t count,
                         std::uint64_t* first_id) {
    if (count == 0 || first_id == nullptr) {
      return raftkv::Status::InvalidArgument("invalid reservation");
    }
    *first_id = next_id_;
    next_id_ += count;
    return raftkv::Status::OK();
  }

 private:
  std::uint64_t next_id_{1};
};

class MemoryFeeProvider final : public oms::OrderFeeTermsProvider {
 public:
  std::optional<trading::OrderFeeTerms> Resolve(
      const trading::OrderCommand&) override {
    return trading::OrderFeeTerms{};
  }
};

class MemoryTradeIdAllocator final
    : public matchcore::TradeIdRangeAllocator {
 public:
  bool Acquire(std::size_t min_count,
               matchcore::TradeIdRange& output) override {
    if (min_count == 0) {
      return false;
    }
    output = {
        .first = next_id_,
        .last = next_id_ + min_count - 1,
    };
    next_id_ = output.last + 1;
    return true;
  }

 private:
  trading::TradeId next_id_{1};
};

class MemoryLedgerFactory;

class MemoryLedgerTransaction final : public oms::LedgerTransaction {
 public:
  MemoryLedgerTransaction(
      MemoryLedgerFactory& factory,
      std::unique_lock<std::mutex> lock)
      : factory_(factory), lock_(std::move(lock)) {}

  oms::LedgerReadResult Get(std::string_view key) override;
  bool Put(std::string_view key, std::string value) override;
  oms::LedgerScanResult ScanPrefix(std::string_view prefix) override;
  CommitStatus Commit() override;

 private:
  MemoryLedgerFactory& factory_;
  std::unique_lock<std::mutex> lock_;
  std::map<std::string, std::string> writes_;
};

class MemoryLedgerFactory final
    : public oms::LedgerTransactionFactory {
 public:
  oms::LedgerOpenResult Begin() override {
    std::unique_lock lock(mutex_);
    return {
        .status = oms::LedgerOpenStatus::kOpened,
        .message = {},
        .transaction = std::make_unique<MemoryLedgerTransaction>(
            *this, std::move(lock)),
    };
  }

  void Seed(std::string key, std::string value) {
    std::lock_guard lock(mutex_);
    entries_.insert_or_assign(std::move(key), std::move(value));
  }

 private:
  friend class MemoryLedgerTransaction;

  std::mutex mutex_;
  std::map<std::string, std::string> entries_;
};

oms::LedgerReadResult MemoryLedgerTransaction::Get(
    std::string_view key) {
  const std::string copied_key(key);
  const auto local = writes_.find(copied_key);
  if (local != writes_.end()) {
    return {.status = oms::LedgerReadStatus::kFound,
            .value = local->second,
            .message = {}};
  }
  const auto stored = factory_.entries_.find(copied_key);
  if (stored == factory_.entries_.end()) {
    return {.status = oms::LedgerReadStatus::kNotFound,
            .value = {},
            .message = {}};
  }
  return {.status = oms::LedgerReadStatus::kFound,
          .value = stored->second,
          .message = {}};
}

bool MemoryLedgerTransaction::Put(std::string_view key,
                                  std::string value) {
  writes_.insert_or_assign(std::string(key), std::move(value));
  return true;
}

oms::LedgerScanResult MemoryLedgerTransaction::ScanPrefix(
    std::string_view prefix) {
  oms::LedgerScanResult result{
      .status = oms::LedgerScanStatus::kOk,
      .entries = {},
      .message = {},
  };
  for (const auto& [key, stored_value] : factory_.entries_) {
    if (!key.starts_with(prefix)) {
      continue;
    }
    const auto write = writes_.find(key);
    result.entries.push_back({
        .key = key,
        .value =
            write == writes_.end() ? stored_value : write->second,
    });
  }
  for (const auto& [key, value] : writes_) {
    if (key.starts_with(prefix) &&
        !factory_.entries_.contains(key)) {
      result.entries.push_back({.key = key, .value = value});
    }
  }
  return result;
}

oms::LedgerTransaction::CommitStatus
MemoryLedgerTransaction::Commit() {
  for (const auto& [key, value] : writes_) {
    factory_.entries_.insert_or_assign(key, value);
  }
  writes_.clear();
  return CommitStatus::kCommitted;
}

std::int64_t FrozenCash(trading::Price price, trading::Qty qty,
                        std::uint32_t fee_rate_ppm) {
  __extension__ typedef __int128 WideInt;
  const WideInt notional = static_cast<WideInt>(price) * qty;
  const WideInt fee =
      (notional * fee_rate_ppm + 999'999) / 1'000'000;
  return static_cast<std::int64_t>(notional + fee);
}

class LedgerWorkingStore final : public oms::OrderWorkingStore {
 public:
  explicit LedgerWorkingStore(MemoryLedgerFactory& factory)
      : factory_(factory) {}

  raftproxy::Task<oms::OrderCommitStatus> CommitWorking(
      const oms::WorkingOrderCommit& commit) override {
    oms::LedgerOpenResult opened = factory_.Begin();
    if (opened.status != oms::LedgerOpenStatus::kOpened ||
        opened.transaction == nullptr) {
      co_return oms::OrderCommitStatus::kError;
    }
    oms::LedgerTransaction& transaction = *opened.transaction;
    if (commit.command.side == trading::Side::kBuy) {
      const oms::LedgerReadResult read =
          transaction.Get(oms::BalanceKey(commit.command.account_id));
      oms::AccountBalanceRecord balance;
      if (read.status != oms::LedgerReadStatus::kFound ||
          !oms::DecodeAccountBalance(read.value, balance) ||
          commit.frozen_cash < 0 ||
          balance.available_cash < commit.frozen_cash) {
        co_return oms::OrderCommitStatus::kError;
      }
      balance.available_cash -= commit.frozen_cash;
      balance.frozen_cash += commit.frozen_cash;
      ++balance.version;
      if (!transaction.Put(
              oms::BalanceKey(commit.command.account_id),
              oms::EncodeAccountBalance(balance))) {
        co_return oms::OrderCommitStatus::kError;
      }
    } else {
      const oms::LedgerReadResult read = transaction.Get(
          oms::PositionKey(commit.command.account_id,
                           commit.command.symbol_id));
      oms::PositionRecord position;
      if (read.status != oms::LedgerReadStatus::kFound ||
          !oms::DecodePosition(read.value, position) ||
          position.available_qty < commit.command.qty) {
        co_return oms::OrderCommitStatus::kError;
      }
      position.available_qty -= commit.command.qty;
      position.frozen_qty += commit.command.qty;
      if (!transaction.Put(
              oms::PositionKey(commit.command.account_id,
                               commit.command.symbol_id),
              oms::EncodePosition(position))) {
        co_return oms::OrderCommitStatus::kError;
      }
    }

    const oms::OrderRecord order{
        .order_id = commit.command.order_id,
        .account_id = commit.command.account_id,
        .symbol_id = commit.command.symbol_id,
        .side = commit.command.side,
        .status = oms::OrderLedgerStatus::kWorking,
        .orig_freeze_price =
            commit.command.side == trading::Side::kBuy
                ? commit.orig_freeze_price
                : 0,
        .leaves_qty = commit.command.qty,
        .cum_qty = 0,
        .cumulative_notional = 0,
        .avg_price = 0,
        .total_fee = 0,
        .fee_terms = commit.fee_terms,
    };
    if (!transaction.Put(oms::OrderKey(order.order_id),
                         oms::EncodeOrder(order)) ||
        transaction.Commit() !=
            oms::LedgerTransaction::CommitStatus::kCommitted) {
      co_return oms::OrderCommitStatus::kError;
    }
    co_return oms::OrderCommitStatus::kCommitted;
  }

 private:
  MemoryLedgerFactory& factory_;
};

class LedgerReportSink final : public oms::ReportTransactionSink {
 public:
  explicit LedgerReportSink(MemoryLedgerFactory& factory)
      : factory_(factory), settlement_(factory) {}

  bool CommitOrderEvent(const oms::OrderEventCommit& commit) override {
    const auto* canceled =
        std::get_if<trading::OrderCanceledEvent>(&commit.event);
    if (canceled == nullptr) {
      return true;
    }
    oms::LedgerOpenResult opened = factory_.Begin();
    if (opened.status != oms::LedgerOpenStatus::kOpened ||
        opened.transaction == nullptr) {
      return false;
    }
    oms::LedgerTransaction& transaction = *opened.transaction;
    const oms::LedgerReadResult order_read =
        transaction.Get(oms::OrderKey(canceled->order_id));
    oms::OrderRecord order;
    if (order_read.status != oms::LedgerReadStatus::kFound ||
        !oms::DecodeOrder(order_read.value, order) ||
        order.leaves_qty != canceled->canceled_qty) {
      return false;
    }

    if (order.side == trading::Side::kBuy) {
      const oms::LedgerReadResult balance_read =
          transaction.Get(oms::BalanceKey(order.account_id));
      oms::AccountBalanceRecord balance;
      const std::int64_t released = FrozenCash(
          order.orig_freeze_price, order.leaves_qty,
          order.fee_terms.ConservativeFeeRatePpm());
      if (balance_read.status != oms::LedgerReadStatus::kFound ||
          !oms::DecodeAccountBalance(balance_read.value, balance) ||
          balance.frozen_cash < released) {
        return false;
      }
      balance.frozen_cash -= released;
      balance.available_cash += released;
      ++balance.version;
      if (!transaction.Put(oms::BalanceKey(order.account_id),
                           oms::EncodeAccountBalance(balance))) {
        return false;
      }
    } else {
      const oms::LedgerReadResult position_read = transaction.Get(
          oms::PositionKey(order.account_id, order.symbol_id));
      oms::PositionRecord position;
      if (position_read.status != oms::LedgerReadStatus::kFound ||
          !oms::DecodePosition(position_read.value, position) ||
          position.frozen_qty < order.leaves_qty) {
        return false;
      }
      position.frozen_qty -= order.leaves_qty;
      position.available_qty += order.leaves_qty;
      if (!transaction.Put(
              oms::PositionKey(order.account_id, order.symbol_id),
              oms::EncodePosition(position))) {
        return false;
      }
    }
    order.status = oms::OrderLedgerStatus::kCanceled;
    order.leaves_qty = 0;
    return transaction.Put(oms::OrderKey(order.order_id),
                           oms::EncodeOrder(order)) &&
           transaction.Commit() ==
               oms::LedgerTransaction::CommitStatus::kCommitted;
  }

  bool SettleTrade(const oms::TradeSettlementRequest& request) override {
    return settlement_.Settle(request).ok();
  }

 private:
  MemoryLedgerFactory& factory_;
  oms::SettlementEngine settlement_;
};

trading::DailyBarRecord MakeBar(
    std::chrono::year_month_day date, trading::Price open,
    trading::Price high, trading::Price low, trading::Price close) {
  return {
      .stock_code = "SH600000",
      .trade_date = date,
      .open = open,
      .high = high,
      .low = low,
      .close = close,
      .volume = 1'000'000,
      .vwap = close,
  };
}

tradebridge::AShareReplayOptions MakeOptions() {
  return {
      .start_date = std::chrono::year{2026} / 9 / 21,
      .end_date = std::chrono::year{2026} / 9 / 22,
      .instruments =
          {
              {
                  .stock_code = "SH600000",
                  .symbol_id = kSymbolId,
                  .limit_rate = std::nullopt,
              },
          },
      .buyer_account_id = kBuyerAccount,
      .seller_account_id = kSellerAccount,
      .self_trade_account_id = kBuyerAccount,
      .underfunded_account_id = kUnderfundedAccount,
      .first_req_id = 5'000'000,
  };
}

void SeedLedger(MemoryLedgerFactory& ledger) {
  ledger.Seed(
      oms::BalanceKey(kBuyerAccount),
      oms::EncodeAccountBalance({
          .available_cash = kBuyerCash,
          .frozen_cash = 0,
          .version = 0,
      }));
  ledger.Seed(
      oms::BalanceKey(kSellerAccount),
      oms::EncodeAccountBalance({
          .available_cash = 0,
          .frozen_cash = 0,
          .version = 0,
      }));
  ledger.Seed(
      oms::BalanceKey(kUnderfundedAccount),
      oms::EncodeAccountBalance({
          .available_cash = 0,
          .frozen_cash = 0,
          .version = 0,
      }));
  for (const trading::AccountId account :
       {kBuyerAccount, kSellerAccount, kUnderfundedAccount}) {
    const trading::Qty position =
        account == kSellerAccount ? kSellerPosition : 0;
    ledger.Seed(
        oms::PositionKey(account, kSymbolId),
        oms::EncodePosition({
            .available_qty = position,
            .frozen_qty = 0,
            .avg_cost =
                position > 0
                    ? trading::ToFixedPrice(10.0)
                    : 0,
        }));
  }
}

struct Harness {
  Harness()
      : allocator_(
            [this](std::uint32_t count, std::uint64_t* first_id) {
              return reserver_.Reserve(count, first_id);
            },
            64),
        working_(ledger_factory_),
        reports_(ledger_factory_),
        runtime_(config_client_, risk_config_, idempotency_,
                 allocator_, fees_, working_, reports_, trade_ids_,
                 {.initial_session_phase =
                      trading::SessionPhase::kPreOpen}) {}

  MemoryConfigClient config_client_;
  riskgate::RiskConfig risk_config_;
  MemoryIdempotencyStore idempotency_;
  MemoryIdReserver reserver_;
  raftpd::IdAllocator allocator_;
  MemoryFeeProvider fees_;
  MemoryLedgerFactory ledger_factory_;
  LedgerWorkingStore working_;
  LedgerReportSink reports_;
  MemoryTradeIdAllocator trade_ids_;
  tradebridge::TradingRuntime runtime_;
};

tradebridge::AuditAccountSnapshot InitialAccount(
    trading::AccountId account_id, std::int64_t cash,
    trading::Qty position) {
  return {
      .account_id = account_id,
      .available_cash = cash,
      .frozen_cash = 0,
      .positions =
          {
              {
                  kSymbolId,
                  {.available_qty = position, .frozen_qty = 0},
              },
          },
  };
}

std::string ResultPath() {
  const char* configured = std::getenv("TRADEBRIDGE_F3_4_RESULT_FILE");
  return configured == nullptr || *configured == '\0'
             ? "/home/hanwen/C++/TradeEngine/bridge/results/"
               "20261216-f34.json"
             : configured;
}

void WriteResultFile(
    const tradebridge::AShareReplayReport& replay,
    const tradebridge::SystemAuditReport& audit) {
  const std::filesystem::path path = ResultPath();
  std::error_code error;
  std::filesystem::create_directories(path.parent_path(), error);
  ASSERT_FALSE(error) << error.message();
  std::ofstream output(path);
  ASSERT_TRUE(output.is_open()) << path;
  output << "{\n"
         << "  \"feature\": \"F3.4\",\n"
         << "  \"bars_loaded\": " << replay.bars_loaded << ",\n"
         << "  \"orders_generated\": " << replay.orders_generated
         << ",\n"
         << "  \"orders_accepted\": " << replay.orders_accepted
         << ",\n"
         << "  \"orders_rejected\": " << replay.orders_rejected
         << ",\n"
         << "  \"session_transitions\": "
         << replay.session_transitions << ",\n"
         << "  \"auctions\": " << replay.auctions.size() << ",\n"
         << "  \"unexpected_results\": "
         << replay.unexpected_results << ",\n"
         << "  \"unexpected_auctions\": "
         << replay.unexpected_auctions << ",\n"
         << "  \"cash_conservation\": "
         << (audit.cash_conservation.passed ? "true" : "false")
         << ",\n"
         << "  \"position_conservation\": "
         << (audit.position_conservation.passed ? "true" : "false")
         << ",\n"
         << "  \"l2_mirror\": "
         << (audit.l2_mirror.passed ? "true" : "false") << ",\n"
         << "  \"kline_volume\": "
         << (audit.trade_volume.passed ? "true" : "false") << ",\n"
         << "  \"result\": \""
         << (replay.ok() && audit.ok() ? "PASS" : "FAIL")
         << "\"\n"
         << "}\n";
}

TEST(SessionAuctionIntegrationTest, ReplaysCompleteAShareTradingDay) {
  MemoryDailyBarSource source;
  source.bars_.push_back(MakeBar(
      std::chrono::year{2026} / 9 / 21,
      trading::ToFixedPrice(10.0), trading::ToFixedPrice(10.1),
      trading::ToFixedPrice(9.9), trading::ToFixedPrice(10.0)));
  source.bars_.push_back(MakeBar(
      std::chrono::year{2026} / 9 / 22,
      trading::ToFixedPrice(10.2), trading::ToFixedPrice(10.4),
      trading::ToFixedPrice(10.1), trading::ToFixedPrice(10.3)));

  tradebridge::AShareReplayDriver driver(MakeOptions(), source);
  ASSERT_TRUE(driver.Load()) << driver.error();
  ASSERT_EQ(driver.bars().size(), 1U);

  Harness harness;
  SeedLedger(harness.ledger_factory_);
  ASSERT_TRUE(driver.ApplyRiskConfig(harness.runtime_));
  ASSERT_TRUE(harness.runtime_.RegisterAccount(
      kBuyerAccount, kBuyerCash));
  ASSERT_TRUE(harness.runtime_.RegisterAccount(kSellerAccount, 0));
  ASSERT_TRUE(harness.runtime_.RegisterAccount(
      kUnderfundedAccount, 0));
  ASSERT_TRUE(harness.runtime_.SetAvailablePosition(
      kBuyerAccount, kSymbolId, 0));
  ASSERT_TRUE(harness.runtime_.SetAvailablePosition(
      kSellerAccount, kSymbolId, kSellerPosition));
  ASSERT_TRUE(harness.runtime_.SetAvailablePosition(
      kUnderfundedAccount, kSymbolId, 0));
  ASSERT_TRUE(harness.runtime_.Start());

  const tradebridge::AShareReplayReport replay =
      driver.Replay(harness.runtime_);
  EXPECT_EQ(harness.runtime_.session_phase(),
            trading::SessionPhase::kClosed);
  harness.runtime_.Shutdown();

  ASSERT_TRUE(replay.lifecycle_ok);
  EXPECT_EQ(replay.session_transitions, 5U);
  EXPECT_EQ(replay.orders_generated, 16U);
  EXPECT_EQ(replay.orders_accepted, 13U);
  EXPECT_EQ(replay.orders_rejected, 3U);
  EXPECT_EQ(replay.unexpected_results, 0U);
  EXPECT_EQ(replay.unexpected_auctions, 0U);
  ASSERT_EQ(replay.auctions.size(), 2U);
  EXPECT_EQ(replay.auctions[0].phase,
            trading::SessionPhase::kOpeningAuction);
  EXPECT_EQ(replay.auctions[0].equilibrium_price,
            trading::ToFixedPrice(10.2));
  EXPECT_GT(replay.auctions[0].executed_qty, 0);
  EXPECT_EQ(replay.auctions[1].phase,
            trading::SessionPhase::kClosingAuction);
  EXPECT_EQ(replay.auctions[1].equilibrium_price,
            trading::ToFixedPrice(10.3));
  EXPECT_GT(replay.auctions[1].executed_qty, 0);
  EXPECT_TRUE(replay.ok());

  const auto runtime_snapshot =
      harness.runtime_.CaptureAuditSnapshot();
  ASSERT_TRUE(runtime_snapshot.has_value());
  std::string ledger_error;
  const auto ledger_snapshot =
      tradebridge::SystemInvariantAuditor::CaptureLedger(
          harness.ledger_factory_, &ledger_error);
  ASSERT_TRUE(ledger_snapshot.has_value()) << ledger_error;

  const tradebridge::SystemAuditInput input{
      .initial_accounts =
          {
              InitialAccount(kBuyerAccount, kBuyerCash, 0),
              InitialAccount(kSellerAccount, 0, kSellerPosition),
              InitialAccount(kUnderfundedAccount, 0, 0),
          },
      .runtime = *runtime_snapshot,
      .ledger = *ledger_snapshot,
  };
  const tradebridge::SystemAuditReport audit =
      tradebridge::SystemInvariantAuditor::Audit(input);
  ASSERT_TRUE(audit.cash_conservation.passed)
      << audit.cash_conservation.detail;
  ASSERT_TRUE(audit.position_conservation.passed)
      << audit.position_conservation.detail;
  ASSERT_TRUE(audit.l2_mirror.passed)
      << audit.l2_mirror.detail
      << ", feed_bid_count="
      << runtime_snapshot->feedhub_l2.at(kSymbolId).bid_count
      << ", feed_ask_count="
      << runtime_snapshot->feedhub_l2.at(kSymbolId).ask_count
      << ", match_bid_count="
      << runtime_snapshot->matchcore_l2.at(kSymbolId).bid_count
      << ", match_ask_count="
      << runtime_snapshot->matchcore_l2.at(kSymbolId).ask_count
      << ", feed_frames=" << harness.runtime_.Stats().feed_frames
      << ", feed_gaps=" << harness.runtime_.Stats().feed_gaps
      << ", feed_overruns=" << harness.runtime_.Stats().feed_overruns;
  ASSERT_TRUE(audit.trade_volume.passed)
      << audit.trade_volume.detail;
  EXPECT_TRUE(audit.ok());
  WriteResultFile(replay, audit);
}

TEST(SessionAuctionIntegrationTest, EnforcesLifecycleControlOrder) {
  Harness harness;
  ASSERT_TRUE(harness.runtime_.Start());

  EXPECT_EQ(harness.runtime_.session_phase(),
            trading::SessionPhase::kPreOpen);
  EXPECT_FALSE(harness.runtime_.TransitionSession(
      trading::SessionPhase::kContinuous, 1));
  EXPECT_FALSE(harness.runtime_
                   .ExecuteCallAuction(kSymbolId, 100'000, 2)
                   .has_value());
  ASSERT_TRUE(harness.runtime_.TransitionSession(
      trading::SessionPhase::kOpeningAuction, 3));
  const auto empty_auction = harness.runtime_.ExecuteCallAuction(
      kSymbolId, 100'000, 4);
  ASSERT_TRUE(empty_auction.has_value());
  EXPECT_FALSE(empty_auction->equilibrium_price.has_value());
  EXPECT_EQ(empty_auction->executed_qty, 0);
  EXPECT_FALSE(harness.runtime_.TransitionSession(
      trading::SessionPhase::kClosed, 5));
  ASSERT_TRUE(harness.runtime_.TransitionSession(
      trading::SessionPhase::kContinuous, 6));
  harness.runtime_.Shutdown();

  EXPECT_FALSE(harness.runtime_.TransitionSession(
      trading::SessionPhase::kBreak, 7));
  EXPECT_FALSE(harness.runtime_
                   .ExecuteCallAuction(kSymbolId, 100'000, 8)
                   .has_value());
}

}  // namespace
