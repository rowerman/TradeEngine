#include "omsledger/coro/risk_awaiter.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <random>
#include <semaphore>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "raftproxy/coro/task.h"

namespace {

struct AwaitRecord {
  trading::RiskDecision decision{};
  int completed{0};
};

trading::RiskOrderRequest MakeRequest(std::uint64_t req_id) {
  return {
      .command =
          trading::OrderCommand{
              .req_id = req_id,
              .cmd_type = trading::CmdType::kNewOrder,
              .side = trading::Side::kBuy,
              .order_type = trading::OrderType::kLimit,
              .symbol_id = 7,
              .order_id = req_id + 100,
              .account_id = req_id % 17 + 1,
              .price = 10'000,
              .qty = 100,
              .timestamp_ns = req_id,
          },
      .fee_terms = {},
  };
}

trading::RiskDecision MakeDecision(std::uint64_t req_id,
                                   bool approved = true) {
  return trading::RiskDecision{
      .req_id = req_id,
      .order_id = req_id + 100,
      .account_id = req_id % 17 + 1,
      .risk_price = 10'000,
      .approved_qty = approved ? 100 : 0,
      .frozen_amount = approved ? 1'000'000 : 0,
      .cmd_type = trading::CmdType::kNewOrder,
      .approved = approved,
      .reject_reason = approved
                          ? trading::RejectReason::kNone
                          : trading::RejectReason::kRateLimited,
  };
}

raftproxy::Task<void> AwaitDecision(
    oms::PendingRiskTable& table, trading::RiskOrderRequest request,
    oms::RiskAwaiter::Submit submit, AwaitRecord* output) {
  output->decision =
      co_await oms::RiskAwaiter(table, std::move(request),
                                std::move(submit));
  ++output->completed;
}

TEST(RiskAwaiterTest, CompletesRegisteredCoroutineWithDecision) {
  oms::PendingRiskTable table;
  AwaitRecord output;
  raftproxy::Task<void> task = AwaitDecision(
      table, MakeRequest(1),
      [](const trading::RiskOrderRequest&) { return true; }, &output);

  task.Resume();
  EXPECT_FALSE(task.Done());
  EXPECT_EQ(table.size(), 1U);

  EXPECT_EQ(table.Complete(MakeDecision(1)),
            oms::RiskCompletionStatus::kQueued);
  EXPECT_EQ(table.RunCallbacks(), 1U);
  EXPECT_TRUE(task.Done());
  EXPECT_EQ(table.size(), 0U);
  EXPECT_EQ(output.completed, 1);
  EXPECT_EQ(output.decision.req_id, 1U);
  EXPECT_TRUE(output.decision.approved);
  EXPECT_EQ(output.decision.frozen_amount, 1'000'000);
  EXPECT_NO_THROW(std::move(task).Result());
}

TEST(RiskAwaiterTest, StoresDecisionCompletingBeforeSuspendReturns) {
  oms::PendingRiskTable table;
  AwaitRecord output;
  oms::RiskAwaiter::Submit submit =
      [&table](const trading::RiskOrderRequest& request) {
        return table.Complete(MakeDecision(request.command.req_id)) ==
               oms::RiskCompletionStatus::kStored;
      };
  raftproxy::Task<void> task =
      AwaitDecision(table, MakeRequest(2), std::move(submit), &output);

  task.Resume();

  EXPECT_TRUE(task.Done());
  EXPECT_EQ(table.size(), 0U);
  EXPECT_EQ(output.completed, 1);
  EXPECT_EQ(output.decision.req_id, 2U);
  EXPECT_TRUE(output.decision.approved);
  EXPECT_NO_THROW(std::move(task).Result());
}

TEST(RiskAwaiterTest, CompletesFromCallbackThreadBeforeSuspendReturns) {
  oms::PendingRiskTable table;
  AwaitRecord output;
  std::binary_semaphore submitted{0};
  std::binary_semaphore completion_stored{0};
  oms::RiskAwaiter::Submit submit =
      [&submitted, &completion_stored](
          const trading::RiskOrderRequest&) {
        submitted.release();
        completion_stored.acquire();
        return true;
      };
  raftproxy::Task<void> task =
      AwaitDecision(table, MakeRequest(6), std::move(submit), &output);

  std::thread resume_thread([&task] { task.Resume(); });
  submitted.acquire();
  EXPECT_EQ(table.Complete(MakeDecision(6)),
            oms::RiskCompletionStatus::kStored);
  completion_stored.release();
  resume_thread.join();

  EXPECT_TRUE(task.Done());
  EXPECT_EQ(table.size(), 0U);
  EXPECT_EQ(output.completed, 1);
  EXPECT_EQ(output.decision.req_id, 6U);
  EXPECT_NO_THROW(std::move(task).Result());
}

TEST(RiskAwaiterTest, SubmitFailureReturnsSystemUnavailableAndCancels) {
  oms::PendingRiskTable table;
  AwaitRecord output;
  raftproxy::Task<void> task = AwaitDecision(
      table, MakeRequest(3),
      [](const trading::RiskOrderRequest&) { return false; }, &output);

  task.Resume();

  EXPECT_TRUE(task.Done());
  EXPECT_EQ(table.size(), 0U);
  EXPECT_EQ(output.completed, 1);
  EXPECT_FALSE(output.decision.approved);
  EXPECT_EQ(output.decision.reject_reason,
            trading::RejectReason::kSystemUnavailable);
  EXPECT_NO_THROW(std::move(task).Result());
}

TEST(RiskAwaiterTest, RejectsZeroReqIdWithoutSubmitting) {
  oms::PendingRiskTable table;
  AwaitRecord output;
  bool submitted = false;
  raftproxy::Task<void> task = AwaitDecision(
      table, MakeRequest(0),
      [&submitted](const trading::RiskOrderRequest&) {
        submitted = true;
        return true;
      },
      &output);

  task.Resume();

  EXPECT_TRUE(task.Done());
  EXPECT_FALSE(submitted);
  EXPECT_EQ(table.size(), 0U);
  EXPECT_FALSE(output.decision.approved);
  EXPECT_EQ(output.decision.reject_reason,
            trading::RejectReason::kInvalidOrder);
  EXPECT_NO_THROW(std::move(task).Result());
}

TEST(RiskAwaiterTest, RejectsDuplicateReqIdWithoutReplacingWaiter) {
  oms::PendingRiskTable table;
  AwaitRecord first_output;
  AwaitRecord duplicate_output;
  raftproxy::Task<void> first = AwaitDecision(
      table, MakeRequest(4),
      [](const trading::RiskOrderRequest&) { return true; },
      &first_output);
  raftproxy::Task<void> duplicate = AwaitDecision(
      table, MakeRequest(4),
      [](const trading::RiskOrderRequest&) { return true; },
      &duplicate_output);

  first.Resume();
  ASSERT_EQ(table.size(), 1U);
  duplicate.Resume();
  EXPECT_TRUE(duplicate.Done());
  EXPECT_THROW(std::move(duplicate).Result(), std::logic_error);
  EXPECT_EQ(table.size(), 1U);

  EXPECT_EQ(table.Complete(MakeDecision(4)),
            oms::RiskCompletionStatus::kQueued);
  EXPECT_EQ(table.RunCallbacks(), 1U);
  EXPECT_TRUE(first.Done());
  EXPECT_EQ(first_output.decision.req_id, 4U);
  EXPECT_EQ(first_output.completed, 1);
  EXPECT_NO_THROW(std::move(first).Result());
}

TEST(RiskAwaiterTest, AllowsConcurrentRequestsForSameOrderId) {
  oms::PendingRiskTable table;
  AwaitRecord first_output;
  AwaitRecord second_output;
  trading::RiskOrderRequest first_request = MakeRequest(10);
  first_request.command.cmd_type = trading::CmdType::kCancelOrder;
  trading::RiskOrderRequest second_request = MakeRequest(11);
  second_request.command.cmd_type = trading::CmdType::kCancelOrder;
  second_request.command.order_id = first_request.command.order_id;
  const trading::OrderId shared_order_id =
      first_request.command.order_id;
  const oms::RiskAwaiter::Submit submit =
      [](const trading::RiskOrderRequest&) { return true; };
  raftproxy::Task<void> first =
      AwaitDecision(table, std::move(first_request), submit, &first_output);
  raftproxy::Task<void> second =
      AwaitDecision(table, std::move(second_request), submit, &second_output);

  first.Resume();
  second.Resume();
  ASSERT_EQ(table.size(), 2U);
  trading::RiskDecision second_decision = MakeDecision(11);
  second_decision.order_id = shared_order_id;
  trading::RiskDecision first_decision = MakeDecision(10);
  first_decision.order_id = shared_order_id;
  EXPECT_EQ(table.Complete(second_decision),
            oms::RiskCompletionStatus::kQueued);
  EXPECT_EQ(table.Complete(first_decision),
            oms::RiskCompletionStatus::kQueued);
  EXPECT_EQ(table.RunCallbacks(), 2U);

  EXPECT_EQ(first_output.decision.req_id, 10U);
  EXPECT_EQ(second_output.decision.req_id, 11U);
  EXPECT_EQ(first_output.decision.order_id, shared_order_id);
  EXPECT_EQ(second_output.decision.order_id, shared_order_id);
  EXPECT_NO_THROW(std::move(first).Result());
  EXPECT_NO_THROW(std::move(second).Result());
}

TEST(RiskAwaiterTest, CoroutineDestructionCancelsPendingEntry) {
  oms::PendingRiskTable table;
  {
    AwaitRecord output;
    raftproxy::Task<void> task = AwaitDecision(
        table, MakeRequest(5),
        [](const trading::RiskOrderRequest&) { return true; },
        &output);
    task.Resume();
    EXPECT_FALSE(task.Done());
    EXPECT_EQ(table.size(), 1U);
  }

  EXPECT_EQ(table.size(), 0U);
  EXPECT_EQ(table.Complete(MakeDecision(5)),
            oms::RiskCompletionStatus::kNotFound);
}

TEST(RiskAwaiterTest, CompletesUnknownReqIdWithoutResume) {
  oms::PendingRiskTable table;

  EXPECT_EQ(table.Complete(MakeDecision(99)),
            oms::RiskCompletionStatus::kNotFound);
  EXPECT_EQ(table.size(), 0U);
}

TEST(RiskAwaiterTest, EnforcesCapacityAndReusesReleasedSlot) {
  oms::PendingRiskTable table(2);
  AwaitRecord first_output;
  AwaitRecord second_output;
  AwaitRecord overflow_output;
  raftproxy::Task<void> first =
      AwaitDecision(table, MakeRequest(1),
                    [](const trading::RiskOrderRequest&) { return true; },
                    &first_output);
  raftproxy::Task<void> second =
      AwaitDecision(table, MakeRequest(2),
                    [](const trading::RiskOrderRequest&) { return true; },
                    &second_output);
  first.Resume();
  second.Resume();
  ASSERT_EQ(table.size(), 2U);

  raftproxy::Task<void> overflow =
      AwaitDecision(table, MakeRequest(3),
                    [](const trading::RiskOrderRequest&) { return true; },
                    &overflow_output);
  overflow.Resume();
  ASSERT_TRUE(overflow.Done());
  EXPECT_FALSE(overflow_output.decision.approved);
  EXPECT_EQ(overflow_output.decision.reject_reason,
            trading::RejectReason::kSystemUnavailable);

  ASSERT_EQ(table.Complete(MakeDecision(1)),
            oms::RiskCompletionStatus::kQueued);
  ASSERT_EQ(table.RunCallbacks(), 1U);
  AwaitRecord reused_output;
  raftproxy::Task<void> reused =
      AwaitDecision(table, MakeRequest(4),
                    [](const trading::RiskOrderRequest&) { return true; },
                    &reused_output);
  reused.Resume();
  EXPECT_FALSE(reused.Done());
  EXPECT_EQ(table.size(), 2U);

  EXPECT_EQ(table.Complete(MakeDecision(2)),
            oms::RiskCompletionStatus::kQueued);
  EXPECT_EQ(table.Complete(MakeDecision(4)),
            oms::RiskCompletionStatus::kQueued);
  EXPECT_EQ(table.RunCallbacks(), 2U);
  EXPECT_EQ(table.size(), 0U);
}

TEST(RiskAwaiterTest, ResolvesHashCollisionWithoutLosingDuplicateCheck) {
  oms::PendingRiskTable table(2);
  AwaitRecord first_output;
  AwaitRecord second_output;
  raftproxy::Task<void> first =
      AwaitDecision(table, MakeRequest(1),
                    [](const trading::RiskOrderRequest&) { return true; },
                    &first_output);
  raftproxy::Task<void> second =
      AwaitDecision(table, MakeRequest(3),
                    [](const trading::RiskOrderRequest&) { return true; },
                    &second_output);
  first.Resume();
  second.Resume();
  ASSERT_EQ(table.size(), 2U);

  AwaitRecord duplicate_output;
  raftproxy::Task<void> duplicate =
      AwaitDecision(table, MakeRequest(3),
                    [](const trading::RiskOrderRequest&) { return true; },
                    &duplicate_output);
  duplicate.Resume();
  EXPECT_TRUE(duplicate.Done());
  EXPECT_THROW(std::move(duplicate).Result(), std::logic_error);

  EXPECT_EQ(table.Complete(MakeDecision(3)),
            oms::RiskCompletionStatus::kQueued);
  EXPECT_EQ(table.Complete(MakeDecision(1)),
            oms::RiskCompletionStatus::kQueued);
  EXPECT_EQ(table.RunCallbacks(), 2U);
  EXPECT_EQ(second_output.decision.req_id, 3U);
  EXPECT_EQ(first_output.decision.req_id, 1U);
}

TEST(RiskAwaiterTest, CompletesWhileCallbackLoopConsumesConcurrently) {
  constexpr std::size_t kCount = 5'000;
  constexpr std::size_t kThreadCount = 4;
  oms::PendingRiskTable table;
  std::vector<AwaitRecord> outputs(kCount);
  std::vector<raftproxy::Task<void>> tasks;
  tasks.reserve(kCount);
  for (std::size_t index = 0; index < kCount; ++index) {
    tasks.push_back(AwaitDecision(
        table, MakeRequest(index + 1),
        [](const trading::RiskOrderRequest&) { return true; },
        &outputs[index]));
  }

  std::vector<std::thread> registrars;
  for (std::size_t thread_index = 0; thread_index < kThreadCount;
       ++thread_index) {
    registrars.emplace_back([&tasks, thread_index] {
      for (std::size_t index = thread_index; index < tasks.size();
           index += kThreadCount) {
        tasks[index].Resume();
      }
    });
  }
  for (std::thread& thread : registrars) {
    thread.join();
  }
  ASSERT_EQ(table.size(), kCount);

  std::atomic<bool> stop_callbacks{false};
  std::atomic<std::size_t> resumed{0};
  std::thread callback_loop([&] {
    while (!stop_callbacks.load(std::memory_order_acquire)) {
      if (const std::size_t count = table.RunCallbacks(); count != 0) {
        resumed.fetch_add(count, std::memory_order_relaxed);
      } else {
        std::this_thread::yield();
      }
    }
    resumed.fetch_add(table.RunCallbacks(), std::memory_order_relaxed);
  });

  std::vector<std::uint64_t> req_ids(kCount);
  std::iota(req_ids.begin(), req_ids.end(), 1);
  std::mt19937 generator(20261215);
  std::shuffle(req_ids.begin(), req_ids.end(), generator);
  for (const std::uint64_t req_id : req_ids) {
    ASSERT_EQ(table.Complete(MakeDecision(req_id)),
              oms::RiskCompletionStatus::kQueued);
  }
  stop_callbacks.store(true, std::memory_order_release);
  callback_loop.join();

  EXPECT_EQ(resumed.load(std::memory_order_relaxed), kCount);
  EXPECT_EQ(table.size(), 0U);
  for (std::size_t index = 0; index < kCount; ++index) {
    ASSERT_TRUE(tasks[index].Done()) << index;
    EXPECT_EQ(outputs[index].decision.req_id, index + 1);
  }
}

TEST(RiskAwaiterTest, ReusesSlotsWhileNewRegistrationsRaceCompletion) {
  constexpr std::size_t kTableCapacity = 2'048;
  constexpr std::size_t kWaveSize = 512;
  constexpr std::size_t kTaskCount = kWaveSize * 3;
  constexpr std::size_t kThreadCount = 4;
  oms::PendingRiskTable table(kTableCapacity);
  const auto req_id_for = [](std::size_t index) {
    return static_cast<std::uint64_t>(
        (index / kWaveSize) * kTableCapacity +
        index % kWaveSize + 1);
  };
  std::vector<AwaitRecord> outputs(kTaskCount);
  std::vector<raftproxy::Task<void>> tasks;
  tasks.reserve(kTaskCount);
  for (std::size_t index = 0; index < kTaskCount; ++index) {
    tasks.push_back(AwaitDecision(
        table, MakeRequest(req_id_for(index)),
        [](const trading::RiskOrderRequest&) { return true; },
        &outputs[index]));
  }

  std::vector<std::thread> registrars;
  for (std::size_t thread_index = 0; thread_index < kThreadCount;
       ++thread_index) {
    registrars.emplace_back([&tasks, thread_index] {
      for (std::size_t index = thread_index; index < kWaveSize;
           index += kThreadCount) {
        tasks[index].Resume();
      }
    });
  }
  for (std::thread& thread : registrars) {
    thread.join();
  }
  ASSERT_EQ(table.size(), kWaveSize);

  std::atomic<bool> stop_callbacks{false};
  std::atomic<std::size_t> resumed{0};
  std::thread callback_loop([&] {
    while (!stop_callbacks.load(std::memory_order_acquire)) {
      if (const std::size_t count = table.RunCallbacks(); count != 0) {
        resumed.fetch_add(count, std::memory_order_relaxed);
      } else {
        std::this_thread::yield();
      }
    }
    resumed.fetch_add(table.RunCallbacks(), std::memory_order_relaxed);
  });

  registrars.clear();
  for (std::size_t thread_index = 0; thread_index < kThreadCount;
       ++thread_index) {
    registrars.emplace_back([&tasks, thread_index] {
      for (std::size_t index = kWaveSize + thread_index;
           index < kTaskCount; index += kThreadCount) {
        tasks[index].Resume();
        EXPECT_FALSE(tasks[index].Done());
      }
    });
  }

  std::vector<std::uint64_t> first_wave(kWaveSize);
  for (std::size_t index = 0; index < first_wave.size(); ++index) {
    first_wave[index] = req_id_for(index);
  }
  std::mt19937 generator(20261215);
  std::shuffle(first_wave.begin(), first_wave.end(), generator);
  for (const std::uint64_t req_id : first_wave) {
    while (table.Complete(MakeDecision(req_id)) ==
           oms::RiskCompletionStatus::kBackpressured) {
      std::this_thread::yield();
    }
  }
  for (std::thread& thread : registrars) {
    thread.join();
  }

  for (std::size_t index = kWaveSize; index < kTaskCount; ++index) {
    const std::uint64_t req_id = req_id_for(index);
    while (table.Complete(MakeDecision(req_id)) ==
           oms::RiskCompletionStatus::kBackpressured) {
      std::this_thread::yield();
    }
  }
  stop_callbacks.store(true, std::memory_order_release);
  callback_loop.join();

  EXPECT_EQ(resumed.load(std::memory_order_relaxed), kTaskCount);
  EXPECT_EQ(table.size(), 0U);
  for (const raftproxy::Task<void>& task : tasks) {
    EXPECT_TRUE(task.Done());
  }
}

TEST(RiskAwaiterTest, CleansRegistrationWhenSubmitThrows) {
  oms::PendingRiskTable table;
  AwaitRecord output;
  raftproxy::Task<void> task = AwaitDecision(
      table, MakeRequest(8),
      [](const trading::RiskOrderRequest&) -> bool {
        throw std::runtime_error("submit failed");
      },
      &output);

  task.Resume();

  EXPECT_TRUE(task.Done());
  EXPECT_THROW(std::move(task).Result(), std::runtime_error);
  EXPECT_EQ(table.size(), 0U);
}

TEST(RiskAwaiterTest, SuspendsAndResumesTenThousandOutOfOrder) {
  constexpr std::size_t kCount = 10'000;
  constexpr std::size_t kThreadCount = 4;

  oms::PendingRiskTable table;
  std::vector<AwaitRecord> outputs(kCount);
  std::vector<raftproxy::Task<void>> tasks;
  tasks.reserve(kCount);
  const oms::RiskAwaiter::Submit submit =
      [](const trading::RiskOrderRequest&) { return true; };
  for (std::size_t index = 0; index < kCount; ++index) {
    tasks.push_back(AwaitDecision(
        table, MakeRequest(index + 1), submit, &outputs[index]));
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
  ASSERT_EQ(table.size(), kCount);

  std::vector<std::uint64_t> req_ids(kCount);
  std::iota(req_ids.begin(), req_ids.end(), 1);
  std::mt19937 generator(20261209);
  std::shuffle(req_ids.begin(), req_ids.end(), generator);

  for (const std::uint64_t req_id : req_ids) {
    EXPECT_EQ(table.Complete(MakeDecision(req_id)),
              oms::RiskCompletionStatus::kQueued);
  }

  EXPECT_EQ(table.RunCallbacks(), kCount);
  EXPECT_EQ(table.size(), 0U);
  for (std::size_t index = 0; index < kCount; ++index) {
    ASSERT_TRUE(tasks[index].Done()) << index;
    EXPECT_EQ(outputs[index].completed, 1) << index;
    EXPECT_EQ(outputs[index].decision.req_id, index + 1) << index;
  }
  for (raftproxy::Task<void>& task : tasks) {
    EXPECT_NO_THROW(std::move(task).Result());
  }
}

}  // namespace
