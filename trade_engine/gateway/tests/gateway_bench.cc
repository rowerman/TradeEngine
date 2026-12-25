#include "gateway/market/md_gateway.h"
#include "gateway/order/order_gateway.h"
#include "gateway/protocol/order_wire.h"

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <optional>
#include <poll.h>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <variant>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

namespace {

namespace wire = gateway::wire;
namespace order = gateway::order;
namespace market = gateway::market;

inline void CpuPause() noexcept {
#if defined(__x86_64__) || defined(_M_X64)
  _mm_pause();
#else
  std::this_thread::yield();
#endif
}

inline std::uint64_t SteadyNowNs() noexcept {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

struct ProcStatusSnapshot {
  std::size_t vm_rss_kb{0};
  std::size_t vm_hwm_kb{0};
  std::size_t threads{0};
};

ProcStatusSnapshot ReadProcStatus() {
  ProcStatusSnapshot snapshot;
  std::ifstream in("/proc/self/status");
  std::string line;
  while (std::getline(in, line)) {
    if (line.starts_with("VmRSS:")) {
      std::istringstream iss(line.substr(6));
      iss >> snapshot.vm_rss_kb;
    } else if (line.starts_with("VmHWM:")) {
      std::istringstream iss(line.substr(6));
      iss >> snapshot.vm_hwm_kb;
    } else if (line.starts_with("Threads:")) {
      std::istringstream iss(line.substr(8));
      iss >> snapshot.threads;
    }
  }
  return snapshot;
}

std::string GatewayBackendName() {
#if defined(GATEWAY_USE_TE_NET)
  return "te_net";
#else
  return "raw_epoll";
#endif
}

struct LatencySummary {
  double min_us{0.0};
  double p50_us{0.0};
  double p95_us{0.0};
  double p99_us{0.0};
  double p999_us{0.0};
  double max_us{0.0};
  double mean_us{0.0};
};

double PercentileNs(const std::vector<std::uint64_t>& sorted,
                    double q) noexcept {
  if (sorted.empty()) {
    return 0.0;
  }
  const double pos = q * static_cast<double>(sorted.size() - 1);
  const std::size_t lo = static_cast<std::size_t>(std::floor(pos));
  const std::size_t hi = std::min(lo + 1, sorted.size() - 1);
  const double frac = pos - static_cast<double>(lo);
  const double ns = static_cast<double>(sorted[lo]) * (1.0 - frac) +
                    static_cast<double>(sorted[hi]) * frac;
  return ns / 1000.0;
}

LatencySummary SummarizeLatency(std::vector<std::uint64_t>& samples_ns) {
  LatencySummary s;
  if (samples_ns.empty()) {
    return s;
  }
  std::sort(samples_ns.begin(), samples_ns.end());
  double sum_ns = 0.0;
  for (std::uint64_t v : samples_ns) {
    sum_ns += static_cast<double>(v);
  }
  s.min_us = static_cast<double>(samples_ns.front()) / 1000.0;
  s.p50_us = PercentileNs(samples_ns, 0.50);
  s.p95_us = PercentileNs(samples_ns, 0.95);
  s.p99_us = PercentileNs(samples_ns, 0.99);
  s.p999_us = PercentileNs(samples_ns, 0.999);
  s.max_us = static_cast<double>(samples_ns.back()) / 1000.0;
  s.mean_us = (sum_ns / static_cast<double>(samples_ns.size())) / 1000.0;
  return s;
}

struct PendingOrderEcho {
  order::SessionId session_id{0};
  std::uint64_t request_id{0};
  std::uint64_t account_id{0};
  trading::Price price{0};
  trading::Qty qty{0};
  trading::SymbolId symbol_id{0};
  trading::Side side{trading::Side::kBuy};
  trading::OrderType order_type{trading::OrderType::kLimit};
};

// SPSC ring buffer between gateway IO thread (submitter_) and responder thread.
template <typename T, std::size_t CapacityPow2>
class SpscRing {
  static_assert((CapacityPow2 & (CapacityPow2 - 1)) == 0,
                "CapacityPow2 must be a power of two");

 public:
  bool TryPush(const T& item) noexcept {
    const std::size_t head = head_.load(std::memory_order_relaxed);
    const std::size_t next = (head + 1) & kMask;
    if (next == tail_.load(std::memory_order_acquire)) {
      return false;
    }
    buffer_[head] = item;
    head_.store(next, std::memory_order_release);
    return true;
  }

  bool TryPop(T& item) noexcept {
    const std::size_t tail = tail_.load(std::memory_order_relaxed);
    if (tail == head_.load(std::memory_order_acquire)) {
      return false;
    }
    item = buffer_[tail];
    tail_.store((tail + 1) & kMask, std::memory_order_release);
    return true;
  }

 private:
  static constexpr std::size_t kMask = CapacityPow2 - 1;
  alignas(64) std::atomic<std::size_t> head_{0};
  alignas(64) std::atomic<std::size_t> tail_{0};
  std::array<T, CapacityPow2> buffer_{};
};

std::array<char, wire::kCredentialBytes> MakeCred(std::string_view value) {
  std::array<char, wire::kCredentialBytes> out{};
  const std::size_t n = std::min(value.size(), out.size());
  std::memcpy(out.data(), value.data(), n);
  return out;
}

int ConnectTcpClient(std::uint16_t port) {
  const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    return -1;
  }
  const int nodelay = 1;
  static_cast<void>(
      ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay)));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  if (::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) != 1) {
    ::close(fd);
    return -1;
  }
  if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr),
                sizeof(addr)) < 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

