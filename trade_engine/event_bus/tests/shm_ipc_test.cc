#include "event_bus/shm_channel.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <gtest/gtest.h>
#include <iomanip>
#include <iostream>
#include <memory>
#include <new>
#include <sched.h>
#include <sstream>
#include <string>
#include <sys/mman.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>

#include "feedhub/bus/broadcast_ring_buffer.h"

namespace {

constexpr std::uint64_t kMessageCount = 5'000'000;
constexpr std::size_t kReaderCount = 3;
constexpr std::uint64_t kCapacity = 65'536;
constexpr std::uint64_t kMaxInFlight = 4'096;
constexpr std::uint64_t kProgressInterval = 256;
constexpr std::uint64_t kBackpressureCheckInterval = 64;
constexpr std::uint64_t kMessageSalt = 0x6A09E667F3BCC909ULL;
constexpr std::uint64_t kPaddingValue = 0xFEEDFACE12345678ULL;

struct IpcMessage {
  std::uint64_t sequence{0};
  std::uint64_t published_ns{0};
  std::uint64_t checksum{0};
  std::uint64_t padding{0};
};

static_assert(event_bus::kShmSlotSize<IpcMessage> == 128);

std::uint64_t Checksum(std::uint64_t sequence) {
  return (sequence * 0x9E3779B97F4A7C15ULL) ^ kMessageSalt;
}

std::uint64_t NowNs() {
  struct timespec time {};
  clock_gettime(CLOCK_MONOTONIC_RAW, &time);
  return static_cast<std::uint64_t>(time.tv_sec) * 1'000'000'000ULL +
         static_cast<std::uint64_t>(time.tv_nsec);
}

bool IsValid(const IpcMessage& message,
             std::uint64_t expected_sequence,
             std::uint64_t observed_ns) {
  return message.sequence == expected_sequence &&
         message.checksum == Checksum(expected_sequence) &&
         message.padding == kPaddingValue &&
         message.published_ns != 0 &&
         message.published_ns <= observed_ns;
}

struct ReaderMetrics {
  std::uint64_t received{0};
  std::uint64_t overruns{0};
  std::uint64_t tears{0};
  std::uint64_t latency_sum_ns{0};
  std::uint64_t latency_max_ns{0};
};

struct SharedReader {
  alignas(64) std::atomic<std::uint64_t> progress{0};
  std::atomic<std::uint64_t> received{0};
  std::atomic<std::uint64_t> overruns{0};
  std::atomic<std::uint64_t> tears{0};
  std::atomic<std::uint64_t> latency_sum_ns{0};
  std::atomic<std::uint64_t> latency_max_ns{0};
};

struct alignas(64) SharedProcessState {
  std::atomic<std::uint32_t> ready{0};
  std::atomic<std::uint32_t> failed{0};
  std::array<SharedReader, kReaderCount> readers{};
};

struct BenchmarkResult {
  std::uint64_t elapsed_ns{0};
  double messages_per_second{0.0};
  std::uint64_t received{0};
  std::uint64_t overruns{0};
  std::uint64_t tears{0};
  std::uint64_t average_latency_ns{0};
  std::uint64_t max_latency_ns{0};
};

std::string UniqueName() {
  return "/tradeengine_f42_ipc_" + std::to_string(getpid()) +
         "_5000000";
}

class ScopedName final {
 public:
  explicit ScopedName(std::string name) : name_(std::move(name)) {}

  ~ScopedName() {
    static_cast<void>(event_bus::ShmJournal::Unlink(name_));
  }

  const std::string& get() const noexcept { return name_; }

