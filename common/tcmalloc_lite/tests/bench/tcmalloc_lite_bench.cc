#include "te/mem/tcmalloc_lite.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory_resource>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
using TimePoint = Clock::time_point;

constexpr std::size_t kLocalBatchSize = 64;
constexpr std::size_t kCrossBatchSize = 64;
constexpr std::size_t kQueueCapacity = 32;
constexpr std::uint64_t kLatencyStride = 16;
constexpr std::size_t kMaxSamplesPerThread = 4096;

struct Item {
  void* pointer;
  std::size_t size;
};

struct Batch {
  std::array<Item, kCrossBatchSize> items{};
  std::size_t size{0};
};

using AllocateFunction = void* (*)(std::size_t);
using DeallocateFunction = void (*)(void*, std::size_t);

struct Backend {
  const char* name;
  AllocateFunction allocate;
  DeallocateFunction deallocate;
};

struct WorkerResult {
  std::uint64_t completed_ops{0};
  std::vector<std::int64_t> latency_samples;
};

struct Measurement {
  std::uint64_t completed_ops{0};
  double elapsed_seconds{0.0};
  std::vector<std::int64_t> latency_samples;
};

void* AllocateTcMalloc(std::size_t size) {
  return te::mem::Allocate(size);
}

void DeallocateTcMalloc(void* pointer, std::size_t size) {
  te::mem::Deallocate(pointer, size);
}

void* AllocateGlibc(std::size_t size) {
  return std::malloc(size);
}

void DeallocateGlibc(void* pointer, std::size_t) {
  std::free(pointer);
}

void* AllocatePmr(std::size_t size) {
  return std::pmr::new_delete_resource()->allocate(
      size, alignof(std::max_align_t));
}

void DeallocatePmr(void* pointer, std::size_t size) {
  std::pmr::new_delete_resource()->deallocate(
      pointer, size, alignof(std::max_align_t));
}

void KeepAllocation(void* pointer, std::size_t size) {
  if (pointer == nullptr) {
    std::fputs("allocation failed\n", stderr);
    std::abort();
  }
  volatile auto* bytes = static_cast<unsigned char*>(pointer);
  bytes[0] = static_cast<unsigned char>(size);
  bytes[size - 1] = static_cast<unsigned char>(size >> 8U);
}

std::uint64_t NextRandom(std::uint64_t& state) {
  state ^= state << 13U;
  state ^= state >> 7U;
  state ^= state << 17U;
  return state;
}

std::size_t MixedSize(std::uint64_t& state) {
  constexpr std::array<std::size_t, 7> kSizes{
      8, 24, 64, 128, 512, 4096, 16384};
  return kSizes[NextRandom(state) % kSizes.size()];
}

void FillBatch(
    const Backend& backend,
    bool mixed_sizes,
    std::uint64_t& random_state,
    Item* items,
    std::size_t batch_size) {
  for (std::size_t i = 0; i < batch_size; ++i) {
    const std::size_t size = mixed_sizes ? MixedSize(random_state) : 64;
    void* const pointer = backend.allocate(size);
    KeepAllocation(pointer, size);
    items[i] = {pointer, size};
  }
}

void ReleaseBatch(
    const Backend& backend,
    Item* items,
    std::size_t batch_size) {
  for (std::size_t i = batch_size; i > 0; --i) {
    backend.deallocate(items[i - 1].pointer, items[i - 1].size);
  }
}

class StartGate {
 public:
  explicit StartGate(std::size_t participants)
      : participants_(participants) {}

  TimePoint WaitForStart() {
    std::unique_lock<std::mutex> lock(mutex_);
    ++ready_;
    if (ready_ == participants_) {
      condition_.notify_all();
    }
    condition_.wait(lock, [this] { return started_; });
    return start_time_;
  }

  TimePoint Start() {
    std::unique_lock<std::mutex> lock(mutex_);
    condition_.wait(lock, [this] { return ready_ == participants_; });
    start_time_ = Clock::now();
    started_ = true;
    condition_.notify_all();
    return start_time_;
  }

 private:
  std::size_t participants_;
  std::size_t ready_{0};
  bool started_{false};
  TimePoint start_time_{};
  std::mutex mutex_;
  std::condition_variable condition_;
};