void SetNonBlocking(int fd) {
  const int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags >= 0) {
    static_cast<void>(::fcntl(fd, F_SETFL, flags | O_NONBLOCK));
  }
}

bool SendAllBlocking(int fd, const std::byte* data, std::size_t size) {
  std::size_t offset = 0;
  while (offset < size) {
    const ssize_t n =
        ::send(fd, data + offset, size - offset, MSG_NOSIGNAL);
    if (n > 0) {
      offset += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    return false;
  }
  return true;
}

bool RecvOneFrameBlocking(int fd, std::vector<std::byte>& rx_buf,
                          wire::DecodedOrderFrame& out_frame) {
  std::array<std::byte, 16384> tmp{};
  while (true) {
    if (!rx_buf.empty()) {
      const wire::OrderFrameDecodeResult decoded =
          wire::DecodeNextOrderFrame(rx_buf);
      if (decoded.ok()) {
        out_frame = decoded.frame;
        rx_buf.erase(rx_buf.begin(),
                     rx_buf.begin() +
                         static_cast<std::ptrdiff_t>(decoded.consumed));
        return true;
      }
      if (decoded.status != wire::CodecStatus::kNeedMoreData) {
        return false;
      }
    }
    const ssize_t n = ::recv(fd, tmp.data(), tmp.size(), 0);
    if (n > 0) {
      rx_buf.insert(rx_buf.end(), tmp.begin(),
                    tmp.begin() + static_cast<std::ptrdiff_t>(n));
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    return false;
  }
}

wire::EncodeResult EncodeNewOrderFrame(std::uint64_t seq,
                                       std::uint64_t req_id,
                                       std::uint64_t account_id,
                                       std::uint64_t ts_ns) {
  wire::NewOrderMessage msg{
      .request_id = req_id,
      .account_id = account_id,
      .timestamp_ns = ts_ns,
      .price = 10'200,
      .qty = 100,
      .client_order_id = MakeCred("bench-order"),
      .symbol_id = 1,
      .side = trading::Side::kBuy,
      .order_type = trading::OrderType::kLimit,
  };
  return wire::EncodeOrderMessage(msg, seq);
}

struct Options {
  std::string mode{"all"};
  std::size_t sessions{1};
  std::size_t orders{20000};
  std::size_t warmup{2000};
  std::size_t pipeline_depth{64};
  std::size_t md_frames{200000};
  std::size_t md_batch{1024};
  std::size_t md_history{65536};
  bool md_bind_receiver{false};
};

void PrintUsage(const char* argv0) {
  std::cerr
      << "Usage: " << argv0 << " [options]\n"
      << "  --mode all|order-rtt|order-pipeline|md   (default: all)\n"
      << "  --sessions N                             (default: 1)\n"
      << "  --orders N           orders per session  (default: 20000)\n"
      << "  --warmup N           warmup per session  (default: 2000)\n"
      << "  --pipeline-depth N   in-flight / session (default: 64)\n"
      << "  --md-frames N                            (default: 200000)\n"
      << "  --md-batch N         source_batch_size   (default: 1024)\n"
      << "  --md-history N       history_capacity    (default: 65536)\n"
      << "  --md-bind-receiver 0|1                   (default: 0)\n";
}

bool ParseSize(const char* s, std::size_t* out) {
  if (s == nullptr || *s == '\0') {
    return false;
  }
  char* end = nullptr;
  const unsigned long long val = std::strtoull(s, &end, 10);
  if (end == s || *end != '\0') {
    return false;
  }
  *out = static_cast<std::size_t>(val);
  return true;
}

bool ParseArgs(int argc, char** argv, Options* opts) {
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    auto need_value = [&](const char** val) -> bool {
      if (i + 1 >= argc) {
        std::cerr << "Missing value for " << arg << "\n";
        return false;
      }
      *val = argv[++i];
      return true;
    };
    const char* v = nullptr;
    if (arg == "--help" || arg == "-h") {
      PrintUsage(argv[0]);
      std::exit(0);
    } else if (arg == "--mode") {
      if (!need_value(&v)) return false;
      opts->mode = v;
    } else if (arg == "--sessions") {
      if (!need_value(&v) || !ParseSize(v, &opts->sessions) ||
          opts->sessions == 0) {
        return false;
      }
    } else if (arg == "--orders") {
      if (!need_value(&v) || !ParseSize(v, &opts->orders) ||
          opts->orders == 0) {
        return false;
      }
    } else if (arg == "--warmup") {
      if (!need_value(&v) || !ParseSize(v, &opts->warmup)) {
        return false;
      }
    } else if (arg == "--pipeline-depth") {
      if (!need_value(&v) || !ParseSize(v, &opts->pipeline_depth) ||
          opts->pipeline_depth == 0) {
        return false;
      }
    } else if (arg == "--md-frames") {
      if (!need_value(&v) || !ParseSize(v, &opts->md_frames) ||
          opts->md_frames == 0) {
        return false;
      }
    } else if (arg == "--md-batch") {
      if (!need_value(&v) || !ParseSize(v, &opts->md_batch) ||
          opts->md_batch == 0) {
        return false;
      }
    } else if (arg == "--md-history") {
      if (!need_value(&v) || !ParseSize(v, &opts->md_history) ||
          opts->md_history == 0) {
        return false;
      }
    } else if (arg == "--md-bind-receiver") {
      std::size_t flag = 0;
      if (!need_value(&v) || !ParseSize(v, &flag) || flag > 1) {
        return false;
      }
      opts->md_bind_receiver = (flag == 1);
    } else {
      std::cerr << "Unknown option: " << arg << "\n";
      return false;
    }
  }
  return true;
}

bool PerformLogon(int fd, order::SessionId session_id,
                  std::vector<std::byte>& rx_buf) {
  wire::LogonMessage logon{
      .session_id = session_id,
      .timestamp_ns = SteadyNowNs(),
      .heartbeat_interval_ms = 30000,
      .username = MakeCred("bench"),
      .password = MakeCred("secret"),
  };
  const wire::EncodeResult encoded = wire::EncodeOrderMessage(logon, 1);
  if (!encoded.ok()) {
    return false;
  }
  if (!SendAllBlocking(fd, encoded.frame.bytes.data(), encoded.frame.size)) {
    return false;
  }
  wire::DecodedOrderFrame reply;
  if (!RecvOneFrameBlocking(fd, rx_buf, reply)) {
    return false;
  }
  return std::holds_alternative<wire::HeartbeatMessage>(reply.message);
}

bool RunOrderBenchmark(const Options& opts, bool pipelined) {
  const std::string scenario =
      pipelined ? "order_pipeline" : "order_rtt";
  const std::size_t sessions = opts.sessions;
  const std::size_t warmup = opts.warmup;
  const std::size_t measured = opts.orders;
  const std::size_t total_per_session = warmup + measured;
  const std::size_t depth = pipelined ? opts.pipeline_depth : 1;

  auto ring = std::make_unique<SpscRing<PendingOrderEcho, 65536>>();
  std::atomic<bool> responder_stop{false};
  std::atomic<std::uint64_t> submitted_count{0};
  std::atomic<std::uint64_t> published_count{0};
  std::atomic<std::uint64_t> publish_failures{0};
  std::atomic<std::uint64_t> ring_full_spins{0};
  std::atomic<std::uint64_t> next_order_id{1};

  order::OrderEntryGatewayConfig cfg;
  cfg.bind_address = "127.0.0.1";
  cfg.port = 0;
  cfg.max_connections = std::max<std::size_t>(1024, sessions * 2);
  cfg.max_sessions = std::max<std::size_t>(4096, sessions * 2);
  cfg.max_input_buffer_bytes = 256 * 1024;
  cfg.max_output_buffer_bytes = 4 * 1024 * 1024;
  cfg.max_pending_reports = 65536;
  cfg.session.heartbeat_timeout_ns = 60'000'000'000ULL;
  cfg.session.output_cache_capacity = 4096;
  cfg.session.rate_limit = {
      .burst_tokens = 10'000'000ULL,
      .refill_tokens_per_second = 10'000'000ULL,
  };

  auto authenticator = [sessions](order::SessionId session_id,
                                  const wire::LogonMessage&)
      -> std::optional<trading::AccountId> {
    if (session_id >= 1 && session_id <= sessions) {
      return 1000 + session_id;
    }
    return std::nullopt;
  };

  auto submitter = [&](const trading::OrderCommand& cmd) -> bool {
    const order::SessionId sid =
        static_cast<order::SessionId>(cmd.account_id - 1000);
    const PendingOrderEcho echo{
        .session_id = sid,
        .request_id = cmd.req_id,
        .account_id = cmd.account_id,
        .price = cmd.price,
        .qty = cmd.qty,
        .symbol_id = cmd.symbol_id,
        .side = cmd.side,
        .order_type = cmd.order_type,
    };
    while (!ring->TryPush(echo)) {
      ring_full_spins.fetch_add(1, std::memory_order_relaxed);
      CpuPause();
    }
    submitted_count.fetch_add(1, std::memory_order_relaxed);
    return true;
  };

  const ProcStatusSnapshot rss_before = ReadProcStatus();
  order::OrderEntryGateway gateway(cfg, authenticator, submitter);
  std::string err;
  if (!gateway.Start(&err)) {
    std::cerr << "OrderEntryGateway::Start failed: " << err << "\n";
    return false;
  }
  const std::uint16_t port = gateway.local_port();

  std::thread gw_thread([&]() { gateway.Run(); });
  std::thread responder_thread([&]() {
    PendingOrderEcho echo;
    std::uint32_t idle_spins = 0;
    while (true) {
      if (ring->TryPop(echo)) {
        idle_spins = 0;
        const std::uint64_t oid =
            next_order_id.fetch_add(1, std::memory_order_relaxed);
        const wire::ExecReportMessage report{
            .order_id = oid,
            .request_id = echo.request_id,
            .trade_id = oid,
            .timestamp_ns = SteadyNowNs(),
            .account_id = echo.account_id,
            .price = echo.price,
            .qty = echo.qty,
            .exec_price = echo.price,
            .exec_qty = 0,
            .leaves_qty = echo.qty,
            .symbol_id = echo.symbol_id,
            .side = echo.side,
            .order_type = echo.order_type,
            .exec_type = wire::ExecType::kAck,
        };
        while (!gateway.PublishReport(echo.session_id, report)) {
          if (responder_stop.load(std::memory_order_acquire)) {
            return;
          }
          publish_failures.fetch_add(1, std::memory_order_relaxed);
          CpuPause();
        }
        published_count.fetch_add(1, std::memory_order_relaxed);
      } else {
        if (responder_stop.load(std::memory_order_acquire)) {
          return;
        }
        if (++idle_spins < 256) {
          CpuPause();
        } else {
          std::this_thread::yield();
        }
      }
    }
  });

  std::vector<int> fds(sessions, -1);
  std::vector<std::vector<std::byte>> init_rx(sessions);
  for (std::size_t i = 0; i < sessions; ++i) {
    fds[i] = ConnectTcpClient(port);
    if (fds[i] < 0 || !PerformLogon(fds[i], i + 1, init_rx[i])) {
      std::cerr << "Failed to connect/logon session " << (i + 1) << "\n";
      responder_stop.store(true, std::memory_order_release);
      gateway.Stop();
      responder_thread.join();
      gw_thread.join();
      for (int fd : fds) {
        if (fd >= 0) ::close(fd);
      }
      return false;
    }
  }

  std::vector<std::vector<std::uint64_t>> per_session_lat(sessions);
  for (auto& v : per_session_lat) {
    v.reserve(measured);
  }
  std::atomic<bool> failed{false};
  std::atomic<std::size_t> ready_count{0};
  std::atomic<bool> go{false};
  std::atomic<std::uint64_t> measure_start_ns{0};
  std::atomic<std::uint64_t> measure_end_ns{0};
  std::atomic<std::size_t> warmup_done_count{0};

  // Record process RSS & thread count while gateway is live with all sessions logged in.
  const ProcStatusSnapshot rss_active = ReadProcStatus();

  std::vector<std::thread> clients;
  clients.reserve(sessions);
  for (std::size_t i = 0; i < sessions; ++i) {
    clients.emplace_back([&, i]() {
      const int fd = fds[i];
      const order::SessionId sid = i + 1;
      const trading::AccountId acct = 1000 + sid;
      auto& latencies = per_session_lat[i];

      ready_count.fetch_add(1, std::memory_order_release);
      while (!go.load(std::memory_order_acquire)) {
        CpuPause();
      }

      if (!pipelined) {
        std::vector<std::byte> rx_buf;
        rx_buf.reserve(4096);
        for (std::size_t k = 0; k < total_per_session; ++k) {
          if (k == warmup) {
            const std::size_t done =
                warmup_done_count.fetch_add(1, std::memory_order_acq_rel) + 1;
            if (done == sessions) {
              measure_start_ns.store(SteadyNowNs(), std::memory_order_release);
            } else {
              while (measure_start_ns.load(std::memory_order_acquire) == 0) {
                CpuPause();
              }
            }
          }
          const std::uint64_t seq = static_cast<std::uint64_t>(k + 2);
          const std::uint64_t req_id = static_cast<std::uint64_t>(k + 1);
          const std::uint64_t t0 = SteadyNowNs();
          const wire::EncodeResult encoded =
              EncodeNewOrderFrame(seq, req_id, acct, t0);
          if (!encoded.ok() ||
              !SendAllBlocking(fd, encoded.frame.bytes.data(),
                               encoded.frame.size)) {
            failed.store(true, std::memory_order_release);
            return;
          }
          wire::DecodedOrderFrame reply;
          if (!RecvOneFrameBlocking(fd, rx_buf, reply) ||
              !std::holds_alternative<wire::ExecReportMessage>(reply.message)) {
            failed.store(true, std::memory_order_release);
            return;
          }
          const std::uint64_t t1 = SteadyNowNs();
          if (k >= warmup) {
            latencies.push_back(t1 - t0);
          }
        }
      } else {
        SetNonBlocking(fd);
        std::vector<std::uint64_t> send_ts(depth, 0);
        std::vector<std::byte> rx_buf;
        rx_buf.reserve(65536);
        std::size_t rx_head = 0;
        std::array<std::byte, 65536> recv_chunk{};

        std::size_t sent_orders = 0;
        std::size_t recv_orders = 0;
        std::vector<std::byte> tx_buf;
        tx_buf.reserve(16384);
        std::size_t tx_head = 0;

        while (recv_orders < total_per_session) {
          if (recv_orders == warmup && sent_orders == warmup &&
              tx_head == tx_buf.size()) {
            // Barrier before timed phase so warmup does not skew throughput.
          }
          if (sent_orders == warmup &&
              warmup_done_count.load(std::memory_order_acquire) < sessions) {
            // Wait until all warmup replies return before starting timed burst.
            if (recv_orders == warmup) {
              const std::size_t done =
                  warmup_done_count.fetch_add(1, std::memory_order_acq_rel) + 1;
              if (done == sessions) {
                measure_start_ns.store(SteadyNowNs(),
                                       std::memory_order_release);
              } else {
                while (measure_start_ns.load(std::memory_order_acquire) == 0) {
                  CpuPause();
                }
              }
            }
          }

          bool progressed = false;
          // Fill pipeline up to depth, pausing at warmup boundary until drained.
          const std::size_t send_limit =
              warmup_done_count.load(std::memory_order_acquire) < sessions
                  ? warmup
                  : total_per_session;
          while (sent_orders < send_limit &&
                 (sent_orders - recv_orders) < depth &&
                 tx_buf.size() - tx_head < 12288) {
            const std::uint64_t seq =
                static_cast<std::uint64_t>(sent_orders + 2);
            const std::uint64_t req_id =
                static_cast<std::uint64_t>(sent_orders + 1);
            const std::uint64_t t0 = SteadyNowNs();
            send_ts[sent_orders % depth] = t0;
            const wire::EncodeResult encoded =
                EncodeNewOrderFrame(seq, req_id, acct, t0);
            if (!encoded.ok()) {
              failed.store(true, std::memory_order_release);
              return;
            }
            tx_buf.insert(
                tx_buf.end(), encoded.frame.bytes.begin(),
                encoded.frame.bytes.begin() +
                    static_cast<std::ptrdiff_t>(encoded.frame.size));
            ++sent_orders;
            progressed = true;
          }

          // Flush pending tx bytes.
          if (tx_head < tx_buf.size()) {
            const ssize_t n =
                ::send(fd, tx_buf.data() + tx_head, tx_buf.size() - tx_head,
                       MSG_NOSIGNAL);
            if (n > 0) {
              tx_head += static_cast<std::size_t>(n);
              if (tx_head == tx_buf.size()) {
                tx_buf.clear();
                tx_head = 0;
              }
              progressed = true;
            } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
                       errno != EINTR) {
              failed.store(true, std::memory_order_release);
              return;
            }
          }

          // Read available replies.
          while (true) {
            const ssize_t n =
                ::recv(fd, recv_chunk.data(), recv_chunk.size(), 0);
            if (n > 0) {
              if (rx_head == rx_buf.size()) {
                rx_buf.clear();
                rx_head = 0;
              }
              rx_buf.insert(rx_buf.end(), recv_chunk.begin(),
                            recv_chunk.begin() +
                                static_cast<std::ptrdiff_t>(n));
              progressed = true;
              continue;
            }
            if (n == 0) {
              failed.store(true, std::memory_order_release);
              return;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
              break;
            }
            if (errno == EINTR) {
              continue;
            }
            failed.store(true, std::memory_order_release);
            return;
          }

          // Decode replies.
          while (rx_head < rx_buf.size()) {
            const std::span<const std::byte> view(rx_buf.data() + rx_head,
                                                  rx_buf.size() - rx_head);
            const wire::OrderFrameDecodeResult decoded =
                wire::DecodeNextOrderFrame(view);
            if (decoded.status == wire::CodecStatus::kNeedMoreData) {
              break;
            }
            if (!decoded.ok() ||
                !std::holds_alternative<wire::ExecReportMessage>(
                    decoded.frame.message)) {
              failed.store(true, std::memory_order_release);
              return;
            }
            const std::uint64_t t1 = SteadyNowNs();
            if (recv_orders >= warmup) {
              const std::uint64_t t0 = send_ts[recv_orders % depth];
              latencies.push_back(t1 - t0);
            }
            rx_head += decoded.consumed;
            ++recv_orders;
            progressed = true;
          }
          if (rx_head == rx_buf.size()) {
            rx_buf.clear();
            rx_head = 0;
          } else if (rx_head > 32768) {
            rx_buf.erase(rx_buf.begin(),
                         rx_buf.begin() +
                             static_cast<std::ptrdiff_t>(rx_head));
            rx_head = 0;
          }

          if (!progressed) {
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLIN | (tx_head < tx_buf.size() ? POLLOUT : 0);
            static_cast<void>(::poll(&pfd, 1, 1));
          }
        }
      }

      const std::uint64_t done_ns = SteadyNowNs();
      std::uint64_t prev = measure_end_ns.load(std::memory_order_acquire);
      while (done_ns > prev &&
             !measure_end_ns.compare_exchange_weak(
                 prev, done_ns, std::memory_order_acq_rel)) {
      }
    });
  }

  while (ready_count.load(std::memory_order_acquire) < sessions) {
    CpuPause();
  }
  if (warmup == 0) {
    measure_start_ns.store(SteadyNowNs(), std::memory_order_release);
  }
  go.store(true, std::memory_order_release);

  for (auto& t : clients) {
    t.join();
  }

  const ProcStatusSnapshot rss_peak = ReadProcStatus();
  responder_stop.store(true, std::memory_order_release);
  gateway.Stop();
  responder_thread.join();
  gw_thread.join();
  for (int fd : fds) {
    ::close(fd);
  }

  if (failed.load(std::memory_order_acquire)) {
    std::cerr << scenario << " failed!\n";
    return false;
  }

  std::vector<std::uint64_t> all_lat;
  all_lat.reserve(sessions * measured);
  for (const auto& v : per_session_lat) {
    all_lat.insert(all_lat.end(), v.begin(), v.end());
  }
  const LatencySummary lat = SummarizeLatency(all_lat);
  const std::uint64_t t_start = measure_start_ns.load();
  const std::uint64_t t_end = measure_end_ns.load();
  const double elapsed_s =
      t_end > t_start ? static_cast<double>(t_end - t_start) / 1e9 : 0.0;
  const double total_orders = static_cast<double>(sessions * measured);
  const double qps = elapsed_s > 0.0 ? total_orders / elapsed_s : 0.0;

  std::cout << std::fixed << std::setprecision(2)
            << "[RESULT] backend=" << GatewayBackendName()
            << " scenario=" << scenario
            << " sessions=" << sessions
            << " depth=" << depth
            << " orders=" << (sessions * measured)
            << " warmup=" << (sessions * warmup)
            << " elapsed_ms=" << (elapsed_s * 1000.0)
            << " qps=" << qps
            << " p50_us=" << lat.p50_us
            << " p95_us=" << lat.p95_us
            << " p99_us=" << lat.p99_us
            << " p999_us=" << lat.p999_us
            << " min_us=" << lat.min_us
            << " max_us=" << lat.max_us
            << " mean_us=" << lat.mean_us
            << " rss_before_kb=" << rss_before.vm_rss_kb
            << " rss_active_kb=" << rss_active.vm_rss_kb
            << " rss_delta_kb="
            << (rss_active.vm_rss_kb >= rss_before.vm_rss_kb
                    ? rss_active.vm_rss_kb - rss_before.vm_rss_kb
                    : 0)
            << " vmhwm_kb=" << rss_peak.vm_hwm_kb
            << " threads_active=" << rss_active.threads
            << " pub_retries=" << publish_failures.load()
            << " ring_spins=" << ring_full_spins.load()
            << "\n";
  return true;
}

