#include "omsledger/clearing/settlement_engine.h"

#include <algorithm>
#include <condition_variable>
#include <coroutine>
#include <exception>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "raftkv/net/event_loop.h"
#include "raftproxy/route/pd_client.h"
#include "raftproxy/route/region_cache.h"
#include "raftproxy/storage_client/kv_backend_client.h"
#include "raftproxy/txn/lock_resolver.h"
#include "raftproxy/txn/txn_context.h"
#include "raftproxy/txn/txn_coordinator.h"

namespace oms {
namespace {

using raftproxy::StatusOr;
using raftproxy::Task;

template <typename T>
struct Completion {
  std::promise<T> promise;
};

template <typename T>
Task<T> SignalCompletion(Task<T> task,
                         std::shared_ptr<Completion<T>> completion) {
  try {
    T result = co_await std::move(task);
    completion->promise.set_value(result);
    co_return result;
  } catch (...) {
    completion->promise.set_exception(std::current_exception());
    throw;
  }
}

class TsoTimestampOracle final : public raftproxy::TxnTimestampOracle {
 public:
  explicit TsoTimestampOracle(raftproxy::TsoClient* client)
      : client_(client) {}

  Task<StatusOr<std::uint64_t>> GetTimestamp() override {
    co_return co_await client_->GetTimestamp();
  }

 private:
  raftproxy::TsoClient* client_;
};

bool IsRetryable(const raftkv::Status& status) noexcept {
  if (status.code() == raftkv::Code::kNotFound ||
      status.code() == raftkv::Code::kNotLeader ||
      status.code() == raftkv::Code::kTimeout ||
      status.code() == raftkv::Code::kIOError) {
    return true;
  }
  return status.code() == raftkv::Code::kInvalidArgument &&
         (status.message() == "raft node is not running" ||
          status.message() == "raft event sink is closed");
}

class RaftProxyTransactionFactory;

class RaftProxyTransactionFactoryImpl {
 public:
  explicit RaftProxyTransactionFactoryImpl(
      const RaftProxyTransactionOptions& options)
      : loop_(),
        pd_client_(&loop_, MakePdOptions(options)),
        tso_client_(&loop_, MakePdOptions(options)),
        region_cache_(&loop_, &pd_client_),
        kv_client_(&loop_, &region_cache_,
                   MakeKvOptions(options)),
        txn_backend_(&region_cache_, &kv_client_),
        lock_resolver_(&txn_backend_),
        timestamp_oracle_(&tso_client_),
        coordinator_(
            &timestamp_oracle_, &txn_backend_, &lock_resolver_,
            MakeCoordinatorOptions(options)) {}

  template <typename T>
  T RunTask(Task<T> task) {
    auto completion = std::make_shared<Completion<T>>();
    std::future<T> future = completion->promise.get_future();
    auto root = std::make_shared<Task<T>>(
        SignalCompletion(std::move(task), completion));

    {
      std::lock_guard lock{active_tasks_mutex_};
      active_tasks_.push_back(root);
    }
    loop_.RunInLoop([root] { root->Resume(); });

    try {
      T result = future.get();
      QueueTaskCleanup(root);
      return result;
    } catch (...) {
      QueueTaskCleanup(root);
      throw;
    }
  }

  raftkv::EventLoop loop_;
  raftproxy::PdClient pd_client_;
  raftproxy::TsoClient tso_client_;
  raftproxy::RegionCache region_cache_;
  raftproxy::KvBackendClient kv_client_;
  raftproxy::KvTxnBackend txn_backend_;
  raftproxy::LockResolver lock_resolver_;
  TsoTimestampOracle timestamp_oracle_;
  raftproxy::TxnCoordinator coordinator_;

 private:
  static raftproxy::PdClientOptions MakePdOptions(
      const RaftProxyTransactionOptions& options) {
    raftproxy::PdClientOptions result;
    result.endpoint = options.pd_endpoint;
    result.rpc_timeout_ms = options.rpc_timeout_ms;
    result.max_attempts = options.max_attempts;
    return result;
  }

  static raftproxy::KvBackendClientOptions MakeKvOptions(
      const RaftProxyTransactionOptions& options) {
    raftproxy::KvBackendClientOptions result;
    result.rpc_timeout_ms = options.rpc_timeout_ms;
    result.max_attempts = options.max_attempts;
    result.initial_backoff_ms = options.initial_backoff_ms;
    result.max_backoff_ms = options.max_backoff_ms;
    return result;
  }

  static raftproxy::TxnCoordinatorOptions MakeCoordinatorOptions(
      const RaftProxyTransactionOptions& options) {
    raftproxy::TxnCoordinatorOptions result;
    result.lock_ttl_ms = options.lock_ttl_ms;
    return result;
  }

  template <typename T>
  void QueueTaskCleanup(std::shared_ptr<Task<T>> root) {
    loop_.RunInLoop([this, root = std::move(root)] {
      std::lock_guard lock{active_tasks_mutex_};
      const std::shared_ptr<void> target = root;
      const auto found =
          std::find(active_tasks_.begin(), active_tasks_.end(),
                    target);
      if (found != active_tasks_.end()) {
        active_tasks_.erase(found);
      }
    });
  }

  std::mutex active_tasks_mutex_;
  std::vector<std::shared_ptr<void>> active_tasks_;
};

class RaftProxyLedgerTransaction final : public LedgerTransaction {
 public:
  explicit RaftProxyLedgerTransaction(
      RaftProxyTransactionFactoryImpl& factory)
      : factory_(factory),
        context_(&factory.timestamp_oracle_, &factory.txn_backend_,
                 &factory.lock_resolver_) {}

