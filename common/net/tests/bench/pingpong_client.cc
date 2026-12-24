#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "te/net/base/countdown_latch.h"
#include "te/net/base/logging.h"
#include "te/net/buffer.h"
#include "te/net/event_loop.h"
#include "te/net/event_loop_thread_pool.h"
#include "te/net/inet_address.h"
#include "te/net/tcp_client.h"
#include "te/net/tcp_connection.h"
#include "te/net/timer_id.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <vector>

namespace {

using SteadyClock = std::chrono::steady_clock;

struct ClientConfig {
  std::string host = "127.0.0.1";
  uint16_t port = 9876;
  int threads = 1;
  int sessions = 1;
  size_t block_size = 4096;
  int timeout_sec = 5;
  bool latency = true;
  size_t max_samples = 100000;
};

struct SessionStats {
  uint64_t bytes_read = 0;
  uint64_t messages_read = 0;
  uint64_t rtt_count = 0;
  int64_t rtt_sum_ns = 0;
  int64_t rtt_min_ns = std::numeric_limits<int64_t>::max();
  int64_t rtt_max_ns = 0;
  std::vector<int64_t> rtt_samples_ns;
};

void PrintUsage(const char* argv0) {
  std::cout
      << "Usage: " << argv0 << " [options]\n"
      << "Options:\n"
      << "  --host <ip>          Server IP address (default: 127.0.0.1)\n"
      << "  --port <port>        Server port, 1-65535 (default: 9876)\n"
      << "  --threads <n>        Client IO threads, 1-256 (default: 1)\n"
      << "  --sessions <n>       Concurrent TCP sessions, 1-100000 (default: 1)\n"
      << "  --block_size <bytes> Message payload bytes, 1-16777216 (default: 4096)\n"
      << "  --timeout_sec <sec>  Benchmark duration in seconds, 1-3600 (default: 5)\n"
      << "  --latency            Enable RTT latency sampling (default: on)\n"
      << "  --no-latency         Disable RTT latency sampling\n"
      << "  --max-samples <n>    Total bounded RTT reservoir cap (default: 100000)\n"
      << "  -h, --help           Show this help message\n";
}

bool ParseIntRange(std::string_view text, int64_t min_val, int64_t max_val,
                   int64_t* out) {
  if (text.empty()) {
    return false;
  }
  int64_t value = 0;
  const char* const begin = text.data();
  const char* const end = begin + text.size();
  const auto res = std::from_chars(begin, end, value);
  if (res.ec != std::errc{} || res.ptr != end) {
    return false;
  }
  if (value < min_val || value > max_val) {
    return false;
  }
  *out = value;
  return true;
}

bool ParseFlagValue(int argc, char* argv[], int* index, std::string_view flag,
                    std::string_view* value_out, bool* matched) {
  *matched = false;
  const std::string_view arg(argv[*index]);
  if (arg == flag) {
    *matched = true;
    if (*index + 1 >= argc) {
      std::cerr << "Error: missing value for " << flag << '\n';
      return false;
    }
    ++(*index);
    *value_out = argv[*index];
    return true;
  }
  if (arg.size() > flag.size() && arg.substr(0, flag.size()) == flag &&
      arg[flag.size()] == '=') {
    *matched = true;
    *value_out = arg.substr(flag.size() + 1);
    return true;
  }
  return true;
}

bool ParseArgs(int argc, char* argv[], ClientConfig* cfg, bool* show_help) {
  *show_help = false;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "-h" || arg == "--help") {
      *show_help = true;
      return true;
    }
    if (arg == "--latency") {
      cfg->latency = true;
      continue;
    }
    if (arg == "--no-latency") {
      cfg->latency = false;
      continue;
    }

    std::string_view value;
    bool matched = false;

    if (!ParseFlagValue(argc, argv, &i, "--host", &value, &matched)) {
      return false;
    }
    if (matched) {
      if (value.empty()) {
        std::cerr << "Error: --host must not be empty\n";
        return false;
      }
      cfg->host.assign(value);
      continue;
    }

    if (!ParseFlagValue(argc, argv, &i, "--port", &value, &matched)) {
      return false;
    }
    if (matched) {
      int64_t port = 0;
      if (!ParseIntRange(value, 1, 65535, &port)) {
        std::cerr << "Error: invalid --port '" << value
                  << "' (expected 1..65535)\n";
        return false;
      }
      cfg->port = static_cast<uint16_t>(port);
      continue;
    }

