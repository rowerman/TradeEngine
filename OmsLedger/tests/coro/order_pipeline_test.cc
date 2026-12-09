#include "omsledger/coro/order_pipeline.h"

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <numeric>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "raftkv/common/status.h"
#include "raftpd/metadata/id_allocator.h"

namespace {

class MemoryIdempotencyStore final : public oms::IdempotencyStore {
 public:
  oms::IdempotencyReadStatus Get(
      std::string_view key, std::string* value) override {
    std::lock_guard lock(mutex_);
    if (fail_read) {
      return oms::IdempotencyReadStatus::kError;
    }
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
    if (fail_write) {
      return oms::IdempotencyInsertStatus::kError;
    }
    const auto [iterator, inserted] =
        values_.emplace(std::string(key), std::string(value));
    if (!inserted) {
      if (existing_value != nullptr) {
        *existing_value = iterator->second;
      }
      return oms::IdempotencyInsertStatus::kAlreadyExists;
    }
    return oms::IdempotencyInsertStatus::kInserted;
  }

  std::size_t size() const {
    std::lock_guard lock(mutex_);
    return values_.size();
  }

  bool fail_read{false};
  bool fail_write{false};

 private:
  mutable std::mutex mutex_;
  std::unordered_map<std::string, std::string> values_;
};

class MemoryIdReserver {
 public:
  raftkv::Status Reserve(std::uint32_t count,
                         std::uint64_t* first_id) {
    std::lock_guard lock(mutex_);
    if (fail) {
      return raftkv::Status::IOError("injected allocation failure");
    }
    if (count == 0 || first_id == nullptr) {
      return raftkv::Status::InvalidArgument("invalid reservation");
    }
    *first_id = next_id_;
    next_id_ += count;
    allocated_count_ += count;
    return raftkv::Status::OK();
  }

  std::uint64_t allocated_count() const {
    std::lock_guard lock(mutex_);
    return allocated_count_;
  }

  bool fail{false};

 private:
  mutable std::mutex mutex_;
  std::uint64_t next_id_{1};
  std::uint64_t allocated_count_{0};
};

class MemoryFeeProvider final : public oms::OrderFeeTermsProvider {
 public:
  std::optional<trading::OrderFeeTerms> Resolve(
      const trading::OrderCommand&) override {
    std::lock_guard lock(mutex_);
    ++calls_;
    if (unavailable) {
      return std::nullopt;
    }
    return terms;
  }

  int calls() const {
    std::lock_guard lock(mutex_);
    return calls_;
  }

  trading::OrderFeeTerms terms{
      .maker_fee_rate_ppm = 20,
      .taker_fee_rate_ppm = 50,
  };
  bool unavailable{false};

 private:
  mutable std::mutex mutex_;
  int calls_{0};
};

class MemoryWorkingStore final : public oms::OrderWorkingStore {
 public:
  raftproxy::Task<oms::OrderCommitStatus> CommitWorking(
      const oms::WorkingOrderCommit& commit) override {
    std::lock_guard lock(mutex_);
    ++calls_;
    commits_.push_back(commit);
    co_return fail ? oms::OrderCommitStatus::kError
                   : oms::OrderCommitStatus::kCommitted;
  }

  std::size_t calls() const {
    std::lock_guard lock(mutex_);
    return calls_;
  }

  std::vector<oms::WorkingOrderCommit> commits() const {
    std::lock_guard lock(mutex_);
    return commits_;
  }

  bool fail{false};

 private:
  mutable std::mutex mutex_;
  std::size_t calls_{0};
  std::vector<oms::WorkingOrderCommit> commits_;
};

class MemoryMatchCoreSink final : public oms::MatchCoreCommandSink {
 public:
  bool Publish(const trading::OrderCommand& command) override {
    std::lock_guard lock(mutex_);
    ++calls_;
    commands_.push_back(command);
    return !fail;
  }

  std::size_t calls() const {
    std::lock_guard lock(mutex_);
    return calls_;
  }

  std::vector<trading::OrderCommand> commands() const {
    std::lock_guard lock(mutex_);
    return commands_;
  }

  bool fail{false};