 private:
  std::string name_;
};

std::uint64_t MinIpcProgress(
    const SharedProcessState& state) noexcept {
  std::uint64_t minimum = UINT64_MAX;
  for (const SharedReader& reader : state.readers) {
    const std::uint64_t progress =
        reader.progress.load(std::memory_order_acquire);
    minimum = progress < minimum ? progress : minimum;
  }
  return minimum;
}

void StoreIpcReaderMetrics(SharedReader& destination,
                           const ReaderMetrics& source) {
  destination.progress.store(kMessageCount, std::memory_order_release);
  destination.received.store(source.received, std::memory_order_release);
  destination.overruns.store(source.overruns, std::memory_order_release);
  destination.tears.store(source.tears, std::memory_order_release);
  destination.latency_sum_ns.store(
      source.latency_sum_ns, std::memory_order_release);
  destination.latency_max_ns.store(
      source.latency_max_ns, std::memory_order_release);
}

[[noreturn]] void RunReaderProcess(const std::string& name,
                                   std::size_t reader_index,
                                   SharedProcessState& state) {
  auto journal = event_bus::ShmJournal::OpenReadOnly(name);
  if (!journal) {
    state.failed.store(1, std::memory_order_release);
    state.readers[reader_index].progress.store(
        kMessageCount, std::memory_order_release);
    _exit(20);
  }

  event_bus::ShmSubscriber<IpcMessage> subscriber(*journal);
  if (!subscriber.valid()) {
    state.failed.store(1, std::memory_order_release);
    state.readers[reader_index].progress.store(
        kMessageCount, std::memory_order_release);
    _exit(21);
  }

  ReaderMetrics metrics;
  state.ready.fetch_add(1, std::memory_order_release);
  std::uint64_t empty_spins = 0;
  while (subscriber.read_seq() < kMessageCount &&
         state.failed.load(std::memory_order_acquire) == 0) {
    IpcMessage message;
    const event_bus::ReadStatus status = subscriber.TryRead(message);
    if (status == event_bus::ReadStatus::kEmpty) {
      ++empty_spins;
      if ((empty_spins & 0xFFU) == 0) {
        sched_yield();
      }
      continue;
    }
    if (status == event_bus::ReadStatus::kOverrun) {
      ++metrics.overruns;
      state.readers[reader_index].progress.store(
          subscriber.read_seq(), std::memory_order_release);
      continue;
    }

    const std::uint64_t observed_ns = NowNs();
    const std::uint64_t sequence = subscriber.read_seq();
    ++metrics.received;
    if (!IsValid(message, sequence, observed_ns)) {
      ++metrics.tears;
    } else {
      const std::uint64_t latency_ns =
          observed_ns - message.published_ns;
      metrics.latency_sum_ns += latency_ns;
      metrics.latency_max_ns =
          latency_ns > metrics.latency_max_ns
              ? latency_ns
              : metrics.latency_max_ns;
    }

    if (sequence % kProgressInterval == 0) {
      state.readers[reader_index].progress.store(
          sequence, std::memory_order_release);
    }
  }

  StoreIpcReaderMetrics(state.readers[reader_index], metrics);
  _exit(0);
}

BenchmarkResult RunIpcBenchmark(const std::string& name,
                                event_bus::ShmJournal& journal,
                                SharedProcessState& state) {
  event_bus::ShmPublisher<IpcMessage> publisher(journal);
  EXPECT_TRUE(publisher.valid());

  std::array<pid_t, kReaderCount> children{};
  for (std::size_t index = 0; index < kReaderCount; ++index) {
    const pid_t child = fork();
    if (child == 0) {
      RunReaderProcess(name, index, state);
    }
    children[index] = child;
    if (child < 0) {
      state.failed.store(1, std::memory_order_release);
      break;
    }
  }

  while (state.ready.load(std::memory_order_acquire) < kReaderCount &&
         state.failed.load(std::memory_order_acquire) == 0) {
    sched_yield();
  }

  const std::uint64_t start_ns = NowNs();
  for (std::uint64_t sequence = 1; sequence <= kMessageCount; ++sequence) {
    if (sequence % kBackpressureCheckInterval == 0) {
      while (state.failed.load(std::memory_order_acquire) == 0 &&
             sequence - MinIpcProgress(state) >
                 kMaxInFlight) {
        sched_yield();
      }
    }
    if (state.failed.load(std::memory_order_acquire) != 0) {
      break;
    }

    const IpcMessage message{
        sequence,
        NowNs(),
        Checksum(sequence),
        kPaddingValue,
    };
    if (!publisher.TryPush(message)) {
      state.failed.store(1, std::memory_order_release);
      break;
    }
  }
  const std::uint64_t elapsed_ns = NowNs() - start_ns;

  bool children_ok = true;
  for (const pid_t child : children) {
    if (child <= 0) {
      children_ok = false;
      continue;
    }
    int status = 0;
    pid_t waited = -1;
    do {
      waited = waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
      children_ok = false;
    }
  }

  BenchmarkResult result;
  result.elapsed_ns = elapsed_ns;
  result.messages_per_second =
      elapsed_ns == 0
          ? 0.0
          : static_cast<double>(kMessageCount) * 1'000'000'000.0 /
                static_cast<double>(elapsed_ns);
  for (const SharedReader& reader : state.readers) {
    result.received +=
        reader.received.load(std::memory_order_acquire);
    result.overruns +=
        reader.overruns.load(std::memory_order_acquire);
    result.tears += reader.tears.load(std::memory_order_acquire);
    result.max_latency_ns = std::max(
        result.max_latency_ns,
        reader.latency_max_ns.load(std::memory_order_acquire));
    result.average_latency_ns +=
        reader.latency_sum_ns.load(std::memory_order_acquire) /
        kMessageCount;
  }
  result.average_latency_ns /= kReaderCount;

  EXPECT_TRUE(children_ok);
  EXPECT_EQ(state.failed.load(std::memory_order_acquire), 0U);
  return result;
}

BenchmarkResult RunInProcBenchmark() {
  using Ring = feedhub::BroadcastRingBuffer<IpcMessage, kCapacity>;
  auto ring = std::make_unique<Ring>();
  std::array<std::atomic<std::uint64_t>, kReaderCount> progress{};
  std::array<std::atomic<std::uint32_t>, kReaderCount> ready{};
  std::array<ReaderMetrics, kReaderCount> metrics{};
  std::array<std::thread, kReaderCount> readers;

  for (std::size_t index = 0; index < kReaderCount; ++index) {
    readers[index] = std::thread([&, index] {
      Ring::ConsumerCursor cursor(*ring);
      ReaderMetrics local;
      ready[index].store(1, std::memory_order_release);
      std::uint64_t empty_spins = 0;
      while (cursor.read_seq() < kMessageCount) {
        IpcMessage message;
        const feedhub::BroadcastReadStatus status =
            cursor.TryRead(message);
        if (status == feedhub::BroadcastReadStatus::kEmpty) {
          ++empty_spins;
          if ((empty_spins & 0xFFU) == 0) {
            sched_yield();
          }
          continue;
        }
        if (status == feedhub::BroadcastReadStatus::kOverrun) {
          ++local.overruns;
          progress[index].store(
              cursor.read_seq(), std::memory_order_release);
          continue;
        }

        const std::uint64_t observed_ns = NowNs();
        const std::uint64_t sequence = cursor.read_seq();
        ++local.received;
        if (!IsValid(message, sequence, observed_ns)) {
          ++local.tears;
        } else {
          const std::uint64_t latency_ns =
              observed_ns - message.published_ns;
          local.latency_sum_ns += latency_ns;
          local.latency_max_ns =
              latency_ns > local.latency_max_ns
                  ? latency_ns
                  : local.latency_max_ns;
        }
        if (sequence % kProgressInterval == 0) {
          progress[index].store(
              sequence, std::memory_order_release);
        }
      }
      metrics[index] = local;
    });
  }

  bool all_ready = false;
  while (!all_ready) {
    all_ready = true;
    for (const auto& reader : ready) {
      all_ready =
          all_ready &&
          reader.load(std::memory_order_acquire) != 0;
    }
    if (!all_ready) {
      sched_yield();
    }
  }

  const std::uint64_t start_ns = NowNs();
  for (std::uint64_t sequence = 1; sequence <= kMessageCount; ++sequence) {
    if (sequence % kBackpressureCheckInterval == 0) {
      std::uint64_t minimum = UINT64_MAX;
      for (const auto& reader_progress : progress) {
        const std::uint64_t value =
            reader_progress.load(std::memory_order_acquire);
        minimum = value < minimum ? value : minimum;
      }
      while (sequence - minimum > kMaxInFlight) {
        sched_yield();
        minimum = UINT64_MAX;
        for (const auto& reader_progress : progress) {
          const std::uint64_t value =
              reader_progress.load(std::memory_order_acquire);
          minimum = value < minimum ? value : minimum;
        }
      }
    }

    ring->Publish(IpcMessage{
        sequence,
        NowNs(),
        Checksum(sequence),
        kPaddingValue,
    });
  }
  const std::uint64_t elapsed_ns = NowNs() - start_ns;
  for (std::thread& reader : readers) {
    reader.join();
  }

  BenchmarkResult result;
  result.elapsed_ns = elapsed_ns;
  result.messages_per_second =
      elapsed_ns == 0
          ? 0.0
          : static_cast<double>(kMessageCount) * 1'000'000'000.0 /
                static_cast<double>(elapsed_ns);
  for (const ReaderMetrics& reader : metrics) {
    result.received += reader.received;
    result.overruns += reader.overruns;
    result.tears += reader.tears;
    result.max_latency_ns =
        reader.latency_max_ns > result.max_latency_ns
            ? reader.latency_max_ns
            : result.max_latency_ns;
    result.average_latency_ns +=
        reader.latency_sum_ns / kMessageCount;
  }
  result.average_latency_ns /= kReaderCount;
  return result;
}

std::string ToJson(const BenchmarkResult& ipc,
                   const BenchmarkResult& inproc) {
  std::ostringstream output;
  output << std::fixed << std::setprecision(2);
  output
      << "{\n"
      << "  \"feature\": \"F4.2\",\n"
      << "  \"messages\": " << kMessageCount << ",\n"
      << "  \"readers\": " << kReaderCount << ",\n"
      << "  \"capacity\": " << kCapacity << ",\n"
      << "  \"ipc\": {\n"
      << "    \"elapsed_ns\": " << ipc.elapsed_ns << ",\n"
      << "    \"messages_per_second\": "
      << ipc.messages_per_second << ",\n"
      << "    \"received\": " << ipc.received << ",\n"
      << "    \"overruns\": " << ipc.overruns << ",\n"
      << "    \"tears\": " << ipc.tears << ",\n"
      << "    \"average_latency_ns\": "
      << ipc.average_latency_ns << ",\n"
      << "    \"max_latency_ns\": " << ipc.max_latency_ns << "\n"
      << "  },\n"
      << "  \"in_process\": {\n"
      << "    \"elapsed_ns\": " << inproc.elapsed_ns << ",\n"
      << "    \"messages_per_second\": "
      << inproc.messages_per_second << ",\n"
      << "    \"received\": " << inproc.received << ",\n"
      << "    \"overruns\": " << inproc.overruns << ",\n"
      << "    \"tears\": " << inproc.tears << ",\n"
      << "    \"average_latency_ns\": "
      << inproc.average_latency_ns << ",\n"
      << "    \"max_latency_ns\": " << inproc.max_latency_ns << "\n"
      << "  },\n"
      << "  \"result\": \""
      << ((ipc.received == kMessageCount * kReaderCount &&
           ipc.overruns == 0 && ipc.tears == 0 &&
           inproc.received == kMessageCount * kReaderCount &&
           inproc.overruns == 0 && inproc.tears == 0)
              ? "PASS"
              : "FAIL")
      << "\"\n"
      << "}\n";
  return output.str();
}

}  // namespace

