#include "event_bus/shm_journal.h"

#include <array>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

struct TestPayload {
  std::uint64_t sequence{0};
  std::uint64_t value{0};
};

static_assert(event_bus::kShmSlotSize<TestPayload> == 128);
static_assert(event_bus::kShmSlotPayloadCapacity<TestPayload> == 64);

std::string UniqueName(std::string_view label) {
  static std::atomic<std::uint32_t> next{0};
  return "/tradeengine_f41_" + std::to_string(getpid()) + "_" +
         std::to_string(next.fetch_add(1)) + "_" + std::string(label);
}

class ScopedName final {
 public:
  explicit ScopedName(std::string_view label)
      : name_(UniqueName(label)) {}

  ~ScopedName() {
    static_cast<void>(event_bus::ShmJournal::Unlink(name_));
  }

  ScopedName(const ScopedName&) = delete;
  ScopedName& operator=(const ScopedName&) = delete;

  const std::string& get() const noexcept { return name_; }

 private:
  std::string name_;
};

std::span<const std::byte> Bytes(const TestPayload& payload) {
  return {reinterpret_cast<const std::byte*>(&payload),
          sizeof(payload)};
}

TestPayload PayloadFrom(std::span<const std::byte> bytes) {
  TestPayload payload;
  std::memcpy(&payload, bytes.data(), sizeof(payload));
  return payload;
}

event_bus::ShmJournalLayout TestLayout(std::uint64_t capacity = 4) {
  const auto layout = event_bus::ShmJournalLayout::Create(
      event_bus::kShmSlotSize<TestPayload>, capacity);
  EXPECT_TRUE(layout.has_value());
  return *layout;
}

void CorruptHeader(const std::string& name, auto mutator) {
  const int fd = shm_open(name.c_str(), O_RDWR, 0);
  ASSERT_GE(fd, 0);
  struct stat status {};
  ASSERT_EQ(fstat(fd, &status), 0);
  void* const mapping =
      mmap(nullptr, static_cast<std::size_t>(status.st_size),
           PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  ASSERT_NE(mapping, MAP_FAILED);
  mutator(static_cast<event_bus::ShmHeader*>(mapping));
  munmap(mapping, static_cast<std::size_t>(status.st_size));
  close(fd);
}

}  // namespace

TEST(ShmJournalLayoutTest, DefinesFixedHeaderAndAlignedPowerOfTwoSlots) {
  EXPECT_EQ(sizeof(event_bus::ShmHeader), 4096U);
  EXPECT_EQ(offsetof(event_bus::ShmHeader, write_seq), 64U);
  EXPECT_EQ(offsetof(event_bus::ShmHeader, active_epoch), 128U);
  EXPECT_EQ(offsetof(event_bus::ShmSlot<TestPayload>, data), 64U);

  EXPECT_FALSE(event_bus::ShmJournalLayout::Create(64, 4).has_value());
  EXPECT_FALSE(event_bus::ShmJournalLayout::Create(160, 4).has_value());
  EXPECT_FALSE(event_bus::ShmJournalLayout::Create(128, 3).has_value());
  EXPECT_FALSE(event_bus::ShmJournalLayout::Create(128, 0).has_value());

  const auto one_slot =
      event_bus::ShmJournalLayout::Create(128, 1);
  ASSERT_TRUE(one_slot.has_value());
  EXPECT_EQ(one_slot->total_size(), 4224U);
  EXPECT_EQ(one_slot->payload_capacity(), 64U);
  EXPECT_EQ(one_slot->SlotOffset(1), 4096U);

  const auto four_slots =
      event_bus::ShmJournalLayout::Create(256, 4);
  ASSERT_TRUE(four_slots.has_value());
  EXPECT_EQ(four_slots->total_size(), 5120U);
  EXPECT_EQ(four_slots->SlotOffset(5), 4096U);
}