 private:
  mutable std::mutex mutex_;
  std::size_t calls_{0};
  std::vector<trading::OrderCommand> commands_;
};

class FakeRiskGate {
 public:
  bool Submit(const trading::RiskOrderRequest& request) {
    std::lock_guard lock(mutex_);
    ++calls_;
    if (fail_submit) {
      return false;
    }
    requests_.insert_or_assign(request.command.req_id, request);
    return true;
  }

  std::optional<trading::RiskOrderRequest> Find(
      std::uint64_t req_id) const {
    std::lock_guard lock(mutex_);
    const auto iterator = requests_.find(req_id);
    if (iterator == requests_.end()) {
      return std::nullopt;
    }
    return iterator->second;
  }

  int calls() const {
    std::lock_guard lock(mutex_);
    return calls_;
  }

  bool fail_submit{false};

 private:
  mutable std::mutex mutex_;
  int calls_{0};
  std::unordered_map<std::uint64_t, trading::RiskOrderRequest> requests_;
};

oms::OrderSubmitRequest MakeNewOrder(
    std::uint64_t req_id, std::string client_order_id) {
  return {
      .client_order_id = std::move(client_order_id),
      .command =
          trading::OrderCommand{
              .req_id = req_id,
              .cmd_type = trading::CmdType::kNewOrder,
              .side = trading::Side::kBuy,
              .order_type = trading::OrderType::kLimit,
              .symbol_id = 7,
              .order_id = 0,
              .account_id = req_id % 31 + 1,
              .price = 10'000,
              .qty = 100,
              .timestamp_ns = req_id,
          },
  };
}

oms::OrderSubmitRequest MakeCancelOrder(
    std::uint64_t req_id, trading::OrderId target_order_id) {
  return {
      .client_order_id = {},
      .command =
          trading::OrderCommand{
              .req_id = req_id,
              .cmd_type = trading::CmdType::kCancelOrder,
              .side = trading::Side::kBuy,
              .order_type = trading::OrderType::kLimit,
              .symbol_id = 7,
              .order_id = target_order_id,
              .account_id = req_id % 31 + 1,
              .price = 10'000,
              .qty = 100,
              .timestamp_ns = req_id,
          },
  };
}

trading::RiskDecision MakeDecision(
    const trading::RiskOrderRequest& request, bool approved) {
  const trading::OrderCommand& command = request.command;
  const trading::Price risk_price =
      command.price > 0 ? command.price : 10'000;
  return trading::RiskDecision{
      .req_id = command.req_id,
      .order_id = command.order_id,
      .account_id = command.account_id,
      .risk_price = risk_price,
      .approved_qty = approved ? command.qty : 0,
      .frozen_amount =
          approved && command.side == trading::Side::kBuy
              ? risk_price * command.qty
              : 0,
      .cmd_type = command.cmd_type,
      .approved = approved,
      .reject_reason = approved
                          ? trading::RejectReason::kNone
                          : trading::RejectReason::kRateLimited,
  };
}

class PipelineHarness {
 public:
  PipelineHarness()
      : allocator_(
            [this](std::uint32_t count, std::uint64_t* first_id) {
              return reserver_.Reserve(count, first_id);
            },
            64),
        idempotency_(idempotency_store_, allocator_),
        pipeline_(
            idempotency_, pending_risk_,
            [this](const trading::RiskOrderRequest& request) {
              return risk_gate.Submit(request);
            },
            fee_provider, working_store, matchcore) {}

  oms::OrderPipelineResult Finish(
      raftproxy::Task<oms::OrderPipelineResult> task) {
    return std::move(task).Result();
  }