std::vector<trading::MarketFeedFrame> MakeTemplateFrames(std::size_t count) {
  std::vector<trading::MarketFeedFrame> frames;
  frames.reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    const bool is_trade = (i % 5 == 0);
    const std::size_t slot = i % 20;
    const bool is_buy = slot < 10;
    const trading::Price price =
        is_buy ? static_cast<trading::Price>(10'000 - (slot * 10))
               : static_cast<trading::Price>(10'100 + ((slot - 10) * 10));
    frames.push_back(trading::MarketFeedFrame{
        .feed_seq_num = 0,
        .timestamp_ns = 1'000'000 + i,
        .price = price,
        .qty = static_cast<trading::Qty>(100 + (i % 500)),
        .snapshot_id = 0,
        .symbol_id = 1,
        .frame_type = is_trade
                          ? trading::MarketFeedFrameType::kTrade
                          : trading::MarketFeedFrameType::kL2LevelUpdate,
        .side = is_buy ? trading::Side::kBuy : trading::Side::kSell,
        .flags = 0,
    });
  }
  return frames;
}

int OpenMulticastReceiver(const char* group_ip, std::uint16_t port) {
  const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    return -1;
  }
  const int reuse = 1;
  static_cast<void>(
      ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  if (::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) < 0) {
    ::close(fd);
    return -1;
  }
  ip_mreq mreq{};
  static_cast<void>(::inet_pton(AF_INET, group_ip, &mreq.imr_multiaddr));
  static_cast<void>(::inet_pton(AF_INET, "127.0.0.1", &mreq.imr_interface));
  static_cast<void>(
      ::setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)));
  return fd;
}

