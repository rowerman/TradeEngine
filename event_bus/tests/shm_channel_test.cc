#include "event_bus/shm_channel.h"

#include <atomic>
#include <cstdint>
#include <gtest/gtest.h>
#include <string>
#include <thread>
#include <unistd.h>

#include "trading_common/channel_concepts.h"

namespace {

struct TestMessage {
  std::uint64_t sequence{0};
  std::uint64_t value{0};
  std::uint64_t checksum{0};
  std::uint64_t reserved{0};
};

struct LargerMessage {
  TestMessage prefix{};
  std::uint64_t extra[8]{};
};

static_assert(event_bus::kShmSlotSize<TestMessage> == 128);
static_assert(event_bus::kShmSlotSize<LargerMessage> == 192);

static_assert(trading::EventOutputChannel<
              event_bus::ShmPublisher<TestMessage>, TestMessage>);
static_assert(trading::OrderInputChannel<
              event_bus::ShmSubscriber<TestMessage>, TestMessage>);

std::string UniqueName(std::string_view label) {
  static std::atomic<std::uint32_t> next{0};
  return "/tradeengine_f42_" + std::to_string(getpid()) + "_" +
         std::to_string(next.fetch_add(1)) + "_" + std::string(label);
}

class ScopedName final {
 public:
  explicit ScopedName(std::string_view label)
      : name_(UniqueName(label)) {}

  ~ScopedName() {
    static_cast<void>(event_bus::ShmJournal::Unlink(name_));
  }

  const std::string& get() const noexcept { return name_; }

 private:
  std::string name_;
};

event_bus::ShmJournalLayout MessageLayout(std::uint64_t capacity) {
  const auto layout = event_bus::ShmJournalLayout::Create(
      event_bus::kShmSlotSize<TestMessage>, capacity);
  EXPECT_TRUE(layout.has_value());
  return *layout;
}

}  // namespace

TEST(ShmChannelTest, PublishesAndMaintainsIndependentSubscriberCursors) {
  ScopedName name("independent");
  auto journal =
      event_bus::ShmJournal::Create(name.get(), MessageLayout(8));
  ASSERT_NE(journal, nullptr);

  event_bus::ShmPublisher<TestMessage> publisher(*journal);
  event_bus::ShmSubscriber<TestMessage> first(*journal);
  event_bus::ShmSubscriber<TestMessage> second(*journal);
  ASSERT_TRUE(publisher.valid());
  ASSERT_TRUE(first.valid());
  ASSERT_TRUE(second.valid());

  TestMessage output;
  EXPECT_EQ(first.TryRead(output), event_bus::ReadStatus::kEmpty);
  EXPECT_FALSE(first.TryPop(output));

  const TestMessage one{1, 11, 0x1111, 0};
  ASSERT_TRUE(publisher.TryPush(one));
  EXPECT_EQ(publisher.write_seq(), 1U);
  ASSERT_EQ(first.TryRead(output), event_bus::ReadStatus::kOk);
  EXPECT_EQ(output.value, one.value);
  EXPECT_EQ(first.read_seq(), 1U);
  EXPECT_EQ(second.read_seq(), 0U);

  ASSERT_EQ(second.TryRead(output), event_bus::ReadStatus::kOk);
  EXPECT_EQ(output.value, one.value);
  EXPECT_EQ(second.read_seq(), 1U);
  EXPECT_EQ(first.TryRead(output), event_bus::ReadStatus::kEmpty);

  const TestMessage two{2, 22, 0x2222, 0};
  ASSERT_TRUE(publisher.TryPush(two));
  EXPECT_EQ(publisher.write_seq(), 2U);
  EXPECT_TRUE(first.TryPop(output));
  EXPECT_EQ(output.value, two.value);
  EXPECT_FALSE(first.TryPop(output));
  EXPECT_EQ(second.TryPop(output), true);
  EXPECT_EQ(output.value, two.value);
}

TEST(ShmChannelTest, ReportsOverrunAndResumesAtOldestRetainedMessage) {
  ScopedName name("overrun");
  auto journal =
      event_bus::ShmJournal::Create(name.get(), MessageLayout(2));
  ASSERT_NE(journal, nullptr);

  event_bus::ShmPublisher<TestMessage> publisher(*journal);
  event_bus::ShmSubscriber<TestMessage> subscriber(*journal);
  for (std::uint64_t sequence = 1; sequence <= 3; ++sequence) {
    const TestMessage message{sequence, sequence * 10, sequence, 0};
    ASSERT_TRUE(publisher.TryPush(message));
  }

  TestMessage output;
  EXPECT_EQ(subscriber.TryRead(output),
            event_bus::ReadStatus::kOverrun);
  EXPECT_EQ(subscriber.read_seq(), 1U);

  ASSERT_EQ(subscriber.TryRead(output), event_bus::ReadStatus::kOk);
  EXPECT_EQ(output.sequence, 2U);
  ASSERT_EQ(subscriber.TryRead(output), event_bus::ReadStatus::kOk);
  EXPECT_EQ(output.sequence, 3U);
  EXPECT_EQ(subscriber.TryRead(output), event_bus::ReadStatus::kEmpty);

  event_bus::ShmSubscriber<TestMessage> pop_subscriber(*journal);
  EXPECT_FALSE(pop_subscriber.TryPop(output));
  EXPECT_EQ(pop_subscriber.read_seq(), 1U);
  EXPECT_TRUE(pop_subscriber.TryPop(output));
  EXPECT_EQ(output.sequence, 2U);
}

