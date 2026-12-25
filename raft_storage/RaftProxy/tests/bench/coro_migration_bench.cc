#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <future>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/resource.h>
#include <thread>
#include <utility>
#include <vector>

#include "raftkv/net/event_loop.h"
#include "raftkv/rpc/rpc_client.h"
#include "raftkv/rpc/rpc_server.h"
#include "raftproxy/common/status_or.h"
#include "raftproxy/coro/executor.h"
#include "raftproxy/coro/task.h"
#include "raftproxy/coro/when_all.h"
#include "raftproxy/storage_client/rpc_awaiter.h"
#include "rpc_kv.pb.h"

namespace raftproxy {
namespace {

using SteadyClock = std::chrono::steady_clock;

#if RAFTPROXY_USE_TE_CORO
constexpr const char* kBackendName = "te::coro";
#else
constexpr const char* kBackendName = "legacy_coro";
#endif

constexpr uint32_t kEchoMethod = 901;

struct MemSnapshot {
  int64_t vm_rss_kib = 0;
  int64_t vm_hwm_kib = 0;
  int64_t ru_maxrss_kib = 0;
  int64_t threads = 0;
};

int64_t ParseProcStatusValue(const std::string& line) {
  std::istringstream iss(line);
  std::string key;
  int64_t value = 0;
  iss >> key >> value;
  return value;
}

MemSnapshot ReadMemSnapshot() {
  MemSnapshot snap;
  std::ifstream status("/proc/self/status");
  std::string line;
  while (std::getline(status, line)) {
    if (line.rfind("VmRSS:", 0) == 0) {
      snap.vm_rss_kib = ParseProcStatusValue(line);
    } else if (line.rfind("VmHWM:", 0) == 0) {
      snap.vm_hwm_kib = ParseProcStatusValue(line);
    } else if (line.rfind("Threads:", 0) == 0) {
      snap.threads = ParseProcStatusValue(line);
    }
  }
  struct rusage ru {};
  if (getrusage(RUSAGE_SELF, &ru) == 0) {
    snap.ru_maxrss_kib = static_cast<int64_t>(ru.ru_maxrss);
  }
  return snap;
}

struct LatencyStats {
  double mean = 0.0;
  double p50 = 0.0;
  double p99 = 0.0;
  double p999 = 0.0;
  double min = 0.0;
  double max = 0.0;
};

double PercentileSorted(const std::vector<double>& sorted, double pct) {
  if (sorted.empty()) {
    return 0.0;
  }
  const double pos = (pct / 100.0) * static_cast<double>(sorted.size() - 1);
  const auto idx = static_cast<std::size_t>(pos);
  const auto next = std::min(idx + 1, sorted.size() - 1);
  const double frac = pos - static_cast<double>(idx);
  return sorted[idx] + frac * (sorted[next] - sorted[idx]);
}

LatencyStats ComputeStats(std::vector<double>& samples) {
  LatencyStats stats;
  if (samples.empty()) {
    return stats;
  }
  std::sort(samples.begin(), samples.end());
  const double sum = std::accumulate(samples.begin(), samples.end(), 0.0);
  stats.mean = sum / static_cast<double>(samples.size());
  stats.min = samples.front();
  stats.max = samples.back();
  stats.p50 = PercentileSorted(samples, 50.0);
  stats.p99 = PercentileSorted(samples, 99.0);
  stats.p999 = PercentileSorted(samples, 99.9);
  return stats;
}

struct BenchConfig {
  std::string mode = "all";
  std::size_t nested_depth = 16;
  std::size_t nested_iters = 50000;
  std::size_t nested_warmup = 2000;
  std::size_t fan_out = 16;
  std::size_t when_all_iters = 20000;
  std::size_t when_all_warmup = 1000;
  std::size_t event_iters = 20000;
  std::size_t event_warmup = 2000;
  std::size_t rpc_concurrency = 16;
  std::size_t rpc_reqs = 50000;
  std::size_t rpc_warmup = 4000;
  std::size_t rpc_value_bytes = 64;
};

volatile int64_t g_sink = 0;

void Require(bool cond, const char* msg) {
  if (!cond) {
    std::cerr << "BENCH ERROR: " << msg << "\n";
    std::exit(1);
  }
}

// ---------------------------------------------------------------------------
// Scenario 1a: Nested co_await chain throughput & latency
// ---------------------------------------------------------------------------

Task<int64_t> NestedChain(std::size_t depth) {
  if (depth == 0) {
    co_return 0;
  }
  const int64_t sub = co_await NestedChain(depth - 1);
  co_return sub + 1;
}

void RunNestedBench(std::size_t depth,
                    std::size_t iters,
                    std::size_t warmup) {
  const MemSnapshot mem_before = ReadMemSnapshot();
  for (std::size_t i = 0; i < warmup; ++i) {
    auto driver = DriveTask(NestedChain(depth));
    driver.Resume();
    const int64_t res = std::move(driver).Result();
    Require(res == static_cast<int64_t>(depth), "nested warmup mismatch");
  }

  std::vector<double> samples_ns;
  samples_ns.reserve(iters);

  int64_t checksum = 0;
  const auto wall_start = SteadyClock::now();
  for (std::size_t i = 0; i < iters; ++i) {
    const auto t0 = SteadyClock::now();
    auto driver = DriveTask(NestedChain(depth));
    driver.Resume();
    const int64_t res = std::move(driver).Result();
    const auto t1 = SteadyClock::now();
    checksum += res;
    samples_ns.push_back(
        std::chrono::duration<double, std::nano>(t1 - t0).count());
  }
  const auto wall_end = SteadyClock::now();
  g_sink = checksum;
  const MemSnapshot mem_after = ReadMemSnapshot();

  Require(checksum == static_cast<int64_t>(iters * depth),
          "nested checksum mismatch");

  const double elapsed_s =
      std::chrono::duration<double>(wall_end - wall_start).count();
  const double chains_per_s = static_cast<double>(iters) / elapsed_s;
  const double awaits_per_s = chains_per_s * static_cast<double>(depth);
  const LatencyStats st = ComputeStats(samples_ns);

  std::cout << std::fixed << std::setprecision(2)
            << "RESULT backend=" << kBackendName
            << " scenario=nested_d" << depth
            << " iters=" << iters
            << " elapsed_ms=" << (elapsed_s * 1000.0)
            << " ops_per_s=" << chains_per_s
            << " sub_ops_per_s=" << awaits_per_s
            << " unit=ns"
            << " mean=" << st.mean
            << " p50=" << st.p50
            << " p99=" << st.p99
            << " p999=" << st.p999
            << " min=" << st.min
            << " max=" << st.max
            << " rss_kib=" << mem_after.vm_rss_kib
            << " rss_delta_kib=" << (mem_after.vm_rss_kib - mem_before.vm_rss_kib)
            << " hwm_kib=" << mem_after.vm_hwm_kib
            << " maxrss_kib=" << mem_after.ru_maxrss_kib
            << " threads=" << mem_after.threads
            << "\n";
}

// ---------------------------------------------------------------------------
// Scenario 1b: WhenAll fan-out / fan-in throughput & latency
// ---------------------------------------------------------------------------

Task<int64_t> LeafTask(int64_t value) {
  co_return value + 1;
}

void RunWhenAllBench(std::size_t fan_out,
                     std::size_t iters,
                     std::size_t warmup) {
  const int64_t expected_sum =
      static_cast<int64_t>(fan_out) * static_cast<int64_t>(fan_out + 1) / 2;

  const MemSnapshot mem_before = ReadMemSnapshot();
  for (std::size_t i = 0; i < warmup; ++i) {
    std::vector<Task<int64_t>> tasks;
    tasks.reserve(fan_out);
    for (std::size_t j = 0; j < fan_out; ++j) {
      tasks.push_back(LeafTask(static_cast<int64_t>(j)));
    }
    auto driver = DriveTask(WhenAll(std::move(tasks)));
    driver.Resume();
    auto values = std::move(driver).Result();
    Require(values.size() == fan_out, "when_all warmup size mismatch");
  }

  std::vector<double> samples_ns;
  samples_ns.reserve(iters);

  int64_t checksum = 0;
  const auto wall_start = SteadyClock::now();
  for (std::size_t i = 0; i < iters; ++i) {
    const auto t0 = SteadyClock::now();
    std::vector<Task<int64_t>> tasks;
    tasks.reserve(fan_out);
    for (std::size_t j = 0; j < fan_out; ++j) {
      tasks.push_back(LeafTask(static_cast<int64_t>(j)));
    }
    auto driver = DriveTask(WhenAll(std::move(tasks)));
    driver.Resume();
    auto values = std::move(driver).Result();
    const auto t1 = SteadyClock::now();

    int64_t batch_sum = 0;
    for (int64_t v : values) {
      batch_sum += v;
    }
    Require(batch_sum == expected_sum, "when_all sum mismatch");
    checksum += batch_sum;
    samples_ns.push_back(
        std::chrono::duration<double, std::nano>(t1 - t0).count());
  }
  const auto wall_end = SteadyClock::now();
  g_sink = checksum;
  const MemSnapshot mem_after = ReadMemSnapshot();

  const double elapsed_s =
      std::chrono::duration<double>(wall_end - wall_start).count();
  const double batches_per_s = static_cast<double>(iters) / elapsed_s;
  const double leaf_tasks_per_s = batches_per_s * static_cast<double>(fan_out);
  const LatencyStats st = ComputeStats(samples_ns);

  std::cout << std::fixed << std::setprecision(2)
            << "RESULT backend=" << kBackendName
            << " scenario=when_all_f" << fan_out
            << " iters=" << iters
            << " elapsed_ms=" << (elapsed_s * 1000.0)
            << " ops_per_s=" << batches_per_s
            << " sub_ops_per_s=" << leaf_tasks_per_s
            << " unit=ns"
            << " mean=" << st.mean
            << " p50=" << st.p50
            << " p99=" << st.p99
            << " p999=" << st.p999
            << " min=" << st.min
            << " max=" << st.max
            << " rss_kib=" << mem_after.vm_rss_kib
            << " rss_delta_kib=" << (mem_after.vm_rss_kib - mem_before.vm_rss_kib)
            << " hwm_kib=" << mem_after.vm_hwm_kib
            << " maxrss_kib=" << mem_after.ru_maxrss_kib
            << " threads=" << mem_after.threads
            << "\n";
}

// ---------------------------------------------------------------------------
// Scenario 2: AsyncEvent cross-thread wake-up round-trip on EventLoop
// ---------------------------------------------------------------------------

class LoopThread {
 public:
  LoopThread() {
    std::promise<raftkv::EventLoop*> ready;
    std::future<raftkv::EventLoop*> ready_future = ready.get_future();
    thread_ = std::thread([this, &ready] {
      raftkv::EventLoop loop;
      loop_ = &loop;
      thread_id_ = std::this_thread::get_id();
      ready.set_value(&loop);
      loop.Loop();
      finished_.store(true, std::memory_order_release);
    });
    ready_future.wait();
  }