    if (!ParseFlagValue(argc, argv, &i, "--threads", &value, &matched)) {
      return false;
    }
    if (matched) {
      int64_t threads = 0;
      if (!ParseIntRange(value, 1, 256, &threads)) {
        std::cerr << "Error: invalid --threads '" << value
                  << "' (expected 1..256)\n";
        return false;
      }
      cfg->threads = static_cast<int>(threads);
      continue;
    }

    if (!ParseFlagValue(argc, argv, &i, "--sessions", &value, &matched)) {
      return false;
    }
    if (matched) {
      int64_t sessions = 0;
      if (!ParseIntRange(value, 1, 100000, &sessions)) {
        std::cerr << "Error: invalid --sessions '" << value
                  << "' (expected 1..100000)\n";
        return false;
      }
      cfg->sessions = static_cast<int>(sessions);
      continue;
    }

    if (!ParseFlagValue(argc, argv, &i, "--block_size", &value, &matched)) {
      return false;
    }
    if (matched) {
      int64_t block_size = 0;
      if (!ParseIntRange(value, 1, 16 * 1024 * 1024, &block_size)) {
        std::cerr << "Error: invalid --block_size '" << value
                  << "' (expected 1..16777216)\n";
        return false;
      }
      cfg->block_size = static_cast<size_t>(block_size);
      continue;
    }

    if (!ParseFlagValue(argc, argv, &i, "--timeout_sec", &value, &matched)) {
      return false;
    }
    if (matched) {
      int64_t timeout_sec = 0;
      if (!ParseIntRange(value, 1, 3600, &timeout_sec)) {
        std::cerr << "Error: invalid --timeout_sec '" << value
                  << "' (expected 1..3600)\n";
        return false;
      }
      cfg->timeout_sec = static_cast<int>(timeout_sec);
      continue;
    }

    if (!ParseFlagValue(argc, argv, &i, "--max-samples", &value, &matched)) {
      return false;
    }
    if (matched) {
      int64_t max_samples = 0;
      if (!ParseIntRange(value, 1, 10000000, &max_samples)) {
        std::cerr << "Error: invalid --max-samples '" << value
                  << "' (expected 1..10000000)\n";
        return false;
      }
      cfg->max_samples = static_cast<size_t>(max_samples);
      continue;
    }

    std::cerr << "Error: unknown option '" << arg << "'\n";
    return false;
  }
  return true;
}

double PercentileUs(const std::vector<int64_t>& sorted_ns, double p) {
  if (sorted_ns.empty()) {
    return 0.0;
  }
  if (p <= 0.0) {
    return static_cast<double>(sorted_ns.front()) / 1000.0;
  }
  const double rank = std::ceil(p * static_cast<double>(sorted_ns.size()));
  size_t idx = 0;
  if (rank >= 1.0) {
    idx = static_cast<size_t>(rank) - 1;
  }
  if (idx >= sorted_ns.size()) {
    idx = sorted_ns.size() - 1;
  }
  return static_cast<double>(sorted_ns[idx]) / 1000.0;
}

class PingPongClientApp;

class Session : public std::enable_shared_from_this<Session> {
 public:
  Session(te::net::EventLoop* loop, const te::net::InetAddress& server_addr,
          const std::string& name, PingPongClientApp* owner,
          const std::vector<char>* message, bool track_latency,
          size_t sample_cap, uint64_t rng_seed)
      : loop_(loop),
        client_(loop, server_addr, name),
        owner_(owner),
        message_(message),
        track_latency_(track_latency),
        sample_cap_(sample_cap),
        rng_(rng_seed) {
    if (track_latency_ && sample_cap_ > 0) {
      stats_.rtt_samples_ns.reserve(sample_cap_);
    }
  }

  void InitAndConnect() {
    std::weak_ptr<Session> weak_self = shared_from_this();
    client_.SetConnectionCallback(
        [weak_self](const te::net::TcpConnectionPtr& conn) {
          if (auto self = weak_self.lock()) {
            self->OnConnection(conn);
          }
        });
    client_.SetMessageCallback([weak_self](const te::net::TcpConnectionPtr& conn,
                                           te::net::Buffer* buf,
                                           te::net::Timestamp) {
      if (auto self = weak_self.lock()) {
        self->OnMessage(conn, buf);
      }
    });
    client_.Connect();
  }

  void StartPing() {
    loop_->RunInLoop([self = shared_from_this()]() {
      auto conn = self->client_.Connection();
      if (!conn || !conn->Connected() || self->started_ping_) {
        return;
      }
      self->started_ping_ = true;
      self->received_in_frame_ = 0;
      if (self->track_latency_) {
        self->send_time_ = SteadyClock::now();
      }
      conn->Send(self->message_->data(), self->message_->size());
    });
  }