void RunLocalWorkers(
    const Backend& backend,
    bool mixed_sizes,
    std::size_t thread_count,
    std::chrono::milliseconds duration,
    bool collect_latency,
    Measurement& measurement) {
  std::vector<WorkerResult> results(thread_count);
  if (collect_latency) {
    for (WorkerResult& result : results) {
      result.latency_samples.reserve(kMaxSamplesPerThread);
    }
  }

  StartGate gate(thread_count);
  std::vector<std::thread> workers;
  workers.reserve(thread_count);
  for (std::size_t worker = 0; worker < thread_count; ++worker) {
    workers.emplace_back([&, worker] {
      const TimePoint start = gate.WaitForStart();
      const TimePoint deadline = start + duration;
      std::uint64_t random_state =
          0x9e3779b97f4a7c15ULL ^
          (static_cast<std::uint64_t>(worker) << 32U) ^ worker;
      std::size_t batch_index = 0;
      while (Clock::now() < deadline) {
        const bool timed = collect_latency &&
                           (batch_index % kLatencyStride == 0) &&
                           (results[worker].latency_samples.size() <
                            kMaxSamplesPerThread);
        const TimePoint batch_start = timed ? Clock::now() : TimePoint{};
        std::array<Item, kLocalBatchSize> items{};
        FillBatch(
            backend, mixed_sizes, random_state, items.data(),
            items.size());
        ReleaseBatch(backend, items.data(), items.size());
        results[worker].completed_ops += items.size();
        if (timed) {
          results[worker].latency_samples.push_back(
              std::chrono::duration_cast<std::chrono::nanoseconds>(
                  Clock::now() - batch_start)
                  .count());
        }
        ++batch_index;
      }
    });
  }
  const TimePoint start = gate.Start();
  for (std::thread& worker : workers) {
    worker.join();
  }
  const TimePoint end = Clock::now();

  for (WorkerResult& result : results) {
    measurement.completed_ops += result.completed_ops;
    if (collect_latency) {
      measurement.latency_samples.insert(
          measurement.latency_samples.end(),
          result.latency_samples.begin(),
          result.latency_samples.end());
    }
  }
  measurement.elapsed_seconds =
      std::chrono::duration<double>(end - start).count();
}

class BatchQueue {
 public:
  explicit BatchQueue(std::size_t producers)
      : producers_left_(producers) {}

  bool TryPush(Batch&& batch, TimePoint deadline) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (!space_available_.wait_until(lock, deadline, [this] {
          return size_ < slots_.size();
        })) {
      return false;
    }
    slots_[tail_] = batch;
    tail_ = (tail_ + 1) % slots_.size();
    ++size_;
    lock.unlock();
    batch_available_.notify_one();
    return true;
  }

  bool Pop(Batch& batch) {
    std::unique_lock<std::mutex> lock(mutex_);
    batch_available_.wait(lock, [this] {
      return size_ != 0 || producers_finished_;
    });
    if (size_ == 0) {
      return false;
    }
    batch = slots_[head_];
    head_ = (head_ + 1) % slots_.size();
    --size_;
    lock.unlock();
    space_available_.notify_one();
    return true;
  }

  void ProducerFinished() {
    std::unique_lock<std::mutex> lock(mutex_);
    --producers_left_;
    if (producers_left_ == 0) {
      producers_finished_ = true;
      lock.unlock();
      batch_available_.notify_all();
    }
  }

 private:
  std::array<Batch, kQueueCapacity> slots_{};
  std::size_t head_{0};
  std::size_t tail_{0};
  std::size_t size_{0};
  std::size_t producers_left_;
  bool producers_finished_{false};
  std::mutex mutex_;
  std::condition_variable batch_available_;
  std::condition_variable space_available_;
};

