#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "omsledger/clearing/ledger_records.h"
#include "omsledger/clearing/settlement_engine.h"
#include "raftkv/common/status.h"
#include "raftpd/metadata/id_allocator.h"
#include "tradebridge/audit/system_invariant_auditor.h"
#include "tradebridge/runtime/trading_runtime.h"

namespace {

constexpr trading::AccountId kBuyerAccount = 1;
constexpr trading::AccountId kSellerAccount = 2;
constexpr trading::SymbolId kSymbolId = 7;
constexpr std::int64_t kBuyerInitialCash = 1'000'000'000'000;
constexpr trading::Qty kSellerInitialQty = 50'000;
constexpr trading::Price kTradePrice = 100'000;
constexpr std::size_t kDefaultOrderCount = 100'000;
constexpr std::size_t kPairsPerBatch = 2'000;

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
      : factory_(factory),
        lock_(std::move(lock)) {}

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

  const std::string* Find(std::string_view key) {
    std::lock_guard lock(mutex_);
    const auto iterator = entries_.find(std::string(key));
    return iterator == entries_.end() ? nullptr : &iterator->second;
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
    return {
        .status = oms::LedgerReadStatus::kFound,
        .value = local->second,
        .message = {},
    };
  }
  const auto stored = factory_.entries_.find(copied_key);
  if (stored == factory_.entries_.end()) {
    return {
        .status = oms::LedgerReadStatus::kNotFound,
        .value = {},
        .message = {},
    };
  }
  return {
      .status = oms::LedgerReadStatus::kFound,
      .value = stored->second,
      .message = {},
  };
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
    result.entries.push_back(
        {.key = key,
         .value = write == writes_.end() ? stored_value
                                         : write->second});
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

riskgate::RiskConfig MakeRiskConfig() {
  riskgate::RiskConfig config;
  config.max_order_qty = 1'000'000;
  config.max_order_notional = 1'000'000'000'000;
  config.max_orders_per_sec = 1'000'000;
  config.max_cancels_per_sec = 1'000'000;
  config.max_cancel_ratio_bps = 10'000;
  config.min_cancel_ratio_samples = 10;
  config.symbol_limits.emplace(
      kSymbolId,
      riskgate::SymbolLimitConfig{
          .prev_close_price = kTradePrice,
          .upper_limit_price = 110'000,
          .lower_limit_price = 90'000,
          .tick_size = trading::kPriceTick,
      });
  return config;
}

struct RuntimeHarness {
  RuntimeHarness()
      : allocator_(
            [this](std::uint32_t count, std::uint64_t* first_id) {
              return reserver_.Reserve(count, first_id);
            },
            64),
        working_(ledger_factory_),
        reports_(ledger_factory_),
        runtime_(config_client_, config_, idempotency_, allocator_,
                 fees_, working_, reports_, trade_ids_) {}

  void SeedLedger() {
    ledger_factory_.Seed(
        oms::BalanceKey(kBuyerAccount),
        oms::EncodeAccountBalance({
            .available_cash = kBuyerInitialCash,
            .frozen_cash = 0,
            .version = 0,
        }));
    ledger_factory_.Seed(
        oms::BalanceKey(kSellerAccount),
        oms::EncodeAccountBalance({
            .available_cash = 0,
            .frozen_cash = 0,
            .version = 0,
        }));
    ledger_factory_.Seed(
        oms::PositionKey(kBuyerAccount, kSymbolId),
        oms::EncodePosition({
            .available_qty = 0,
            .frozen_qty = 0,
            .avg_cost = 0,
        }));
    ledger_factory_.Seed(
        oms::PositionKey(kSellerAccount, kSymbolId),
        oms::EncodePosition({
            .available_qty = kSellerInitialQty,
            .frozen_qty = 0,
            .avg_cost = kTradePrice,
        }));
  }