  void Stop() {
    loop_->RunInLoop([self = shared_from_this()]() {
      self->client_.Stop();
      self->client_.Disconnect();
    });
  }

  void CollectAndReset(SessionStats* out) {
    loop_->AssertInLoopThread();
    *out = std::move(stats_);
    stats_ = SessionStats{};
    client_.Stop();
    client_.Disconnect();
  }

  te::net::EventLoop* GetLoop() const noexcept { return loop_; }

 private:
  void OnConnection(const te::net::TcpConnectionPtr& conn);
  void OnMessage(const te::net::TcpConnectionPtr& conn, te::net::Buffer* buf);

  void RecordRtt(int64_t rtt_ns) {
    ++stats_.rtt_count;
    stats_.rtt_sum_ns += rtt_ns;
    if (rtt_ns < stats_.rtt_min_ns) {
      stats_.rtt_min_ns = rtt_ns;
    }
    if (rtt_ns > stats_.rtt_max_ns) {
      stats_.rtt_max_ns = rtt_ns;
    }
    if (sample_cap_ == 0) {
      return;
    }
    if (stats_.rtt_samples_ns.size() < sample_cap_) {
      stats_.rtt_samples_ns.push_back(rtt_ns);
    } else {
      // Algorithm R reservoir sampling keeps memory bounded and distribution
      // unbiased over long high-QPS runs.
      std::uniform_int_distribution<uint64_t> dist(0, stats_.rtt_count - 1);
      const uint64_t j = dist(rng_);
      if (j < sample_cap_) {
        stats_.rtt_samples_ns[static_cast<size_t>(j)] = rtt_ns;
      }
    }
  }

  te::net::EventLoop* loop_;
  te::net::TcpClient client_;
  PingPongClientApp* owner_;
  const std::vector<char>* message_;
  bool track_latency_;
  size_t sample_cap_;
  std::mt19937_64 rng_;

  // All fields below are touched only on loop_ during the benchmark run.
  bool started_ping_ = false;
  size_t received_in_frame_ = 0;
  SteadyClock::time_point send_time_{};
  SessionStats stats_;
};

class PingPongClientApp {
 public:
  PingPongClientApp(te::net::EventLoop* base_loop,
                    const te::net::InetAddress& server_addr,
                    const ClientConfig& cfg)
      : base_loop_(base_loop),
        server_addr_(server_addr),
        cfg_(cfg),
        pool_(base_loop, "PingPongCli"),
        message_(cfg.block_size, 'P') {
    for (size_t i = 0; i < message_.size(); ++i) {
      message_[i] = static_cast<char>(' ' + (i % 95));
    }
  }

  bool IsStopping() const noexcept {
    return stopping_.load(std::memory_order_acquire);
  }

  void NotifyConnected() {
    const int n = num_connected_.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (n == cfg_.sessions) {
      base_loop_->QueueInLoop([this]() { OnAllConnected(); });
    }
  }

  void NotifyDisconnected() {
    const int n = num_disconnected_.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (stopping_.load(std::memory_order_acquire) &&
        n >= num_connected_.load(std::memory_order_acquire)) {
      base_loop_->QueueInLoop([this]() { FinishLoop(); });
    }
  }