bool RunMarketDataBenchmark(const Options& opts) {
  constexpr const char* kGroupIp = "239.255.42.99";
  constexpr std::size_t kTemplateCount = 1024;
  const std::vector<trading::MarketFeedFrame> templates =
      MakeTemplateFrames(kTemplateCount);
  const std::size_t total_frames = opts.md_frames;

  std::atomic<std::uint64_t> start_ns{0};
  std::atomic<std::uint64_t> end_ns{0};
  std::atomic<bool> done{false};
  std::size_t next_seq = 0;

  auto poller = [&](trading::MarketFeedFrame& frame)
      -> market::MarketFrameSourceStatus {
    if (next_seq == 0) {
      start_ns.store(SteadyNowNs(), std::memory_order_release);
    }
    if (next_seq >= total_frames) {
      if (!done.load(std::memory_order_relaxed)) {
        end_ns.store(SteadyNowNs(), std::memory_order_release);
        done.store(true, std::memory_order_release);
      }
      return market::MarketFrameSourceStatus::kEmpty;
    }
    frame = templates[next_seq & (kTemplateCount - 1)];
    ++next_seq;
    frame.feed_seq_num = static_cast<trading::SeqNum>(next_seq);
    return market::MarketFrameSourceStatus::kFrame;
  };

  market::MarketDataGatewayConfig cfg;
  cfg.multicast_address = kGroupIp;
  cfg.multicast_port = 0;
  cfg.multicast_interface = "127.0.0.1";
  cfg.multicast_ttl = 1;
  cfg.tcp_bind_address = "127.0.0.1";
  cfg.tcp_port = 0;
  cfg.history_capacity = opts.md_history;
  cfg.max_connections = 64;
  cfg.max_output_buffer_bytes = 1024 * 1024;
  cfg.poll_interval_ms = 1;
  cfg.source_batch_size = opts.md_batch;

  const ProcStatusSnapshot rss_before = ReadProcStatus();
  market::MarketDataGateway gateway(cfg, poller);
  std::string err;
  if (!gateway.Start(&err)) {
    std::cerr << "MarketDataGateway::Start failed: " << err << "\n";
    return false;
  }

  int rx_fd = -1;
  std::atomic<bool> rx_stop{false};
  std::atomic<std::uint64_t> rx_packets{0};
  std::thread rx_thread;
  if (opts.md_bind_receiver) {
    rx_fd = OpenMulticastReceiver(kGroupIp, gateway.multicast_port());
    if (rx_fd >= 0) {
      rx_thread = std::thread([&]() {
        std::array<char, 2048> buf{};
        while (!rx_stop.load(std::memory_order_acquire)) {
          const ssize_t n = ::recv(rx_fd, buf.data(), buf.size(), 0);
          if (n > 0) {
            rx_packets.fetch_add(1, std::memory_order_relaxed);
          } else {
            CpuPause();
          }
        }
      });
    }
  }

  std::thread gw_thread([&]() { gateway.Run(); });
  // Snapshot threads/RSS once gateway is running.
  while (!done.load(std::memory_order_acquire)) {
    std::this_thread::sleep_for(std::chrono::microseconds(200));
  }
  const ProcStatusSnapshot rss_active = ReadProcStatus();
  const market::MarketDataGatewayStats stats = gateway.stats();

  rx_stop.store(true, std::memory_order_release);
  gateway.Stop();
  gw_thread.join();
  if (rx_thread.joinable()) {
    rx_thread.join();
  }
  if (rx_fd >= 0) {
    ::close(rx_fd);
  }

  const std::uint64_t t0 = start_ns.load();
  const std::uint64_t t1 = end_ns.load();
  const double elapsed_s =
      t1 > t0 ? static_cast<double>(t1 - t0) / 1e9 : 0.0;
  const double fps =
      elapsed_s > 0.0 ? static_cast<double>(total_frames) / elapsed_s : 0.0;

  std::cout << std::fixed << std::setprecision(2)
            << "[RESULT] backend=" << GatewayBackendName()
            << " scenario=md_publish"
            << " frames=" << total_frames
            << " batch=" << opts.md_batch
            << " history=" << opts.md_history
            << " receiver=" << (opts.md_bind_receiver ? 1 : 0)
            << " elapsed_ms=" << (elapsed_s * 1000.0)
            << " frames_per_sec=" << fps
            << " published=" << stats.published_incrementals
            << " broadcast=" << stats.broadcast_frames
            << " udp_fail=" << stats.udp_send_failures
            << " rx_pkts=" << rx_packets.load()
            << " rss_before_kb=" << rss_before.vm_rss_kb
            << " rss_active_kb=" << rss_active.vm_rss_kb
            << " rss_delta_kb="
            << (rss_active.vm_rss_kb >= rss_before.vm_rss_kb
                    ? rss_active.vm_rss_kb - rss_before.vm_rss_kb
                    : 0)
            << " vmhwm_kb=" << rss_active.vm_hwm_kb
            << " threads_active=" << rss_active.threads
            << "\n";
  return stats.published_incrementals == total_frames;
}

}  // namespace

int main(int argc, char** argv) {
  Options opts;
  if (!ParseArgs(argc, argv, &opts)) {
    PrintUsage(argv[0]);
    return 2;
  }

  bool ok = true;
  if (opts.mode == "all" || opts.mode == "order-rtt") {
    ok = RunOrderBenchmark(opts, false) && ok;
  }
  if (opts.mode == "all" || opts.mode == "order-pipeline") {
    ok = RunOrderBenchmark(opts, true) && ok;
  }
  if (opts.mode == "all" || opts.mode == "md") {
    ok = RunMarketDataBenchmark(opts) && ok;
  }
  if (opts.mode != "all" && opts.mode != "order-rtt" &&
      opts.mode != "order-pipeline" && opts.mode != "md") {
    std::cerr << "Invalid --mode: " << opts.mode << "\n";
    return 2;
  }
  return ok ? 0 : 1;
}