  ~LoopThread() {
    if (thread_.joinable()) {
      if (!finished_.load(std::memory_order_acquire) && loop_ != nullptr) {
        loop_->Quit();
      }
      thread_.join();
    }
  }

  raftkv::EventLoop* Get() const { return loop_; }
  std::thread::id ThreadId() const { return thread_id_; }
  void Join() { thread_.join(); }

 private:
  raftkv::EventLoop* loop_ = nullptr;
  std::thread::id thread_id_{};
  std::thread thread_;
  std::atomic<bool> finished_{false};
};

Task<void> EventWaiterLoop(raftkv::EventLoop* loop,
                           AsyncEvent& event,
                           std::size_t total_iters,
                           std::atomic<std::size_t>& ready_seq,
                           std::atomic<std::size_t>& done_seq,
                           std::atomic<bool>& wrong_thread) {
  for (std::size_t i = 1; i <= total_iters; ++i) {
    event.Reset();
    // Publish ready_seq from a queued functor so the coroutine is guaranteed
    // to be suspended inside co_await event.Wait() before Notify() runs.
    loop->QueueInLoop([&ready_seq, i] {
      ready_seq.store(i, std::memory_order_release);
    });
    co_await event.Wait();
    if (!loop->IsInLoopThread()) {
      wrong_thread.store(true, std::memory_order_relaxed);
    }
    done_seq.store(i, std::memory_order_release);
  }
  loop->Quit();
}

void RunAsyncEventBench(std::size_t iters, std::size_t warmup) {
  const std::size_t total_iters = warmup + iters;
  const MemSnapshot mem_before = ReadMemSnapshot();

  LoopThread loop_thread;
  AsyncEvent event(loop_thread.Get());
  std::atomic<std::size_t> ready_seq{0};
  std::atomic<std::size_t> done_seq{0};
  std::atomic<bool> wrong_thread{false};

  auto waiter = DriveTask(EventWaiterLoop(
      loop_thread.Get(), event, total_iters, ready_seq, done_seq, wrong_thread));
  loop_thread.Get()->QueueInLoop([&] { waiter.Resume(); });

  std::vector<double> samples_ns;
  samples_ns.reserve(iters);

  SteadyClock::time_point wall_start{};
  for (std::size_t i = 1; i <= total_iters; ++i) {
    while (ready_seq.load(std::memory_order_acquire) < i) {
      std::this_thread::yield();
    }
    if (i == warmup + 1) {
      wall_start = SteadyClock::now();
    }
    const auto t0 = SteadyClock::now();
    event.Notify();
    while (done_seq.load(std::memory_order_acquire) < i) {
      // Spin lightly for low measurement jitter on wake-up RTT.
    }
    const auto t1 = SteadyClock::now();
    if (i > warmup) {
      samples_ns.push_back(
          std::chrono::duration<double, std::nano>(t1 - t0).count());
    }
  }
  const auto wall_end = SteadyClock::now();
  const MemSnapshot mem_after = ReadMemSnapshot();
  loop_thread.Join();

  Require(waiter.Done(), "async_event waiter not done");
  std::move(waiter).Result();
  Require(!wrong_thread.load(std::memory_order_acquire),
          "async_event resumed on wrong thread");

  const double elapsed_s =
      std::chrono::duration<double>(wall_end - wall_start).count();
  const double ops_per_s = static_cast<double>(iters) / elapsed_s;
  const LatencyStats st = ComputeStats(samples_ns);

  std::cout << std::fixed << std::setprecision(2)
            << "RESULT backend=" << kBackendName
            << " scenario=async_event_xthread"
            << " iters=" << iters
            << " elapsed_ms=" << (elapsed_s * 1000.0)
            << " ops_per_s=" << ops_per_s
            << " sub_ops_per_s=" << ops_per_s
            << " unit=ns"
            << " mean=" << st.mean
            << " p50=" << st.p50
            << " p99=" << st.p99
            << " p999=" << st.p999
            << " min=" << st.min
            << " max=" << st.max
            << " rss_kib=" << mem_after.vm_rss_kib
            << " rss_delta_kib=" << (mem_after.vm_rss_kib - mem_before.vm_rss_kib)
            << " hwm_kib=" << mem_after.vm_hwm_kib
            << " maxrss_kib=" << mem_after.ru_maxrss_kib
            << " threads=" << mem_after.threads
            << "\n";
}

// ---------------------------------------------------------------------------
// Scenario 3: Loopback RpcServer + RpcClient concurrent CoCall round-trip
// ---------------------------------------------------------------------------

void RunWhenConnected(raftkv::EventLoop* loop,
                      raftkv::RpcClient* client,
                      std::function<void()> action) {
  auto timer = std::make_shared<raftkv::TimerId>(0);
  *timer = loop->RunEvery(
      1, [loop, client, timer, action = std::move(action)]() mutable {
        if (!client->Connected()) {
          return;
        }
        loop->CancelTimer(*timer);
        action();
      });
}

struct RpcBenchState {
  std::size_t warmup = 0;
  std::size_t total = 0;
  std::size_t next_idx = 0;
  std::size_t active_workers = 0;
  std::size_t error_count = 0;
  std::string expected_value;
  std::vector<std::string> keys;
  std::vector<double> samples_us;
  bool measuring = false;
  SteadyClock::time_point wall_start{};
  SteadyClock::time_point wall_end{};
};

Task<void> RpcWorker(raftkv::EventLoop* loop,
                     raftkv::RpcClient* client,
                     RpcBenchState* state) {
  raftkv::proto::KvGetRequest req;
  req.set_linearizable(true);
  while (true) {
    const std::size_t idx = state->next_idx++;
    if (idx >= state->total) {
      break;
    }
    if (!state->measuring && idx >= state->warmup) {
      state->measuring = true;
      state->wall_start = SteadyClock::now();
    }
    req.set_key(state->keys[idx % state->keys.size()]);
    const auto t0 = SteadyClock::now();
    StatusOr<raftkv::proto::KvGetResponse> resp =
        co_await CoCall<raftkv::proto::KvGetResponse>(
            client, kEchoMethod, req, 5000);
    const auto t1 = SteadyClock::now();

    if (!resp.ok() ||
        resp.value().status() != raftkv::proto::STATUS_CODE_OK ||
        resp.value().value() != state->expected_value) {
      ++state->error_count;
    }
    if (idx >= state->warmup) {
      const std::size_t sample_idx = idx - state->warmup;
      state->samples_us[sample_idx] =
          std::chrono::duration<double, std::micro>(t1 - t0).count();
    }
  }
  --state->active_workers;
  if (state->active_workers == 0) {
    state->wall_end = SteadyClock::now();
    loop->Quit();
  }
}

void RunRpcBench(std::size_t concurrency,
                 std::size_t reqs,
                 std::size_t warmup,
                 std::size_t value_bytes) {
  Require(concurrency >= 1, "rpc concurrency must be >= 1");
  const MemSnapshot mem_before = ReadMemSnapshot();

  RpcBenchState state;
  state.warmup = warmup;
  state.total = warmup + reqs;
  state.active_workers = concurrency;
  state.expected_value.assign(value_bytes, 'V');
  state.samples_us.resize(reqs, 0.0);
  state.keys.reserve(1024);
  for (std::size_t i = 0; i < 1024; ++i) {
    state.keys.push_back("kv-bench-key-" + std::to_string(i));
  }

  raftkv::EventLoop loop;
  raftkv::RpcServer server(&loop, "coro-bench-server", 0);
  const std::string reply_value = state.expected_value;
  Require(server
              .RegisterMethod(
                  kEchoMethod,
                  [&reply_value](const raftkv::RpcFrame& frame,
                                 raftkv::RpcReplyCallback done) {
                    raftkv::proto::KvGetRequest request;
                    if (!request.ParseFromString(frame.payload)) {
                      done(raftkv::Status::InvalidArgument("bad request"),
                           nullptr);
                      return;
                    }
                    raftkv::proto::KvGetResponse response;
                    response.set_status(raftkv::proto::STATUS_CODE_OK);
                    response.set_value(reply_value);
                    done(raftkv::Status::OK(), &response);
                  })
              .ok(),
          "failed to register echo method");
  Require(server.Start().ok(), "failed to start rpc server");

  raftkv::RpcClient client(
      &loop, "coro-bench-client", "127.0.0.1", server.Port());

  std::vector<decltype(DriveTask(std::declval<Task<void>>()))> workers;
  workers.reserve(concurrency);
  for (std::size_t i = 0; i < concurrency; ++i) {
    workers.push_back(DriveTask(RpcWorker(&loop, &client, &state)));
  }

  bool timed_out = false;
  RunWhenConnected(&loop, &client, [&] {
    for (auto& w : workers) {
      w.Resume();
    }
  });
  loop.RunAfter(60000, [&] {
    timed_out = true;
    loop.Quit();
  });

  client.Connect();
  loop.Loop();

  const MemSnapshot mem_after = ReadMemSnapshot();
  client.Disconnect();
  server.Stop();

  Require(!timed_out, "rpc benchmark timed out");
  Require(state.error_count == 0, "rpc benchmark had errors");
  for (auto& w : workers) {
    Require(w.Done(), "rpc worker not done");
    std::move(w).Result();
  }

  const double elapsed_s =
      std::chrono::duration<double>(state.wall_end - state.wall_start).count();
  const double qps = static_cast<double>(reqs) / elapsed_s;
  const LatencyStats st = ComputeStats(state.samples_us);

  std::cout << std::fixed << std::setprecision(2)
            << "RESULT backend=" << kBackendName
            << " scenario=rpc_c" << concurrency
            << " iters=" << reqs
            << " elapsed_ms=" << (elapsed_s * 1000.0)
            << " ops_per_s=" << qps
            << " sub_ops_per_s=" << qps
            << " unit=us"
            << " mean=" << st.mean
            << " p50=" << st.p50
            << " p99=" << st.p99
            << " p999=" << st.p999
            << " min=" << st.min
            << " max=" << st.max
            << " rss_kib=" << mem_after.vm_rss_kib
            << " rss_delta_kib=" << (mem_after.vm_rss_kib - mem_before.vm_rss_kib)
            << " hwm_kib=" << mem_after.vm_hwm_kib
            << " maxrss_kib=" << mem_after.ru_maxrss_kib
            << " threads=" << mem_after.threads
            << "\n";
}

std::size_t ParseSize(const char* value, const char* flag) {
  char* end = nullptr;
  const unsigned long long parsed = std::strtoull(value, &end, 10);
  if (end == value || *end != '\0') {
    std::cerr << "Invalid integer for " << flag << ": " << value << "\n";
    std::exit(2);
  }
  return static_cast<std::size_t>(parsed);
}

BenchConfig ParseArgs(int argc, char** argv) {
  BenchConfig cfg;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    auto next = [&]() -> const char* {
      if (i + 1 >= argc) {
        std::cerr << "Missing value for " << arg << "\n";
        std::exit(2);
      }
      return argv[++i];
    };
    if (arg == "--mode") {
      cfg.mode = next();
    } else if (arg == "--nested-depth") {
      cfg.nested_depth = ParseSize(next(), "--nested-depth");
    } else if (arg == "--nested-iters") {
      cfg.nested_iters = ParseSize(next(), "--nested-iters");
    } else if (arg == "--nested-warmup") {
      cfg.nested_warmup = ParseSize(next(), "--nested-warmup");
    } else if (arg == "--fan-out") {
      cfg.fan_out = ParseSize(next(), "--fan-out");
    } else if (arg == "--when-all-iters") {
      cfg.when_all_iters = ParseSize(next(), "--when-all-iters");
    } else if (arg == "--when-all-warmup") {
      cfg.when_all_warmup = ParseSize(next(), "--when-all-warmup");
    } else if (arg == "--event-iters") {
      cfg.event_iters = ParseSize(next(), "--event-iters");
    } else if (arg == "--event-warmup") {
      cfg.event_warmup = ParseSize(next(), "--event-warmup");
    } else if (arg == "--rpc-concurrency") {
      cfg.rpc_concurrency = ParseSize(next(), "--rpc-concurrency");
    } else if (arg == "--rpc-reqs") {
      cfg.rpc_reqs = ParseSize(next(), "--rpc-reqs");
    } else if (arg == "--rpc-warmup") {
      cfg.rpc_warmup = ParseSize(next(), "--rpc-warmup");
    } else if (arg == "--rpc-value-bytes") {
      cfg.rpc_value_bytes = ParseSize(next(), "--rpc-value-bytes");
    } else {
      std::cerr << "Unknown argument: " << arg << "\n";
      std::exit(2);
    }
  }
  return cfg;
}

}  // namespace
}  // namespace raftproxy