TEST(ShmIpcTest, TransfersFiveMillionMessagesToThreeProcessesAndBenchmarks) {
  ScopedName name(UniqueName());
  const auto layout = event_bus::ShmJournalLayout::Create(
      event_bus::kShmSlotSize<IpcMessage>, kCapacity);
  ASSERT_TRUE(layout.has_value());
  auto journal = event_bus::ShmJournal::Create(name.get(), *layout);
  ASSERT_NE(journal, nullptr);

  void* const mapping =
      mmap(nullptr, sizeof(SharedProcessState),
           PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  ASSERT_NE(mapping, MAP_FAILED);
  auto* const state =
      new (mapping) SharedProcessState{};

  const BenchmarkResult ipc =
      RunIpcBenchmark(name.get(), *journal, *state);
  journal.reset();

  const BenchmarkResult inproc = RunInProcBenchmark();
  const std::uint64_t expected_received =
      kMessageCount * kReaderCount;
  ASSERT_EQ(ipc.received, expected_received);
  ASSERT_EQ(ipc.overruns, 0U);
  ASSERT_EQ(ipc.tears, 0U);
  ASSERT_EQ(inproc.received, expected_received);
  ASSERT_EQ(inproc.overruns, 0U);
  ASSERT_EQ(inproc.tears, 0U);

  RecordProperty("ipc_elapsed_ns", std::to_string(ipc.elapsed_ns));
  RecordProperty("ipc_messages_per_second",
                 std::to_string(ipc.messages_per_second));
  RecordProperty("ipc_average_latency_ns",
                 std::to_string(ipc.average_latency_ns));
  RecordProperty("inproc_elapsed_ns",
                 std::to_string(inproc.elapsed_ns));

  std::cout << "\n" << ToJson(ipc, inproc) << std::flush;
  state->~SharedProcessState();
  ASSERT_EQ(munmap(mapping, sizeof(SharedProcessState)), 0);
}