  raftkv::Status Begin() {
    return factory_.RunTask(context_.Begin());
  }

  LedgerReadResult Get(std::string_view key) override {
    StatusOr<raftproxy::TxnGetResult> result =
        factory_.RunTask(context_.Get(key));
    if (!result.ok()) {
      return MapReadFailure(result.status());
    }
    if (!result.value().found) {
      return {
          .status = LedgerReadStatus::kNotFound,
          .value = {},
          .message = {},
      };
    }
    return {
        .status = LedgerReadStatus::kFound,
        .value = std::move(result).value().value,
        .message = {},
    };
  }

  bool Put(std::string_view key, std::string value) override {
    return context_.Set(key, value).ok();
  }

  CommitStatus Commit() override {
    return factory_.RunTask(CommitAsync());
  }

 private:
  Task<CommitStatus> CommitAsync() {
    raftkv::Status prewrite =
        co_await factory_.coordinator_.Prewrite(&context_);
    if (!prewrite.ok()) {
      const CommitStatus status = MapCommitFailure(prewrite);
      static_cast<void>(context_.MarkRolledBack());
      co_return status;
    }

    raftkv::Status committed =
        co_await factory_.coordinator_.Commit(&context_);
    if (committed.ok()) {
      co_return CommitStatus::kCommitted;
    }
    if (context_.active()) {
      static_cast<void>(context_.MarkRolledBack());
    }
    co_return MapCommitFailure(committed);
  }

  static LedgerReadResult MapReadFailure(raftkv::Status status) {
    return {
        .status = IsRetryable(status)
                      ? LedgerReadStatus::kRetryable
                      : LedgerReadStatus::kStorageError,
        .value = {},
        .message = status.ToString(),
    };
  }

  static CommitStatus MapCommitFailure(raftkv::Status status) {
    return IsRetryable(status) ? CommitStatus::kRetryable
                               : CommitStatus::kStorageError;
  }

  RaftProxyTransactionFactoryImpl& factory_;
  raftproxy::TxnContext context_;
};

class RaftProxyTransactionFactory final
    : public LedgerTransactionFactory {
 public:
  explicit RaftProxyTransactionFactory(
      RaftProxyTransactionOptions options) {
    loop_thread_ = std::jthread(
        [this, options = std::move(options)]() mutable {
          try {
            auto implementation =
                std::make_unique<RaftProxyTransactionFactoryImpl>(
                    options);
            RaftProxyTransactionFactoryImpl* const loop_impl =
                implementation.get();
            {
              std::lock_guard lock{init_mutex_};
              implementation_ = std::move(implementation);
              initialized_ = true;
            }
            init_cv_.notify_all();
            loop_impl->loop_.Loop();
          } catch (...) {
            {
              std::lock_guard lock{init_mutex_};
              init_error_ = std::current_exception();
              initialized_ = true;
            }
            init_cv_.notify_all();
          }
          std::lock_guard lock{init_mutex_};
          implementation_.reset();
        });

    std::unique_lock lock{init_mutex_};
    init_cv_.wait(lock, [this] { return initialized_; });
    if (init_error_) {
      std::rethrow_exception(init_error_);
    }
  }

  ~RaftProxyTransactionFactory() override {
    RaftProxyTransactionFactoryImpl* implementation = nullptr;
    {
      std::lock_guard lock{init_mutex_};
      implementation = implementation_.get();
    }
    if (implementation != nullptr) {
      implementation->loop_.Quit();
    }
  }

  LedgerOpenResult Begin() override {
    RaftProxyTransactionFactoryImpl* implementation = nullptr;
    {
      std::lock_guard lock{init_mutex_};
      implementation = implementation_.get();
    }
    if (implementation == nullptr) {
      return {
          .status = LedgerOpenStatus::kStorageError,
          .message = "事务工厂尚未初始化",
          .transaction = nullptr,
      };
    }

    auto transaction =
        std::make_unique<RaftProxyLedgerTransaction>(*implementation);
    const raftkv::Status status = transaction->Begin();
    if (status.ok()) {
      return {
          .status = LedgerOpenStatus::kOpened,
          .message = {},
          .transaction = std::move(transaction),
      };
    }
    return {
        .status = IsRetryable(status)
                      ? LedgerOpenStatus::kRetryable
                      : LedgerOpenStatus::kStorageError,
        .message = status.ToString(),
        .transaction = nullptr,
    };
  }

 private:
  std::mutex init_mutex_;
  std::condition_variable init_cv_;
  bool initialized_{false};
  std::exception_ptr init_error_;
  std::unique_ptr<RaftProxyTransactionFactoryImpl> implementation_;
  std::jthread loop_thread_;
};

}  // namespace

std::unique_ptr<LedgerTransactionFactory>
CreateRaftProxyTransactionFactory(
    RaftProxyTransactionOptions options) {
  if (options.pd_endpoint.empty() || options.rpc_timeout_ms == 0 ||
      options.max_attempts == 0 ||
      options.max_backoff_ms < options.initial_backoff_ms ||
      options.lock_ttl_ms == 0) {
    throw std::invalid_argument("RaftProxy 事务配置非法");
  }
  return std::make_unique<RaftProxyTransactionFactory>(
      std::move(options));
}

}  // namespace oms