void RunCrossThreadWorkers(
    const Backend& backend,
    std::size_t requested_threads,
    std::chrono::milliseconds duration,
    bool collect_latency,
    Measurement& measurement) {
  const std::size_t producers =
      requested_threads == 1 ? 1 : (requested_threads + 1) / 2;
  const std::size_t consumers =
      requested_threads == 1 ? 1 : requested_threads / 2;
  std::vector<WorkerResult> consumer_results(consumers);
  if (collect_latency) {
    for (WorkerResult& result : consumer_results) {
      result.latency_samples.reserve(kMaxSamplesPerThread);
    }
  }

  BatchQueue queue(producers);
  StartGate gate(producers + consumers);
  std::vector<std::thread> threads;
  threads.reserve(producers + consumers);
  for (std::size_t producer = 0; producer < producers; ++producer) {
    threads.emplace_back([&, producer] {
      const TimePoint start = gate.WaitForStart();
      const TimePoint deadline = start + duration;
      std::uint64_t random_state =
          0x243f6a8885a308d3ULL ^ producer;
      while (Clock::now() < deadline) {
        Batch batch;
        batch.size = batch.items.size();
        FillBatch(
            backend, false, random_state, batch.items.data(), batch.size);
        if (!queue.TryPush(std::move(batch), deadline)) {
          ReleaseBatch(backend, batch.items.data(), batch.size);
          break;
        }
      }
      queue.ProducerFinished();
    });
  }
  for (std::size_t consumer = 0; consumer < consumers; ++consumer) {
    threads.emplace_back([&, consumer] {
      gate.WaitForStart();
      Batch batch;
      std::uint64_t batch_index = 0;
      while (true) {
        const bool received = queue.Pop(batch);
        if (!received) {
          break;
        }
        const bool timed = collect_latency &&
                           (batch_index % kLatencyStride == 0) &&
                           (consumer_results[consumer].latency_samples.size() <
                            kMaxSamplesPerThread);
        const TimePoint start = timed ? Clock::now() : TimePoint{};
        ReleaseBatch(backend, batch.items.data(), batch.size);
        consumer_results[consumer].completed_ops += batch.size;
        if (timed) {
          consumer_results[consumer].latency_samples.push_back(
              std::chrono::duration_cast<std::chrono::nanoseconds>(
                  Clock::now() - start)
                  .count());
        }
        ++batch_index;
      }
    });
  }
  const TimePoint start = gate.Start();
  for (std::thread& thread : threads) {
    thread.join();
  }
  const TimePoint end = Clock::now();

  for (WorkerResult& result : consumer_results) {
    measurement.completed_ops += result.completed_ops;
    if (collect_latency) {
      measurement.latency_samples.insert(
          measurement.latency_samples.end(),
          result.latency_samples.begin(),
          result.latency_samples.end());
    }
  }
  measurement.elapsed_seconds =
      std::chrono::duration<double>(end - start).count();
}

std::int64_t Percentile(
    std::vector<std::int64_t>& samples,
    std::size_t percentile) {
  if (samples.empty()) {
    return 0;
  }
  const std::size_t rank =
      (samples.size() * percentile + 99) / 100;
  std::size_t index = rank == 0 ? 0 : rank - 1;
  index = std::min(index, samples.size() - 1);
  std::nth_element(
      samples.begin(), samples.begin() + index, samples.end());
  return samples[index];
}

struct BenchRow {
  const char* scenario;
  std::size_t requested_threads;
  const char* backend;
  Measurement measurement;
};

void PrintUsage(const char* program) {
  std::printf(
      "Usage: %s [--threads 1,2,4,8] [--duration-ms N] "
      "[--warmup-ms N]\n",
      program);
}

std::size_t ParseNumber(
    const std::string& value,
    const char* option,
    std::size_t min_value,
    std::size_t max_value) {
  std::size_t position = 0;
  unsigned long parsed = 0;
  try {
    parsed = std::stoul(value, &position);
  } catch (const std::exception&) {
    std::fprintf(stderr, "invalid value for %s: %s\n", option,
                 value.c_str());
    std::exit(2);
  }
  if (position != value.size() || parsed < min_value ||
      parsed > max_value) {
    std::fprintf(stderr, "invalid value for %s: %s\n", option,
                 value.c_str());
    std::exit(2);
  }
  return parsed;
}

