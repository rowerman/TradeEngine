#include "omsledger/storage/ledger_working_order_store.h"

#include <array>
#include <chrono>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>

#include "omsledger/clearing/ledger_records.h"

namespace oms {
namespace {

bool MatchesWorkingOrder(const OrderRecord& record,
                         const WorkingOrderCommit& commit) noexcept {
  return record.order_id == commit.command.order_id &&
         record.account_id == commit.command.account_id &&
         record.symbol_id == commit.command.symbol_id &&
         record.side == commit.command.side &&
         record.status == OrderLedgerStatus::kWorking &&
         record.orig_freeze_price ==
             (commit.command.side == trading::Side::kBuy
                  ? commit.orig_freeze_price
                  : 0) &&
         record.leaves_qty == commit.command.qty &&
         record.cum_qty == 0 && record.cumulative_notional == 0 &&
         record.avg_price == 0 && record.total_fee == 0 &&
         record.fee_terms == commit.fee_terms;
}

bool Retryable(LedgerReadStatus status) noexcept {
  return status == LedgerReadStatus::kRetryable;
}

void SleepBeforeRetry(const LedgerWorkingOrderStoreOptions& options) {
  if (options.retry_delay.count() > 0) {
    std::this_thread::sleep_for(options.retry_delay);
  }
}

}  // namespace

LedgerWorkingOrderStore::LedgerWorkingOrderStore(
    LedgerTransactionFactory& transaction_factory,
    LedgerWorkingOrderStoreOptions options)
    : transaction_factory_(transaction_factory), options_(options) {
  if (options_.max_attempts == 0) {
    throw std::invalid_argument("Working 事务最大尝试次数不能为 0");
  }
}

raftproxy::Task<OrderCommitStatus> LedgerWorkingOrderStore::CommitWorking(
    const WorkingOrderCommit& commit) {
  const std::array<WorkingOrderCommit, 1> batch{commit};
  co_return co_await CommitWorkingBatch(batch);
}

raftproxy::Task<OrderCommitStatus>
LedgerWorkingOrderStore::CommitWorkingBatch(
    std::span<const WorkingOrderCommit> commits) {
  if (commits.empty()) {
    co_return OrderCommitStatus::kCommitted;
  }

  for (std::uint32_t attempt = 1;
       attempt <= options_.max_attempts; ++attempt) {
    LedgerOpenResult opened = transaction_factory_.Begin();
    if (opened.status == LedgerOpenStatus::kRetryable) {
      if (attempt == options_.max_attempts) {
        break;
      }
      SleepBeforeRetry(options_);
      continue;
    }
    if (opened.status != LedgerOpenStatus::kOpened ||
        opened.transaction == nullptr) {
      SetError("无法开启 Working 事务: " + opened.message);
      co_return OrderCommitStatus::kError;
    }

    LedgerTransaction& transaction = *opened.transaction;
    bool changed = false;
    bool retryable = false;
    for (const WorkingOrderCommit& commit : commits) {
      LedgerReadResult existing =
          transaction.Get(OrderKey(commit.command.order_id));
      if (Retryable(existing.status)) {
        retryable = true;
        break;
      }
      if (existing.status == LedgerReadStatus::kFound) {
        OrderRecord record;
        if (!DecodeOrder(existing.value, record) ||
            !MatchesWorkingOrder(record, commit)) {
          SetError("同一订单存在不一致的 Working 记录");
          co_return OrderCommitStatus::kError;
        }
        // 日志重放命中已提交订单时直接跳过，避免重复冻结。
        continue;
      }
      if (existing.status != LedgerReadStatus::kNotFound) {
        SetError("订单 Working 状态读取失败: " + existing.message);
        co_return OrderCommitStatus::kError;
      }

      if (commit.command.side == trading::Side::kBuy) {
        LedgerReadResult read =
            transaction.Get(BalanceKey(commit.command.account_id));
        if (read.status == LedgerReadStatus::kRetryable ||
            read.status == LedgerReadStatus::kNotFound) {
          retryable = true;
          break;
        }
        AccountBalanceRecord balance;
        if (read.status != LedgerReadStatus::kFound ||
            !DecodeAccountBalance(read.value, balance) ||
            commit.frozen_cash < 0 ||
            balance.available_cash < commit.frozen_cash) {
          SetError("买单账户余额读取或冻结校验失败");
          co_return OrderCommitStatus::kError;
        }
        balance.available_cash -= commit.frozen_cash;
        balance.frozen_cash += commit.frozen_cash;
        ++balance.version;
        if (!transaction.Put(
                BalanceKey(commit.command.account_id),
                EncodeAccountBalance(balance))) {
          SetError("买单账户余额写缓冲失败");
          co_return OrderCommitStatus::kError;
        }
      } else {
        LedgerReadResult read = transaction.Get(PositionKey(
            commit.command.account_id, commit.command.symbol_id));
        if (read.status == LedgerReadStatus::kRetryable ||
            read.status == LedgerReadStatus::kNotFound) {
          retryable = true;
          break;
        }
        PositionRecord position;
        if (read.status != LedgerReadStatus::kFound ||
            !DecodePosition(read.value, position) ||
            position.available_qty < commit.command.qty) {
          SetError("卖单持仓读取或冻结校验失败");
          co_return OrderCommitStatus::kError;
        }
        position.available_qty -= commit.command.qty;
        position.frozen_qty += commit.command.qty;
        if (!transaction.Put(
                PositionKey(commit.command.account_id,
                            commit.command.symbol_id),
                EncodePosition(position))) {
          SetError("卖单持仓写缓冲失败");
          co_return OrderCommitStatus::kError;
        }
      }

      const OrderRecord record{
          .order_id = commit.command.order_id,
          .account_id = commit.command.account_id,
          .symbol_id = commit.command.symbol_id,
          .side = commit.command.side,
          .status = OrderLedgerStatus::kWorking,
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
      if (!transaction.Put(OrderKey(record.order_id),
                           EncodeOrder(record))) {
        SetError("订单 Working 记录写缓冲失败");
        co_return OrderCommitStatus::kError;
      }
      changed = true;
    }

    if (retryable) {
      if (attempt == options_.max_attempts) {
        break;
      }
      SleepBeforeRetry(options_);
      continue;
    }
    if (!changed) {
      co_return OrderCommitStatus::kCommitted;
    }

    const LedgerTransaction::CommitStatus commit_status =
        transaction.Commit();
    if (commit_status ==
        LedgerTransaction::CommitStatus::kCommitted) {
      co_return OrderCommitStatus::kCommitted;
    }
    if (commit_status ==
        LedgerTransaction::CommitStatus::kRetryable) {
      if (attempt == options_.max_attempts) {
        break;
      }
      SleepBeforeRetry(options_);
      continue;
    }
    SetError("Working 批量事务提交返回存储错误");
    co_return OrderCommitStatus::kError;
  }

  SetError("Working 事务重试耗尽");
  co_return OrderCommitStatus::kError;
}

std::string LedgerWorkingOrderStore::Error() const {
  std::lock_guard lock(error_mutex_);
  return error_;
}

void LedgerWorkingOrderStore::SetError(std::string error) {
  std::lock_guard lock(error_mutex_);
  error_ = std::move(error);
}

}  // namespace oms