  int Run() {
    pool_.SetThreadNum(cfg_.threads);
    pool_.Start();

    const size_t per_session_cap =
        cfg_.latency
            ? std::max<size_t>(1, cfg_.max_samples /
                                      static_cast<size_t>(cfg_.sessions))
            : 0;

    sessions_.reserve(static_cast<size_t>(cfg_.sessions));
    for (int i = 0; i < cfg_.sessions; ++i) {
      te::net::EventLoop* io_loop = pool_.GetNextLoop();
      const std::string name = "S" + std::to_string(i);
      const uint64_t seed =
          0x9e3779b97f4a7c15ULL ^ (static_cast<uint64_t>(i + 1) * 0xbf58476d1ce4e5b9ULL);
      auto session = std::make_shared<Session>(
          io_loop, server_addr_, name, this, &message_, cfg_.latency,
          per_session_cap, seed);
      sessions_.push_back(std::move(session));
    }

    for (auto& session : sessions_) {
      session->InitAndConnect();
    }

    // Fail promptly if the server is unreachable or refuses connections.
    connect_timer_ = base_loop_->RunAfter(5.0, [this]() {
      if (all_connected_) {
        return;
      }
      const int connected = num_connected_.load(std::memory_order_acquire);
      if (connected == 0) {
        std::cerr << "Error: failed to connect to " << server_addr_.ToIpPort()
                  << " within 5s\n";
        connect_failed_ = true;
        stopping_.store(true, std::memory_order_release);
        for (auto& session : sessions_) {
          session->Stop();
        }
        FinishLoop();
        return;
      }
      std::cerr << "Warning: only " << connected << '/' << cfg_.sessions
                << " sessions connected within 5s; proceeding with connected "
                   "sessions\n";
      OnAllConnected();
    });

    base_loop_->Loop();

    // Collect per-session stats on each session's owning IO loop thread for a
    // strict happens-before edge before reading them on the main thread.
    std::vector<SessionStats> all_stats(sessions_.size());
    if (!sessions_.empty()) {
      auto latch = std::make_shared<te::net::CountDownLatch>(
          static_cast<int>(sessions_.size()));
      for (size_t i = 0; i < sessions_.size(); ++i) {
        auto& session = sessions_[i];
        SessionStats* dst = &all_stats[i];
        session->GetLoop()->RunInLoop([session, dst, latch]() {
          session->CollectAndReset(dst);
          latch->CountDown();
        });
      }
      latch->Wait();
    }

    // Destroy sessions while worker loops are still alive, then drain pending
    // cleanup functors before EventLoopThreadPool joins the worker threads.
    sessions_.clear();
    pool_.DrainWorkers();

    if (connect_failed_) {
      return 1;
    }

    PrintReport(all_stats);
    return 0;
  }

 private:
  void OnAllConnected() {
    if (all_connected_ || connect_failed_) {
      return;
    }
    all_connected_ = true;
    base_loop_->Cancel(connect_timer_);
    start_time_ = SteadyClock::now();

    for (auto& session : sessions_) {
      session->StartPing();
    }

    timeout_timer_ =
        base_loop_->RunAfter(static_cast<double>(cfg_.timeout_sec), [this]() {
          HandleTimeout();
        });
  }