  MemoryConfigClient config_client_;
  riskgate::RiskConfig config_{MakeRiskConfig()};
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

tradebridge::AuditAccountSnapshot SnapshotAccount(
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

feedhub::L2Snapshot MakeL2(trading::Qty bid_qty,
                          trading::Qty ask_qty) {
  feedhub::L2Snapshot snapshot{
      .symbol_id = kSymbolId,
      .bid_count = bid_qty == 0 ? 0U : 1U,
      .ask_count = ask_qty == 0 ? 0U : 1U,
  };
  if (bid_qty != 0) {
    snapshot.bids[0] = {
        .price = 99'900,
        .total_qty = bid_qty,
        .order_count = 1,
    };
  }
  if (ask_qty != 0) {
    snapshot.asks[0] = {
        .price = 100'100,
        .total_qty = ask_qty,
        .order_count = 1,
    };
  }
  return snapshot;
}

tradebridge::SystemAuditInput MakeConsistentInput() {
  tradebridge::SystemAuditInput input;
  input.initial_accounts = {
      SnapshotAccount(kBuyerAccount, 1'050, 0),
      SnapshotAccount(kSellerAccount, 0, 100),
  };
  input.runtime.risk_accounts = {
      SnapshotAccount(kBuyerAccount, 1'000, 0),
      SnapshotAccount(kSellerAccount, 0, 100),
  };
  input.ledger.accounts = input.runtime.risk_accounts;
  input.runtime.feedhub_l2[kSymbolId] = MakeL2(100, 0);
  input.runtime.matchcore_l2[kSymbolId] = MakeL2(100, 0);
  input.runtime.feedhub_trade_qty[kSymbolId] = 50;
  input.runtime.matchcore_trade_qty[kSymbolId] = 50;
  input.ledger.trade_qty[kSymbolId] = 50;
  input.ledger.total_fees = 50;
  return input;
}

bool SubmitAccepted(tradebridge::TradingRuntime& runtime,
                    oms::OrderSubmitRequest request) {
  return runtime.Submit(std::move(request)).get().status ==
         oms::OrderPipelineStatus::kAccepted;
}

oms::OrderSubmitRequest NewOrder(
    std::uint64_t req_id, trading::AccountId account_id,
    trading::Side side, trading::OrderType order_type,
    trading::Price price) {
  return {
      .client_order_id = "audit-" + std::to_string(req_id),
      .command =
          trading::OrderCommand{
              .req_id = req_id,
              .cmd_type = trading::CmdType::kNewOrder,
              .side = side,
              .order_type = order_type,
              .symbol_id = kSymbolId,
              .order_id = 0,
              .account_id = account_id,
              .price = price,
              .qty = 1,
              .timestamp_ns = 1'765'000'000'000'000'000ULL +
                              req_id,
          },
  };
}

void WaitForEmptyAsks(tradebridge::TradingRuntime& runtime) {
  while (true) {
    const auto snapshot = runtime.GetL2Snapshot(kSymbolId);
    if (!snapshot.has_value() || snapshot->ask_count == 0) {
      return;
    }
    std::this_thread::yield();
  }
}

std::string ResultPath() {
  const char* configured =
      std::getenv("TRADEBRIDGE_F2_2_RESULT_FILE");
  return configured == nullptr || *configured == '\0'
             ? "tradebridge_f2_2_result.json"
             : configured;
}

std::size_t OrderCount() {
  const char* configured =
      std::getenv("TRADEBRIDGE_F2_2_ORDER_COUNT");
  if (configured == nullptr || *configured == '\0') {
    return kDefaultOrderCount;
  }
  const std::string value(configured);
  std::size_t parsed = 0;
  const auto result = std::from_chars(
      value.data(), value.data() + value.size(), parsed);
  if (result.ec != std::errc{} ||
      result.ptr != value.data() + value.size() ||
      parsed < 2 || parsed % 2 != 0) {
    return kDefaultOrderCount;
  }
  return parsed;
}

void WriteResultFile(const tradebridge::SystemAuditReport& report,
                     const tradebridge::TradingRuntimeStats& stats,
                     std::size_t orders_submitted) {
  const std::filesystem::path path = ResultPath();
  std::error_code error;
  if (!path.parent_path().empty()) {
    std::filesystem::create_directories(path.parent_path(), error);
    ASSERT_FALSE(error) << error.message();
  }
  std::ofstream output(path);
  ASSERT_TRUE(output.is_open()) << path;
  output << "{\n"
         << "  \"feature\": \"F2.2\",\n"
         << "  \"orders_submitted\": " << orders_submitted << ",\n"
         << "  \"feed_trades\": " << stats.feed_trades << ",\n"
         << "  \"last_feed_seq_num\": " << stats.last_feed_seq_num
         << ",\n"
         << "  \"inv_1_cash\": "
         << (report.cash_conservation.passed ? "true" : "false")
         << ",\n"
         << "  \"inv_2_position\": "
         << (report.position_conservation.passed ? "true" : "false")
         << ",\n"
         << "  \"inv_3_l2\": "
         << (report.l2_mirror.passed ? "true" : "false") << ",\n"
         << "  \"inv_4_volume\": "
         << (report.trade_volume.passed ? "true" : "false") << ",\n"
         << "  \"result\": \"" << (report.ok() ? "PASS" : "FAIL")
         << "\"\n"
         << "}\n";
}

TEST(SystemInvariantAuditorTest, AcceptsConsistentSnapshot) {
  const tradebridge::SystemAuditReport report =
      tradebridge::SystemInvariantAuditor::Audit(
          MakeConsistentInput());
  EXPECT_TRUE(report.ok());
  EXPECT_TRUE(report.cash_conservation.passed);
  EXPECT_TRUE(report.position_conservation.passed);
  EXPECT_TRUE(report.l2_mirror.passed);
  EXPECT_TRUE(report.trade_volume.passed);
}

TEST(SystemInvariantAuditorTest, DetectsCashMismatch) {
  tradebridge::SystemAuditInput input = MakeConsistentInput();
  input.runtime.risk_accounts[0].available_cash -= 1;
  input.ledger.accounts[0].available_cash -= 1;
  const auto report = tradebridge::SystemInvariantAuditor::Audit(input);
  EXPECT_FALSE(report.cash_conservation.passed);
  EXPECT_TRUE(report.position_conservation.passed);
}

TEST(SystemInvariantAuditorTest, DetectsPositionMismatch) {
  tradebridge::SystemAuditInput input = MakeConsistentInput();
  input.runtime.risk_accounts[1].positions[kSymbolId].available_qty -= 1;
  input.ledger.accounts[1].positions[kSymbolId].available_qty -= 1;
  const auto report = tradebridge::SystemInvariantAuditor::Audit(input);
  EXPECT_TRUE(report.cash_conservation.passed);
  EXPECT_FALSE(report.position_conservation.passed);
}

TEST(SystemInvariantAuditorTest, DetectsL2Mismatch) {
  tradebridge::SystemAuditInput input = MakeConsistentInput();
  input.runtime.feedhub_l2[kSymbolId].bids[0].total_qty += 1;
  const auto report = tradebridge::SystemInvariantAuditor::Audit(input);
  EXPECT_FALSE(report.l2_mirror.passed);
}

TEST(SystemInvariantAuditorTest, DetectsVolumeMismatch) {
  tradebridge::SystemAuditInput input = MakeConsistentInput();
  input.runtime.matchcore_trade_qty[kSymbolId] -= 1;
  const auto report = tradebridge::SystemInvariantAuditor::Audit(input);
  EXPECT_FALSE(report.trade_volume.passed);
}

TEST(SystemInvariantAuditorTest, DetectsAccountSetMismatch) {
  tradebridge::SystemAuditInput input = MakeConsistentInput();
  input.initial_accounts[0].account_id = 99;
  const auto report = tradebridge::SystemInvariantAuditor::Audit(input);
  EXPECT_FALSE(report.cash_conservation.passed);
  EXPECT_FALSE(report.position_conservation.passed);
}

TEST(SystemInvariantAuditorTest, AuditsSyntheticOrderStream) {
  RuntimeHarness harness;
  harness.SeedLedger();
  ASSERT_TRUE(harness.runtime_.RegisterAccount(
      kBuyerAccount, kBuyerInitialCash));
  ASSERT_TRUE(harness.runtime_.RegisterAccount(kSellerAccount, 0));
  ASSERT_TRUE(harness.runtime_.SetAvailablePosition(
      kBuyerAccount, kSymbolId, 0));
  ASSERT_TRUE(harness.runtime_.SetAvailablePosition(
      kSellerAccount, kSymbolId, kSellerInitialQty));
  ASSERT_TRUE(harness.runtime_.Start());

  const std::size_t order_count = OrderCount();
  std::uint64_t req_id = 1;
  for (std::size_t trade_index = 0;
       trade_index < order_count / 2; ++trade_index) {
    ASSERT_TRUE(SubmitAccepted(
        harness.runtime_,
        NewOrder(req_id++, kSellerAccount, trading::Side::kSell,
                 trading::OrderType::kLimit, kTradePrice)));
    ASSERT_TRUE(SubmitAccepted(
        harness.runtime_,
        NewOrder(req_id++, kBuyerAccount, trading::Side::kBuy,
                 trading::OrderType::kMarket, 0)));
    if ((trade_index + 1) % kPairsPerBatch == 0) {
      WaitForEmptyAsks(harness.runtime_);
    }
  }
  WaitForEmptyAsks(harness.runtime_);
  harness.runtime_.Shutdown();

  const auto runtime_snapshot =
      harness.runtime_.CaptureAuditSnapshot();
  ASSERT_TRUE(runtime_snapshot.has_value());
  std::string ledger_error;
  const auto ledger_snapshot =
      tradebridge::SystemInvariantAuditor::CaptureLedger(
          harness.ledger_factory_, &ledger_error);
  ASSERT_TRUE(ledger_snapshot.has_value()) << ledger_error;

  tradebridge::SystemAuditInput input{
      .initial_accounts =
          {
              SnapshotAccount(kBuyerAccount, kBuyerInitialCash, 0),
              SnapshotAccount(kSellerAccount, 0, kSellerInitialQty),
          },
      .runtime = *runtime_snapshot,
      .ledger = *ledger_snapshot,
  };
  const tradebridge::SystemAuditReport report =
      tradebridge::SystemInvariantAuditor::Audit(input);
  ASSERT_TRUE(report.cash_conservation.passed)
      << report.cash_conservation.detail;
  ASSERT_TRUE(report.position_conservation.passed)
      << report.position_conservation.detail;
  ASSERT_TRUE(report.l2_mirror.passed) << report.l2_mirror.detail;
  ASSERT_TRUE(report.trade_volume.passed)
      << report.trade_volume.detail;
  EXPECT_TRUE(report.ok());
  WriteResultFile(report, harness.runtime_.Stats(), order_count);
}

}  // namespace
