#include "omsledger/storage/async_persistence_worker.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

namespace {

class RecordingWorkingStore final : public oms::OrderWorkingStore {
 public:
  raftproxy::Task<oms::OrderCommitStatus> CommitWorking(
      const oms::WorkingOrderCommit&) override {
    co_return oms::OrderCommitStatus::kCommitted;
  }

  raftproxy::Task<oms::OrderCommitStatus> CommitWorkingBatch(
      std::span<const oms::WorkingOrderCommit> commits) override {
    std::lock_guard lock(mutex_);
    if (failures_remaining_ > 0) {
      --failures_remaining_;
      co_return oms::OrderCommitStatus::kError;
    }
    batch_sizes_.push_back(commits.size());
    for (const oms::WorkingOrderCommit& commit : commits) {
      order_ids_.push_back(commit.command.order_id);
    }
    co_return oms::OrderCommitStatus::kCommitted;
  }

  std::vector<trading::OrderId> order_ids() const {
    std::lock_guard lock(mutex_);
    return order_ids_;
  }

  std::vector<std::size_t> batch_sizes() const {
    std::lock_guard lock(mutex_);
    return batch_sizes_;
  }

  void SetFailures(std::uint32_t failures) {
    std::lock_guard lock(mutex_);
    failures_remaining_ = failures;
  }

 private:
  mutable std::mutex mutex_;
  std::uint32_t failures_remaining_{0};
  std::vector<trading::OrderId> order_ids_;
  std::vector<std::size_t> batch_sizes_;
};

oms::WorkingOrderCommit MakeCommit(trading::OrderId order_id) {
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
      .frozen_cash = 1000,
  };
}

std::string UniqueJournalName(std::uint64_t capacity) {
  static std::atomic<std::uint64_t> sequence{0};
  return "/tradeengine-f43-" + std::to_string(getpid()) + "-" +
         std::to_string(sequence.fetch_add(1)) + "-" +
         std::to_string(capacity);
}

event_bus::ShmJournalLayout CommitLayout(std::uint64_t capacity) {
  const auto layout = event_bus::ShmJournalLayout::Create(
      event_bus::kShmSlotSize<oms::WorkingOrderCommit>, capacity);
  EXPECT_TRUE(layout.has_value());
  return *layout;
}

class ShmGuard {
 public:
  explicit ShmGuard(std::string name) : name_(std::move(name)) {}
  ~ShmGuard() { static_cast<void>(event_bus::ShmJournal::Unlink(name_)); }

 private:
  std::string name_;
};

}  // namespace

TEST(AsyncPersistenceWorkerTest, PersistsRecordsInBatchesAndRetriesFailures) {
  const std::string name = UniqueJournalName(16);
  ShmGuard guard(name);
  auto journal =
      event_bus::ShmJournal::Create(name, CommitLayout(16));
  ASSERT_NE(journal, nullptr);
  event_bus::ShmPublisher<oms::WorkingOrderCommit> publisher(*journal);
  for (trading::OrderId order_id = 101; order_id <= 107; ++order_id) {
    ASSERT_TRUE(publisher.TryPush(MakeCommit(order_id)));
  }

  RecordingWorkingStore store;
  store.SetFailures(2);
  oms::AsyncPersistenceWorker worker(
      *journal, store,
      {
          .batch_size = 3,
          .max_batch_attempts = 3,
          .poll_interval = std::chrono::microseconds(1000),
          .retry_delay = std::chrono::milliseconds(1),
          .initial_sequence = 0,
      });
  ASSERT_TRUE(worker.Start());
  EXPECT_TRUE(worker.WaitForDrain(std::chrono::seconds(2)));
  worker.Stop();

  const auto stats = worker.Stats();
  EXPECT_FALSE(stats.failed);
  EXPECT_EQ(stats.consumed_batches, 3U);
  EXPECT_EQ(stats.persisted_orders, 7U);
  EXPECT_EQ(stats.failed_batch_attempts, 2U);
  EXPECT_EQ(stats.last_persisted_sequence, 7U);
  EXPECT_EQ(store.batch_sizes(),
            (std::vector<std::size_t>{3, 3, 1}));
  EXPECT_EQ(store.order_ids(),
            (std::vector<trading::OrderId>{101, 102, 103, 104, 105, 106, 107}));
}

