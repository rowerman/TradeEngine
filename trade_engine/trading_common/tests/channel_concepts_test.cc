#include "trading_common/channel_concepts.h"
#include "trading_common/inproc_channel_adapter.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <utility>

namespace {

class TwoSlotQueue {
 public:
  using value_type = int;

  [[nodiscard]] bool TryPush(const int& value) noexcept {
    if (size_ == values_.size()) {
      return false;
    }
    values_[(head_ + size_) % values_.size()] = value;
    ++size_;
    return true;
  }

  [[nodiscard]] bool TryPop(int& value) noexcept {
    if (size_ == 0) {
      return false;
    }
    value = values_[head_];
    head_ = (head_ + 1) % values_.size();
    --size_;
    return true;
  }

 private:
  std::array<int, 2> values_{};
  std::size_t head_{0};
  std::size_t size_{0};
};

struct PopOnlyQueue {
  using value_type = int;
  bool TryPop(int&) noexcept;
};

struct InvalidPopQueue {
  using value_type = int;
  void TryPop(int&) noexcept;
};

struct InvalidPushQueue {
  using value_type = int;
  bool TryPush(int&) noexcept;
};

struct VoidPushQueue {
  using value_type = int;
  void TryPush(const int&) noexcept;
};

struct ThrowingQueue {
  using value_type = int;
  bool TryPush(const int&);
  bool TryPop(int&);
};

struct MpscLikeQueue {
  using value_type = int;

  bool Push(const int& value) noexcept {
    output = value;
    ++push_count;
    return true;
  }

  bool TryPop(int&) noexcept {
    return false;
  }

  int output{0};
  int push_count{0};
};

struct SpmcLikeQueue {
  using value_type = int;

  void Publish(const int& value) noexcept {
    output = value;
    ++publish_count;
  }

  bool TryPop(int&) noexcept {
    return false;
  }

  int output{0};
  int publish_count{0};
};

using QueueAdapter = trading::InProcQueueAdapter<TwoSlotQueue>;

static_assert(trading::OrderInputChannel<TwoSlotQueue, int>);
static_assert(trading::EventOutputChannel<TwoSlotQueue, int>);
static_assert(!trading::OrderInputChannel<InvalidPopQueue, int>);
static_assert(!trading::EventOutputChannel<InvalidPushQueue, int>);
static_assert(!trading::EventOutputChannel<VoidPushQueue, int>);
static_assert(trading::OrderInputChannel<ThrowingQueue, int>);

static_assert(trading::OrderInputChannel<QueueAdapter, int>);
static_assert(trading::EventOutputChannel<QueueAdapter, int>);
static_assert(sizeof(QueueAdapter) == sizeof(TwoSlotQueue*));
static_assert(trading::OrderInputChannel<
              trading::InProcQueueAdapter<PopOnlyQueue>, int>);
static_assert(!trading::EventOutputChannel<
              trading::InProcQueueAdapter<PopOnlyQueue>, int>);

static_assert(trading::EventOutputChannel<
              trading::InProcQueueAdapter<MpscLikeQueue>, int>);
static_assert(trading::OrderInputChannel<
              trading::InProcQueueAdapter<MpscLikeQueue>, int>);
static_assert(trading::EventOutputChannel<
              trading::InProcQueueAdapter<SpmcLikeQueue>, int>);
static_assert(trading::OrderInputChannel<
              trading::InProcQueueAdapter<SpmcLikeQueue>, int>);

static_assert(noexcept(std::declval<QueueAdapter&>().TryPush(
    std::declval<const int&>())));
static_assert(
    noexcept(std::declval<QueueAdapter&>().TryPop(std::declval<int&>())));
static_assert(!noexcept(std::declval<
                        trading::InProcQueueAdapter<ThrowingQueue>&>()
                            .TryPush(std::declval<const int&>())));
static_assert(!noexcept(std::declval<
                        trading::InProcQueueAdapter<ThrowingQueue>&>()
                            .TryPop(std::declval<int&>())));

TEST(InProcQueueAdapterTest, ForwardsQueueOperationsInFifoOrder) {
  TwoSlotQueue queue;
  QueueAdapter adapter{queue};
  int value = 0;

  EXPECT_FALSE(adapter.TryPop(value));
  EXPECT_TRUE(adapter.TryPush(11));
  EXPECT_TRUE(adapter.TryPush(22));
  EXPECT_FALSE(adapter.TryPush(33));
  EXPECT_TRUE(adapter.TryPop(value));
  EXPECT_EQ(value, 11);
  EXPECT_TRUE(adapter.TryPop(value));
  EXPECT_EQ(value, 22);
  EXPECT_FALSE(adapter.TryPop(value));
}

TEST(InProcQueueAdapterTest, AdaptsMpscAndSpmcProducerMethods) {
  MpscLikeQueue mpsc_queue;
  trading::InProcQueueAdapter<MpscLikeQueue> mpsc{mpsc_queue};
  ASSERT_TRUE(mpsc.TryPush(41));
  EXPECT_EQ(mpsc_queue.output, 41);
  EXPECT_EQ(mpsc_queue.push_count, 1);

  SpmcLikeQueue spmc_queue;
  trading::InProcQueueAdapter<SpmcLikeQueue> spmc{spmc_queue};
  ASSERT_TRUE(spmc.TryPush(42));
  EXPECT_EQ(spmc_queue.output, 42);
  EXPECT_EQ(spmc_queue.publish_count, 1);
}

}  // namespace