TEST(ShmJournalTest, CreatesPersistsAndReopensWithMetadataChecks) {
  ScopedName name("round_trip");
  const auto layout = TestLayout(4);

  auto journal =
      event_bus::ShmJournal::Create(name.get(), layout);
  ASSERT_NE(journal, nullptr);
  EXPECT_TRUE(journal->writable());
  EXPECT_EQ(journal->header().magic.load(std::memory_order_acquire),
            event_bus::kShmJournalMagic);
  EXPECT_EQ(journal->header().version, event_bus::kShmJournalVersion);
  EXPECT_EQ(journal->layout().slot_size(), layout.slot_size());
  EXPECT_EQ(journal->layout().capacity(), 4U);
  EXPECT_EQ(journal->write_seq(), 0U);
  EXPECT_EQ(journal->active_epoch(), 0U);

  const TestPayload first{1, 0x123456789ULL};
  const auto sequence = journal->Append(Bytes(first));
  ASSERT_TRUE(sequence.has_value());
  EXPECT_EQ(*sequence, 1U);
  EXPECT_EQ(journal->write_seq(), 1U);
  EXPECT_EQ(
      journal->SlotCommitSequence(1).load(std::memory_order_acquire),
      1U);

  std::string error;
  EXPECT_EQ(event_bus::ShmJournal::Create(name.get(), layout, &error),
            nullptr);
  EXPECT_FALSE(error.empty());

  auto read_only =
      event_bus::ShmJournal::OpenReadOnly(name.get(), &error);
  ASSERT_NE(read_only, nullptr);
  EXPECT_FALSE(read_only->writable());
  EXPECT_EQ(read_only->write_seq(), 1U);
  EXPECT_FALSE(read_only->Append(Bytes(first)).has_value());
  EXPECT_EQ(PayloadFrom(read_only->SlotPayload(1)).value, first.value);

  journal.reset();
  auto reopened = event_bus::ShmJournal::Open(name.get(), &error);
  ASSERT_NE(reopened, nullptr);
  EXPECT_EQ(reopened->write_seq(), 1U);
  EXPECT_EQ(PayloadFrom(reopened->SlotPayload(1)).sequence, 1U);
  EXPECT_EQ(PayloadFrom(reopened->SlotPayload(1)).value, first.value);
}

TEST(ShmJournalTest, RejectsInvalidNamesMagicVersionAndFileSize) {
  std::string error;
  EXPECT_EQ(event_bus::ShmJournal::Create("bad/name", TestLayout(), &error),
            nullptr);
  EXPECT_FALSE(error.empty());

  {
    ScopedName name("bad_magic");
    auto journal =
        event_bus::ShmJournal::Create(name.get(), TestLayout());
    ASSERT_NE(journal, nullptr);
    journal.reset();
    CorruptHeader(name.get(), [](event_bus::ShmHeader* header) {
      header->magic.fetch_xor(1U, std::memory_order_release);
    });
    error.clear();
    EXPECT_EQ(event_bus::ShmJournal::Open(name.get(), &error), nullptr);
    EXPECT_NE(error.find("魔数"), std::string::npos);
  }

  {
    ScopedName name("bad_version");
    auto journal =
        event_bus::ShmJournal::Create(name.get(), TestLayout());
    ASSERT_NE(journal, nullptr);
    journal.reset();
    CorruptHeader(name.get(), [](event_bus::ShmHeader* header) {
      header->version += 1;
    });
    error.clear();
    EXPECT_EQ(event_bus::ShmJournal::Open(name.get(), &error), nullptr);
    EXPECT_NE(error.find("版本"), std::string::npos);
  }

  {
    ScopedName name("bad_size");
    auto journal =
        event_bus::ShmJournal::Create(name.get(), TestLayout());
    ASSERT_NE(journal, nullptr);
    journal.reset();
    const int fd = shm_open(name.get().c_str(), O_RDWR, 0);
    ASSERT_GE(fd, 0);
    ASSERT_EQ(ftruncate(fd, event_bus::kShmHeaderBytes), 0);
    close(fd);
    error.clear();
    EXPECT_EQ(event_bus::ShmJournal::Open(name.get(), &error), nullptr);
    EXPECT_NE(error.find("大小"), std::string::npos);
  }
}