TEST(AsyncPersistenceWorkerTest, ReportsOverrunWithoutAdvancingDurableState) {
  const std::string name = UniqueJournalName(2);
  ShmGuard guard(name);
  auto journal =
      event_bus::ShmJournal::Create(name, CommitLayout(2));
  ASSERT_NE(journal, nullptr);
  event_bus::ShmPublisher<oms::WorkingOrderCommit> publisher(*journal);
  for (trading::OrderId order_id = 1; order_id <= 3; ++order_id) {
    ASSERT_TRUE(publisher.TryPush(MakeCommit(order_id)));
  }

  RecordingWorkingStore store;
  oms::AsyncPersistenceWorker worker(
      *journal, store,
      {
          .batch_size = 2,
          .max_batch_attempts = 1,
          .poll_interval = std::chrono::microseconds(1000),
          .retry_delay = std::chrono::milliseconds(0),
          .initial_sequence = 0,
      });
  ASSERT_TRUE(worker.Start());
  EXPECT_FALSE(worker.WaitForDrain(std::chrono::seconds(2)));
  worker.Stop();

  const auto stats = worker.Stats();
  EXPECT_TRUE(stats.failed);
  EXPECT_FALSE(stats.error.empty());
  EXPECT_EQ(stats.persisted_orders, 0U);
  EXPECT_EQ(stats.last_persisted_sequence, 0U);
  EXPECT_TRUE(store.order_ids().empty());
}

TEST(AsyncPersistenceWorkerTest, FailsAfterBatchRetriesAreExhausted) {
  const std::string name = UniqueJournalName(4);
  ShmGuard guard(name);
  auto journal =
      event_bus::ShmJournal::Create(name, CommitLayout(4));
  ASSERT_NE(journal, nullptr);
  event_bus::ShmPublisher<oms::WorkingOrderCommit> publisher(*journal);
  ASSERT_TRUE(publisher.TryPush(MakeCommit(1)));

  RecordingWorkingStore store;
  store.SetFailures(3);
  oms::AsyncPersistenceWorker worker(
      *journal, store,
      {
          .batch_size = 2,
          .max_batch_attempts = 2,
          .poll_interval = std::chrono::microseconds(1000),
          .retry_delay = std::chrono::milliseconds(0),
          .initial_sequence = 0,
      });
  ASSERT_TRUE(worker.Start());
  EXPECT_FALSE(worker.WaitForDrain(std::chrono::seconds(2)));
  worker.Stop();

  const auto stats = worker.Stats();
  EXPECT_TRUE(stats.failed);
  EXPECT_EQ(stats.failed_batch_attempts, 2U);
  EXPECT_EQ(stats.persisted_orders, 0U);
  EXPECT_FALSE(worker.Start());
}

TEST(AsyncPersistenceWorkerTest, RejectsIncompatibleJournalLayout) {
  const std::string name = UniqueJournalName(4);
  ShmGuard guard(name);
  const auto layout = event_bus::ShmJournalLayout::Create(
      event_bus::kShmSlotSize<oms::WorkingOrderCommit> + 64, 4);
  ASSERT_TRUE(layout.has_value());
  auto journal = event_bus::ShmJournal::Create(name, *layout);
  ASSERT_NE(journal, nullptr);

  RecordingWorkingStore store;
  oms::AsyncPersistenceWorker worker(*journal, store);
  EXPECT_FALSE(worker.Start());
  EXPECT_FALSE(worker.Stats().failed);
}