TEST(ShmChannelTest, RejectsIncompatibleSlotLayouts) {
  ScopedName name("layout");
  const auto larger_layout = event_bus::ShmJournalLayout::Create(
      event_bus::kShmSlotSize<LargerMessage>, 4);
  ASSERT_TRUE(larger_layout.has_value());
  auto journal = event_bus::ShmJournal::Create(name.get(), *larger_layout);
  ASSERT_NE(journal, nullptr);

  event_bus::ShmPublisher<TestMessage> publisher(*journal);
  event_bus::ShmSubscriber<TestMessage> subscriber(*journal);
  EXPECT_FALSE(publisher.valid());
  EXPECT_FALSE(subscriber.valid());

  const TestMessage message;
  EXPECT_FALSE(publisher.TryPush(message));
  TestMessage output;
  EXPECT_EQ(subscriber.TryRead(output),
            event_bus::ReadStatus::kOverrun);
}

TEST(ShmChannelTest, RejectsSlotInvalidatedDuringOptimisticRead) {
  ScopedName name("validation");
  auto journal =
      event_bus::ShmJournal::Create(name.get(), MessageLayout(4));
  ASSERT_NE(journal, nullptr);

  event_bus::ShmPublisher<TestMessage> publisher(*journal);
  event_bus::ShmSubscriber<TestMessage> subscriber(*journal);
  ASSERT_TRUE(publisher.TryPush(TestMessage{1, 10, 1, 0}));
  journal->SlotCommitSequence(1).store(0, std::memory_order_release);

  TestMessage output;
  EXPECT_EQ(subscriber.TryRead(output),
            event_bus::ReadStatus::kOverrun);
  EXPECT_EQ(subscriber.read_seq(), 1U);

  ASSERT_TRUE(publisher.TryPush(TestMessage{2, 20, 2, 0}));
  ASSERT_EQ(subscriber.TryRead(output), event_bus::ReadStatus::kOk);
  EXPECT_EQ(output.sequence, 2U);
}

TEST(ShmChannelTest, NeverAcceptsTornMessageDuringContinuousOverwrite) {
  constexpr std::uint64_t kWriteCount = 200'000;
  constexpr std::uint64_t kReserved = 0xCAFEBABE12345678ULL;
  ScopedName name("tearing");
  auto journal =
      event_bus::ShmJournal::Create(name.get(), MessageLayout(4));
  ASSERT_NE(journal, nullptr);

  event_bus::ShmPublisher<TestMessage> publisher(*journal);
  event_bus::ShmSubscriber<TestMessage> subscriber(*journal);
  std::atomic<bool> writer_done{false};
  std::atomic<bool> push_failed{false};
  std::thread writer([&] {
    for (std::uint64_t sequence = 1; sequence <= kWriteCount; ++sequence) {
      const TestMessage message{
          sequence,
          sequence * 17,
          sequence ^ kReserved,
          kReserved,
      };
      if (!publisher.TryPush(message)) {
        push_failed.store(true, std::memory_order_release);
        break;
      }
    }
    writer_done.store(true, std::memory_order_release);
  });

  std::uint64_t accepted = 0;
  std::uint64_t torn = 0;
  TestMessage output;
  while (subscriber.read_seq() < kWriteCount ||
         !writer_done.load(std::memory_order_acquire)) {
    const event_bus::ReadStatus status = subscriber.TryRead(output);
    if (status == event_bus::ReadStatus::kEmpty) {
      std::this_thread::yield();
      continue;
    }
    if (status == event_bus::ReadStatus::kOverrun) {
      continue;
    }

    ++accepted;
    const std::uint64_t sequence = subscriber.read_seq();
    if (output.sequence != sequence ||
        output.value != sequence * 17 ||
        output.checksum != (sequence ^ kReserved) ||
        output.reserved != kReserved) {
      ++torn;
    }
  }
  writer.join();

  EXPECT_GT(accepted, 0U);
  EXPECT_EQ(torn, 0U);
  EXPECT_FALSE(push_failed.load(std::memory_order_acquire));
}