  MemoryIdempotencyStore idempotency_store_;
  MemoryIdReserver reserver_;
  raftpd::IdAllocator allocator_;
  oms::IdempotencyGuard idempotency_;
  oms::PendingRiskTable pending_risk_;
  MemoryFeeProvider fee_provider;
  MemoryWorkingStore working_store;
  MemoryMatchCoreSink matchcore;
  FakeRiskGate risk_gate;
  oms::OrderCoroPipeline pipeline_;
};

TEST(OrderCoroPipelineTest, AcceptsNewOrderAfterRiskAndWorkingCommit) {
  PipelineHarness harness;
  raftproxy::Task<oms::OrderPipelineResult> task =
      harness.pipeline_.Submit(MakeNewOrder(1, "client-1"));

  task.Resume();
  ASSERT_EQ(harness.pending_risk_.size(), 1U);
  const std::optional<trading::RiskOrderRequest> request =
      harness.risk_gate.Find(1);
  ASSERT_TRUE(request.has_value());
  EXPECT_EQ(request->fee_terms.maker_fee_rate_ppm, 20U);
  EXPECT_EQ(request->fee_terms.taker_fee_rate_ppm, 50U);
  EXPECT_NE(request->command.order_id, 0U);

  ASSERT_EQ(harness.pending_risk_.Complete(MakeDecision(*request, true)),
            oms::RiskCompletionStatus::kResumed);
  const oms::OrderPipelineResult result = harness.Finish(std::move(task));

  EXPECT_EQ(result.status, oms::OrderPipelineStatus::kAccepted);
  EXPECT_EQ(result.order_id, request->command.order_id);
  EXPECT_FALSE(result.idempotency_reused);
  ASSERT_EQ(harness.working_store.calls(), 1U);
  const auto commits = harness.working_store.commits();
  ASSERT_EQ(commits.size(), 1U);
  EXPECT_EQ(commits.front().command.order_id, result.order_id);
  EXPECT_EQ(commits.front().orig_freeze_price, 10'000);
  EXPECT_EQ(commits.front().frozen_cash, 1'000'000);
  EXPECT_EQ(commits.front().fee_terms, request->fee_terms);
  const auto published = harness.matchcore.commands();
  ASSERT_EQ(published.size(), 1U);
  EXPECT_EQ(published.front().order_id, result.order_id);
}

TEST(OrderCoroPipelineTest, RiskRejectedNewOrderDoesNotCommitOrPublish) {
  PipelineHarness harness;
  raftproxy::Task<oms::OrderPipelineResult> task =
      harness.pipeline_.Submit(MakeNewOrder(2, "client-2"));
  task.Resume();
  const auto request = harness.risk_gate.Find(2);
  ASSERT_TRUE(request.has_value());

  ASSERT_EQ(harness.pending_risk_.Complete(MakeDecision(*request, false)),
            oms::RiskCompletionStatus::kResumed);
  const oms::OrderPipelineResult result = harness.Finish(std::move(task));

  EXPECT_EQ(result.status, oms::OrderPipelineStatus::kRiskRejected);
  EXPECT_FALSE(result.risk_decision.approved);
  EXPECT_EQ(harness.working_store.calls(), 0U);
  EXPECT_EQ(harness.matchcore.calls(), 0U);
}

TEST(OrderCoroPipelineTest, AcceptsCancelWithoutIdempotencyOrWorkingCommit) {
  PipelineHarness harness;
  raftproxy::Task<oms::OrderPipelineResult> task =
      harness.pipeline_.Submit(MakeCancelOrder(3, 500));
  task.Resume();
  const auto request = harness.risk_gate.Find(3);
  ASSERT_TRUE(request.has_value());
  EXPECT_EQ(request->fee_terms, trading::OrderFeeTerms{});

  ASSERT_EQ(harness.pending_risk_.Complete(MakeDecision(*request, true)),
            oms::RiskCompletionStatus::kResumed);
  const oms::OrderPipelineResult result = harness.Finish(std::move(task));

  EXPECT_EQ(result.status, oms::OrderPipelineStatus::kAccepted);
  EXPECT_EQ(result.order_id, 500U);
  EXPECT_EQ(harness.idempotency_store_.size(), 0U);
  EXPECT_EQ(harness.fee_provider.calls(), 0);
  EXPECT_EQ(harness.working_store.calls(), 0U);
  const auto published = harness.matchcore.commands();
  ASSERT_EQ(published.size(), 1U);
  EXPECT_EQ(published.front().cmd_type, trading::CmdType::kCancelOrder);
  EXPECT_EQ(published.front().order_id, 500U);
}

TEST(OrderCoroPipelineTest, RejectsInvalidNewAndCancelRequests) {
  PipelineHarness harness;
  oms::OrderSubmitRequest empty_client = MakeNewOrder(4, "");
  oms::OrderSubmitRequest preseeded_order = MakeNewOrder(5, "client-5");
  preseeded_order.command.order_id = 99;
  oms::OrderSubmitRequest cancel_without_target =
      MakeCancelOrder(6, 0);

  auto first = harness.pipeline_.Submit(std::move(empty_client));
  auto second = harness.pipeline_.Submit(std::move(preseeded_order));
  auto third = harness.pipeline_.Submit(std::move(cancel_without_target));
  first.Resume();
  second.Resume();
  third.Resume();

  EXPECT_EQ(harness.Finish(std::move(first)).status,
            oms::OrderPipelineStatus::kInvalidRequest);
  EXPECT_EQ(harness.Finish(std::move(second)).status,
            oms::OrderPipelineStatus::kInvalidRequest);
  EXPECT_EQ(harness.Finish(std::move(third)).status,
            oms::OrderPipelineStatus::kInvalidRequest);
  EXPECT_EQ(harness.risk_gate.calls(), 0);
  EXPECT_EQ(harness.pending_risk_.size(), 0U);
}

TEST(OrderCoroPipelineTest, IdempotencyFailureStopsBeforeRisk) {
  PipelineHarness harness;
  harness.idempotency_store_.fail_read = true;
  auto task = harness.pipeline_.Submit(MakeNewOrder(7, "client-7"));

  task.Resume();

  EXPECT_EQ(harness.Finish(std::move(task)).status,
            oms::OrderPipelineStatus::kIdempotencyError);
  EXPECT_EQ(harness.risk_gate.calls(), 0);
  EXPECT_EQ(harness.working_store.calls(), 0U);
}

TEST(OrderCoroPipelineTest, MissingFeeTermsStopsBeforeRisk) {
  PipelineHarness harness;
  harness.fee_provider.unavailable = true;
  auto task = harness.pipeline_.Submit(MakeNewOrder(8, "client-8"));

  task.Resume();

  EXPECT_EQ(harness.Finish(std::move(task)).status,
            oms::OrderPipelineStatus::kFeeTermsUnavailable);
  EXPECT_EQ(harness.risk_gate.calls(), 0);
  EXPECT_EQ(harness.working_store.calls(), 0U);
}

TEST(OrderCoroPipelineTest, RiskSubmitFailureReturnsRiskRejected) {
  PipelineHarness harness;
  harness.risk_gate.fail_submit = true;
  auto task = harness.pipeline_.Submit(MakeNewOrder(9, "client-9"));

  task.Resume();

  const oms::OrderPipelineResult result = harness.Finish(std::move(task));
  EXPECT_EQ(result.status, oms::OrderPipelineStatus::kRiskRejected);
  EXPECT_EQ(result.risk_decision.reject_reason,
            trading::RejectReason::kSystemUnavailable);
  EXPECT_EQ(harness.pending_risk_.size(), 0U);
  EXPECT_EQ(harness.working_store.calls(), 0U);
}

TEST(OrderCoroPipelineTest, RejectsMismatchedRiskDecisionBeforeCommit) {
  PipelineHarness harness;
  auto task = harness.pipeline_.Submit(MakeNewOrder(10, "client-10"));
  task.Resume();
  const auto request = harness.risk_gate.Find(10);
  ASSERT_TRUE(request.has_value());
  trading::RiskDecision decision = MakeDecision(*request, true);
  decision.order_id += 1;

  ASSERT_EQ(harness.pending_risk_.Complete(decision),
            oms::RiskCompletionStatus::kResumed);

  EXPECT_EQ(harness.Finish(std::move(task)).status,
            oms::OrderPipelineStatus::kInvalidRiskDecision);
  EXPECT_EQ(harness.working_store.calls(), 0U);
  EXPECT_EQ(harness.matchcore.calls(), 0U);
}

TEST(OrderCoroPipelineTest, WorkingCommitFailureStopsBeforeMatchCore) {
  PipelineHarness harness;
  harness.working_store.fail = true;
  auto task = harness.pipeline_.Submit(MakeNewOrder(11, "client-11"));
  task.Resume();
  const auto request = harness.risk_gate.Find(11);
  ASSERT_TRUE(request.has_value());
  ASSERT_EQ(harness.pending_risk_.Complete(MakeDecision(*request, true)),
            oms::RiskCompletionStatus::kResumed);

  EXPECT_EQ(harness.Finish(std::move(task)).status,
            oms::OrderPipelineStatus::kStoreError);
  EXPECT_EQ(harness.working_store.calls(), 1U);
  EXPECT_EQ(harness.matchcore.calls(), 0U);
}

TEST(OrderCoroPipelineTest, MatchCorePublishFailureIsReported) {
  PipelineHarness harness;
  harness.matchcore.fail = true;
  auto task = harness.pipeline_.Submit(MakeNewOrder(12, "client-12"));
  task.Resume();
  const auto request = harness.risk_gate.Find(12);
  ASSERT_TRUE(request.has_value());
  ASSERT_EQ(harness.pending_risk_.Complete(MakeDecision(*request, true)),
            oms::RiskCompletionStatus::kResumed);

  EXPECT_EQ(harness.Finish(std::move(task)).status,
            oms::OrderPipelineStatus::kPublishError);
  EXPECT_EQ(harness.working_store.calls(), 1U);
  EXPECT_EQ(harness.matchcore.calls(), 1U);
}

TEST(OrderCoroPipelineTest,
     RunsOneThousandNewAndOneThousandCancelCoroutines) {
  constexpr std::size_t kOrderCount = 1'000;
  constexpr std::size_t kTaskCount = kOrderCount * 2;
  constexpr std::size_t kThreadCount = 4;
  PipelineHarness harness;

  std::vector<raftproxy::Task<oms::OrderPipelineResult>> tasks;
  tasks.reserve(kTaskCount);
  for (std::size_t index = 0; index < kOrderCount; ++index) {
    tasks.push_back(harness.pipeline_.Submit(
        MakeNewOrder(index + 1, "client-" + std::to_string(index))));
  }
  for (std::size_t index = 0; index < kOrderCount; ++index) {
    tasks.push_back(harness.pipeline_.Submit(
        MakeCancelOrder(kOrderCount + index + 1,
                        10'000 + index)));
  }

  std::vector<std::thread> threads;
  threads.reserve(kThreadCount);
  for (std::size_t thread_index = 0; thread_index < kThreadCount;
       ++thread_index) {
    threads.emplace_back([&tasks, thread_index] {
      for (std::size_t index = thread_index; index < tasks.size();
           index += kThreadCount) {
        tasks[index].Resume();
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  ASSERT_EQ(harness.pending_risk_.size(), kTaskCount);
  EXPECT_EQ(harness.risk_gate.calls(),
            static_cast<int>(kTaskCount));

  std::vector<std::uint64_t> req_ids(kTaskCount);
  std::iota(req_ids.begin(), req_ids.end(), 1);
  std::mt19937 generator(20261209);
  std::shuffle(req_ids.begin(), req_ids.end(), generator);
  threads.clear();
  for (std::size_t thread_index = 0; thread_index < kThreadCount;
       ++thread_index) {
    threads.emplace_back([&harness, &req_ids, thread_index] {
      for (std::size_t index = thread_index; index < req_ids.size();
           index += kThreadCount) {
        const std::uint64_t req_id = req_ids[index];
        const auto request = harness.risk_gate.Find(req_id);
        if (!request.has_value()) {
          continue;
        }
        harness.pending_risk_.Complete(
            MakeDecision(*request, req_id % 10 != 0));
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }

  EXPECT_EQ(harness.pending_risk_.size(), 0U);
  std::size_t accepted = 0;
  std::size_t rejected = 0;
  std::unordered_set<trading::OrderId> accepted_new_orders;
  for (std::size_t index = 0; index < tasks.size(); ++index) {
    ASSERT_TRUE(tasks[index].Done()) << index;
    const oms::OrderPipelineResult result =
        std::move(tasks[index]).Result();
    if ((index + 1) % 10 == 0) {
      ++rejected;
      EXPECT_EQ(result.status,
                oms::OrderPipelineStatus::kRiskRejected)
          << index;
    } else {
      ++accepted;
      EXPECT_EQ(result.status, oms::OrderPipelineStatus::kAccepted)
          << index;
      if (index < kOrderCount) {
        EXPECT_NE(result.order_id, 0U);
        accepted_new_orders.insert(result.order_id);
      }
    }
  }

  EXPECT_EQ(accepted, 1'800U);
  EXPECT_EQ(rejected, 200U);
  EXPECT_EQ(accepted_new_orders.size(), 900U);
  EXPECT_EQ(harness.working_store.calls(), 900U);
  EXPECT_EQ(harness.matchcore.calls(), 1'800U);
  EXPECT_EQ(harness.idempotency_store_.size(), 1'000U);
  EXPECT_GE(harness.reserver_.allocated_count(), 1'000U);
}

}  // namespace