  void HandleTimeout() {
    if (stopping_.exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    end_time_ = SteadyClock::now();
    for (auto& session : sessions_) {
      session->Stop();
    }
    if (num_disconnected_.load(std::memory_order_acquire) >=
        num_connected_.load(std::memory_order_acquire)) {
      FinishLoop();
      return;
    }
    // Safety fallback in case a peer hangs during shutdown.
    force_quit_timer_ = base_loop_->RunAfter(2.0, [this]() { FinishLoop(); });
  }

  void FinishLoop() {
    if (finished_) {
      return;
    }
    finished_ = true;
    base_loop_->Cancel(connect_timer_);
    base_loop_->Cancel(timeout_timer_);
    base_loop_->Cancel(force_quit_timer_);
    base_loop_->Quit();
  }

  void PrintReport(std::vector<SessionStats>& all_stats) const {
    uint64_t total_bytes = 0;
    uint64_t total_messages = 0;
    uint64_t total_rtt_count = 0;
    double total_rtt_sum_ns = 0.0;
    int64_t global_min_ns = std::numeric_limits<int64_t>::max();
    int64_t global_max_ns = 0;
    size_t total_samples = 0;

    for (const auto& s : all_stats) {
      total_bytes += s.bytes_read;
      total_messages += s.messages_read;
      total_rtt_count += s.rtt_count;
      total_rtt_sum_ns += static_cast<double>(s.rtt_sum_ns);
      if (s.rtt_count > 0) {
        if (s.rtt_min_ns < global_min_ns) {
          global_min_ns = s.rtt_min_ns;
        }
        if (s.rtt_max_ns > global_max_ns) {
          global_max_ns = s.rtt_max_ns;
        }
      }
      total_samples += s.rtt_samples_ns.size();
    }

    const double elapsed_sec =
        std::chrono::duration<double>(end_time_ - start_time_).count();
    const double safe_elapsed = elapsed_sec > 0.0 ? elapsed_sec : 1e-9;
    const double mib_s =
        (static_cast<double>(total_bytes) / (1024.0 * 1024.0)) / safe_elapsed;
    const double mb_s = (static_cast<double>(total_bytes) / 1e6) / safe_elapsed;
    const double qps = static_cast<double>(total_messages) / safe_elapsed;

    std::cout << std::fixed << std::setprecision(2);
    std::cout << "=== Ping-Pong Benchmark Result ===\n"
              << "server        : " << server_addr_.ToIpPort() << '\n'
              << "threads       : " << cfg_.threads << '\n'
              << "sessions      : " << num_connected_.load() << '/'
              << cfg_.sessions << '\n'
              << "block_size    : " << cfg_.block_size << " B\n"
              << "elapsed       : " << std::setprecision(3) << elapsed_sec
              << " s\n"
              << "total_bytes   : " << total_bytes << " B\n"
              << "total_msgs    : " << total_messages << '\n'
              << std::setprecision(2)
              << "throughput    : " << mib_s << " MiB/s (" << mb_s
              << " MB/s)\n"
              << "qps           : " << qps << " msg/s\n";

    if (cfg_.latency && total_rtt_count > 0) {
      std::vector<int64_t> merged;
      merged.reserve(total_samples);
      for (auto& s : all_stats) {
        merged.insert(merged.end(), s.rtt_samples_ns.begin(),
                      s.rtt_samples_ns.end());
      }
      std::sort(merged.begin(), merged.end());

      const double avg_us =
          (total_rtt_sum_ns / static_cast<double>(total_rtt_count)) / 1000.0;
      const double min_us = static_cast<double>(global_min_ns) / 1000.0;
      const double max_us = static_cast<double>(global_max_ns) / 1000.0;
      const double p50_us = PercentileUs(merged, 0.50);
      const double p99_us = PercentileUs(merged, 0.99);
      const double p999_us = PercentileUs(merged, 0.999);

      std::cout << "rtt_samples   : " << merged.size() << " / "
                << total_rtt_count << '\n'
                << "rtt_avg       : " << avg_us << " us\n"
                << "rtt_min       : " << min_us << " us\n"
                << "rtt_p50       : " << p50_us << " us\n"
                << "rtt_p99       : " << p99_us << " us\n"
                << "rtt_p999      : " << p999_us << " us\n"
                << "rtt_max       : " << max_us << " us\n";
    }
  }

  te::net::EventLoop* base_loop_;
  te::net::InetAddress server_addr_;
  ClientConfig cfg_;
  te::net::EventLoopThreadPool pool_;
  std::vector<char> message_;
  std::vector<std::shared_ptr<Session>> sessions_;

  std::atomic<int> num_connected_{0};
  std::atomic<int> num_disconnected_{0};
  std::atomic<bool> stopping_{false};
  bool all_connected_ = false;
  bool connect_failed_ = false;
  bool finished_ = false;
  SteadyClock::time_point start_time_{};
  SteadyClock::time_point end_time_{};
  te::net::TimerId connect_timer_{};
  te::net::TimerId timeout_timer_{};
  te::net::TimerId force_quit_timer_{};
};

void Session::OnConnection(const te::net::TcpConnectionPtr& conn) {
  if (conn->Connected()) {
    conn->SetTcpNoDelay(true);
    owner_->NotifyConnected();
  } else {
    owner_->NotifyDisconnected();
  }
}

void Session::OnMessage(const te::net::TcpConnectionPtr& conn,
                        te::net::Buffer* buf) {
  const size_t n = buf->ReadableBytes();
  stats_.bytes_read += n;
  received_in_frame_ += n;
  buf->RetrieveAll();

  const size_t block_size = message_->size();
  while (received_in_frame_ >= block_size) {
    received_in_frame_ -= block_size;
    ++stats_.messages_read;
    if (track_latency_) {
      const auto now = SteadyClock::now();
      const int64_t rtt_ns =
          std::chrono::duration_cast<std::chrono::nanoseconds>(now - send_time_)
              .count();
      RecordRtt(rtt_ns);
      if (!owner_->IsStopping()) {
        send_time_ = now;
        conn->Send(message_->data(), message_->size());
      } else {
        conn->Shutdown();
        return;
      }
    } else {
      if (!owner_->IsStopping()) {
        conn->Send(message_->data(), message_->size());
      } else {
        conn->Shutdown();
        return;
      }
    }
  }
}

}  // namespace

int main(int argc, char* argv[]) {
  ClientConfig cfg;
  bool show_help = false;
  if (!ParseArgs(argc, argv, &cfg, &show_help)) {
    PrintUsage(argv[0]);
    return 1;
  }
  if (show_help) {
    PrintUsage(argv[0]);
    return 0;
  }

  te::net::Logger::SetLogLevel(te::net::Logger::kWarn);

  const bool is_ipv6 = (cfg.host.find(':') != std::string::npos);
  const te::net::InetAddress server_addr(cfg.host, cfg.port, is_ipv6);
  if (!server_addr.Valid()) {
    std::cerr << "Error: invalid server IP address '" << cfg.host << "'\n";
    return 1;
  }

  te::net::EventLoop base_loop;
  PingPongClientApp app(&base_loop, server_addr, cfg);
  return app.Run();
}