std::vector<std::size_t> ParseThreads(const std::string& value) {
  std::vector<std::size_t> threads;
  std::size_t begin = 0;
  while (begin <= value.size()) {
    const std::size_t comma = value.find(',', begin);
    const std::string token =
        value.substr(begin, comma == std::string::npos
                                ? comma
                                : comma - begin);
    threads.push_back(ParseNumber(token, "--threads", 1, 256));
    if (comma == std::string::npos) {
      break;
    }
    begin = comma + 1;
  }
  return threads;
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<std::size_t> thread_counts{1, 2, 4, 8};
  std::chrono::milliseconds duration{150};
  std::chrono::milliseconds warmup{20};
  for (int index = 1; index < argc; ++index) {
    const std::string argument = argv[index];
    if (argument == "--help") {
      PrintUsage(argv[0]);
      return 0;
    }
    if (index + 1 == argc) {
      std::fprintf(stderr, "missing value for %s\n", argument.c_str());
      PrintUsage(argv[0]);
      return 2;
    }
    const std::string value = argv[++index];
    if (argument == "--threads") {
      thread_counts = ParseThreads(value);
    } else if (argument == "--duration-ms") {
      duration = std::chrono::milliseconds(
          ParseNumber(value, "--duration-ms", 1, 600000));
    } else if (argument == "--warmup-ms") {
      warmup = std::chrono::milliseconds(
          ParseNumber(value, "--warmup-ms", 0, 600000));
    } else {
      std::fprintf(stderr, "unknown option: %s\n", argument.c_str());
      PrintUsage(argv[0]);
      return 2;
    }
  }

  const std::vector<Backend> backends{
      {"tcmalloc_lite", AllocateTcMalloc, DeallocateTcMalloc},
      {"glibc_malloc", AllocateGlibc, DeallocateGlibc},
      {"pmr_new_delete", AllocatePmr, DeallocatePmr},
  };
  std::vector<BenchRow> rows;
  rows.reserve(thread_counts.size() * backends.size() * 3);
  for (std::size_t threads : thread_counts) {
    for (const Backend& backend : backends) {
      for (bool mixed : {false, true}) {
        Measurement warmup_result;
        RunLocalWorkers(
            backend, mixed, threads, warmup, false, warmup_result);
        Measurement result;
        RunLocalWorkers(
            backend, mixed, threads, duration, true, result);
        rows.push_back({mixed ? "mixed_sizes" : "fixed_64b", threads,
                        backend.name, std::move(result)});
      }
      Measurement warmup_result;
      RunCrossThreadWorkers(
          backend, threads, warmup, false, warmup_result);
      Measurement result;
      RunCrossThreadWorkers(
          backend, threads, duration, true, result);
      rows.push_back(
          {"cross_thread_free", threads, backend.name, std::move(result)});
    }
  }

  std::printf(
      "# One op is one allocated object followed by its matching free.\n"
      "# Throughput excludes warmup; P50/P99 are per-batch nanoseconds "
      "sampled every %llu batches.\n"
      "# Local batches contain %zu alloc/free pairs; cross-thread batches "
      "measure a consumer freeing 64 objects.\n"
      "# Requested 1 cross-thread worker runs 1 producer + 1 consumer.\n\n",
      static_cast<unsigned long long>(kLatencyStride), kLocalBatchSize);
  std::printf(
      "| Scenario | Threads | Backend | Throughput (M ops/sec) "
      "| P50 (ns/batch) | P99 (ns/batch) |\n");
  std::printf(
      "| :--- | ---: | :--- | ---: | ---: | ---: |\n");
  for (BenchRow& row : rows) {
    const double million_ops_per_second =
        static_cast<double>(row.measurement.completed_ops) /
        row.measurement.elapsed_seconds / 1'000'000.0;
    const std::int64_t p50 =
        Percentile(row.measurement.latency_samples, 50);
    const std::int64_t p99 =
        Percentile(row.measurement.latency_samples, 99);
    if (row.scenario[0] == 'c' && row.requested_threads == 1) {
      const std::string thread_label = "1 (1P+1C)";
      std::printf(
          "| %-20s | %9s | %-14s | %8.3f | %10lld | %10lld |\n",
          row.scenario, thread_label.c_str(), row.backend,
          million_ops_per_second, static_cast<long long>(p50),
          static_cast<long long>(p99));
    } else {
      std::printf(
          "| %-20s | %9zu | %-14s | %8.3f | %10lld | %10lld |\n",
          row.scenario, row.requested_threads, row.backend,
          million_ops_per_second, static_cast<long long>(p50),
          static_cast<long long>(p99));
    }
  }
}