TEST(ShmJournalTest, RecoversCommittedTailAndContinuesSequence) {
  ScopedName name("tail_recovery");
  auto journal =
      event_bus::ShmJournal::Create(name.get(), TestLayout(8));
  ASSERT_NE(journal, nullptr);
  for (std::uint64_t index = 1; index <= 3; ++index) {
    const TestPayload payload{index, index * 10};
    ASSERT_TRUE(journal->Append(Bytes(payload)).has_value());
  }

  journal->SlotCommitSequence(4).store(4, std::memory_order_release);
  EXPECT_EQ(journal->write_seq(), 3U);
  journal.reset();

  auto recovered = event_bus::ShmJournal::Open(name.get());
  ASSERT_NE(recovered, nullptr);
  EXPECT_EQ(recovered->write_seq(), 4U);

  const TestPayload next{5, 50};
  const auto sequence = recovered->Append(Bytes(next));
  ASSERT_TRUE(sequence.has_value());
  EXPECT_EQ(*sequence, 5U);
  EXPECT_EQ(recovered->write_seq(), 5U);
}

TEST(ShmJournalTest, RecoversExactSequenceAfterWriterIsKilled) {
  ScopedName name("kill_recovery");
  auto journal =
      event_bus::ShmJournal::Create(name.get(), TestLayout(16));
  ASSERT_NE(journal, nullptr);

  const TestPayload initial{1, 11};
  ASSERT_TRUE(journal->Append(Bytes(initial)).has_value());
  journal.reset();

  constexpr std::uint64_t kChildWrites = 17;
  const pid_t child = fork();
  ASSERT_GE(child, 0);
  if (child == 0) {
    auto child_journal = event_bus::ShmJournal::Open(name.get());
    if (!child_journal) {
      _exit(20);
    }
    for (std::uint64_t index = 0; index < kChildWrites; ++index) {
      const TestPayload payload{index + 2, index};
      if (!child_journal->Append(Bytes(payload))) {
        _exit(21);
      }
    }
    kill(getpid(), SIGKILL);
    _exit(22);
  }

  int status = 0;
  ASSERT_EQ(waitpid(child, &status, 0), child);
  ASSERT_TRUE(WIFSIGNALED(status));
  ASSERT_EQ(WTERMSIG(status), SIGKILL);

  auto reopened = event_bus::ShmJournal::Open(name.get());
  ASSERT_NE(reopened, nullptr);
  EXPECT_EQ(reopened->write_seq(), 1U + kChildWrites);
  const TestPayload last =
      PayloadFrom(reopened->SlotPayload(reopened->write_seq()));
  EXPECT_EQ(last.sequence, 1U + kChildWrites);
  EXPECT_EQ(last.value, kChildWrites - 1);
}

TEST(ShmJournalTest, WrapsSlotsAndClearsStalePadding) {
  ScopedName name("wrap");
  auto journal =
      event_bus::ShmJournal::Create(name.get(), TestLayout(1));
  ASSERT_NE(journal, nullptr);

  const std::array<std::byte, 16> full_payload{};
  ASSERT_TRUE(journal->Append(full_payload).has_value());
  const std::array<std::byte, 3> short_payload{
      std::byte{0x11}, std::byte{0x22}, std::byte{0x33}};
  ASSERT_TRUE(journal->Append(short_payload).has_value());

  EXPECT_EQ(journal->write_seq(), 2U);
  EXPECT_EQ(
      journal->SlotCommitSequence(2).load(std::memory_order_acquire),
      2U);
  const auto payload = journal->SlotPayload(2);
  EXPECT_EQ(payload[0], std::byte{0x11});
  EXPECT_EQ(payload[1], std::byte{0x22});
  EXPECT_EQ(payload[2], std::byte{0x33});
  for (std::size_t index = 3; index < payload.size(); ++index) {
    EXPECT_EQ(payload[index], std::byte{0});
  }
}