int main(int argc, char** argv) {
  const raftproxy::BenchConfig cfg = raftproxy::ParseArgs(argc, argv);

  if (cfg.mode == "nested") {
    raftproxy::RunNestedBench(
        cfg.nested_depth, cfg.nested_iters, cfg.nested_warmup);
  } else if (cfg.mode == "when_all") {
    raftproxy::RunWhenAllBench(
        cfg.fan_out, cfg.when_all_iters, cfg.when_all_warmup);
  } else if (cfg.mode == "async_event") {
    raftproxy::RunAsyncEventBench(cfg.event_iters, cfg.event_warmup);
  } else if (cfg.mode == "rpc") {
    raftproxy::RunRpcBench(cfg.rpc_concurrency,
                           cfg.rpc_reqs,
                           cfg.rpc_warmup,
                           cfg.rpc_value_bytes);
  } else if (cfg.mode == "all") {
    raftproxy::RunNestedBench(16, 50000, 2000);
    raftproxy::RunNestedBench(64, 20000, 1000);
    raftproxy::RunWhenAllBench(16, 20000, 1000);
    raftproxy::RunWhenAllBench(64, 5000, 500);
    raftproxy::RunAsyncEventBench(20000, 2000);
    raftproxy::RunRpcBench(1, 20000, 2000, cfg.rpc_value_bytes);
    raftproxy::RunRpcBench(16, 50000, 4000, cfg.rpc_value_bytes);
    raftproxy::RunRpcBench(64, 50000, 6000, cfg.rpc_value_bytes);
  } else {
    std::cerr << "Unknown mode: " << cfg.mode << "\n";
    return 2;
  }
  return 0;
}
