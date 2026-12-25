#include "gateway/market/md_gateway.h"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "te/net/buffer.h"
#include "te/net/event_loop.h"
#include "te/net/inet_address.h"
#include "te/net/tcp_connection.h"
#include "te/net/tcp_server.h"
#include "te/net/udp_socket.h"

namespace gateway::market {

namespace {

inline constexpr std::uint32_t kMarketDataRequestMagic = 0x4D445131U;
inline constexpr std::uint8_t kMarketDataRequestVersion = 1;
inline constexpr std::size_t kSnapshotDepth = 10;

template <typename Integer>
void WriteBigEndian(EncodedMarketDataRequest* output,
                    std::size_t offset, Integer value) noexcept {
  const Integer converted = wire::ToBigEndian(value);
  std::memcpy(output->data() + offset, &converted, sizeof(converted));
}

template <typename Integer>
[[nodiscard]] Integer ReadBigEndian(
    std::span<const std::byte> input, std::size_t offset) noexcept {
  Integer value{};
  std::memcpy(&value, input.data() + offset, sizeof(value));
  return wire::FromBigEndian(value);
}

[[nodiscard]] std::string FormatErrnoError(const char* operation, int err) {
  return std::string(operation) + ": " +
         std::system_category().message(err);
}

[[nodiscard]] bool IsValidSide(trading::Side side) noexcept {
  return side == trading::Side::kBuy || side == trading::Side::kSell;
}

[[nodiscard]] bool IsValidL2Frame(
    const trading::MarketFeedFrame& frame) noexcept {
  if (!IsValidSide(frame.side) || frame.price <= 0 ||
      frame.qty < 0 ||
      (frame.flags & static_cast<std::uint8_t>(
                         ~wire::kKnownMarketFlags)) != 0) {
    return false;
  }
  const bool deleted =
      (frame.flags & trading::kMarketFeedFlagDelete) != 0;
  return deleted == (frame.qty == 0);
}

[[nodiscard]] bool IsValidTradeFrame(
    const trading::MarketFeedFrame& frame) noexcept {
  return IsValidSide(frame.side) && frame.price > 0 &&
         frame.qty > 0 &&
         (frame.flags & static_cast<std::uint8_t>(
                            ~wire::kKnownMarketFlags)) == 0;
}

void AppendEncoded(std::vector<std::byte>* output,
                   const wire::EncodedFrame& frame) {
  output->insert(
      output->end(), frame.bytes.begin(),
      frame.bytes.begin() +
          static_cast<std::ptrdiff_t>(frame.size));
}

struct AtomicGatewayStats {
  std::atomic<std::uint64_t> published_incrementals{0};
  std::atomic<std::uint64_t> broadcast_frames{0};
  std::atomic<std::uint64_t> snapshot_requests{0};
  std::atomic<std::uint64_t> gap_fill_requests{0};
  std::atomic<std::uint64_t> gap_fill_frames{0};
  std::atomic<std::uint64_t> invalid_requests{0};
  std::atomic<std::uint64_t> unsupported_requests{0};
  std::atomic<std::uint64_t> invalid_source_frames{0};
  std::atomic<std::uint64_t> duplicate_source_frames{0};
  std::atomic<std::uint64_t> source_gaps{0};
  std::atomic<std::uint64_t> source_overruns{0};
  std::atomic<std::uint64_t> udp_send_failures{0};

  [[nodiscard]] MarketDataGatewayStats Snapshot() const noexcept {
    return {
        .published_incrementals =
            published_incrementals.load(std::memory_order_relaxed),
        .broadcast_frames =
            broadcast_frames.load(std::memory_order_relaxed),
        .snapshot_requests =
            snapshot_requests.load(std::memory_order_relaxed),
        .gap_fill_requests =
            gap_fill_requests.load(std::memory_order_relaxed),
        .gap_fill_frames =
            gap_fill_frames.load(std::memory_order_relaxed),
        .invalid_requests =
            invalid_requests.load(std::memory_order_relaxed),
        .unsupported_requests =
            unsupported_requests.load(std::memory_order_relaxed),
        .invalid_source_frames =
            invalid_source_frames.load(std::memory_order_relaxed),
        .duplicate_source_frames =
            duplicate_source_frames.load(std::memory_order_relaxed),
        .source_gaps =
            source_gaps.load(std::memory_order_relaxed),
        .source_overruns =
            source_overruns.load(std::memory_order_relaxed),
        .udp_send_failures =
            udp_send_failures.load(std::memory_order_relaxed),
    };
  }
};

struct BookLevel {
  trading::Qty qty{0};
  std::uint32_t order_count{0};
};

struct LocalBook {
  std::map<trading::Price, BookLevel, std::greater<>> bids;
  std::map<trading::Price, BookLevel, std::less<>> asks;
  std::uint64_t timestamp_ns{0};
  std::uint64_t snapshot_id{0};
};

struct StagedSnapshot {
  std::uint64_t snapshot_id{0};
  trading::SymbolId symbol_id{0};
  std::uint64_t timestamp_ns{0};
  std::vector<wire::SnapshotLevelMessage> levels;
};

struct HistoryEntry {
  trading::SeqNum sequence{0};
  wire::MarketDataMessage message;
};

struct Connection {
  te::net::TcpConnectionPtr conn;
  bool request_decoded{false};
};

}  // namespace

EncodedMarketDataRequest EncodeMarketDataRequest(
    const MarketDataRequest& request) {
  EncodedMarketDataRequest output{};
  WriteBigEndian(
      &output, 0, static_cast<std::uint32_t>(kMarketDataRequestMagic));
  output[4] = static_cast<std::byte>(kMarketDataRequestVersion);
  output[5] = static_cast<std::byte>(
      static_cast<std::uint8_t>(request.type));
  WriteBigEndian(
      &output, 8, static_cast<std::uint32_t>(request.symbol_id));
  WriteBigEndian(
      &output, 16, static_cast<std::uint64_t>(request.from_seq));
  WriteBigEndian(
      &output, 24, static_cast<std::uint64_t>(request.to_seq));
  return output;
}

bool DecodeMarketDataRequest(
    std::span<const std::byte> input,
    MarketDataRequest* request) noexcept {
  if (request == nullptr ||
      input.size() != kMarketDataRequestBytes) {
    return false;
  }
  if (ReadBigEndian<std::uint32_t>(input, 0) !=
          kMarketDataRequestMagic ||
      std::to_integer<std::uint8_t>(input[4]) !=
          kMarketDataRequestVersion ||
      ReadBigEndian<std::uint16_t>(input, 6) != 0 ||
      ReadBigEndian<std::uint32_t>(input, 12) != 0) {
    return false;
  }

  const auto type = static_cast<MarketDataRequestType>(
      std::to_integer<std::uint8_t>(input[5]));
  MarketDataRequest decoded{
      .type = type,
      .symbol_id = static_cast<trading::SymbolId>(
          ReadBigEndian<std::uint32_t>(input, 8)),
      .from_seq = static_cast<trading::SeqNum>(
          ReadBigEndian<std::uint64_t>(input, 16)),
      .to_seq = static_cast<trading::SeqNum>(
          ReadBigEndian<std::uint64_t>(input, 24)),
  };
  if (type == MarketDataRequestType::kSnapshot) {
    if (decoded.from_seq != 0 || decoded.to_seq != 0) {
      return false;
    }
  } else if (type == MarketDataRequestType::kGapFill) {
    if (decoded.from_seq == 0 ||
        decoded.to_seq < decoded.from_seq) {
      return false;
    }
  } else {
    return false;
  }
  *request = decoded;
  return true;
}

std::uint32_t ComputeSnapshotLevelsCrc32(
    std::span<const wire::SnapshotLevelMessage> levels) noexcept {
  // 只拼接业务负载，避免帧头序号和单帧校验和进入快照摘要。
  std::vector<std::byte> payloads;
  payloads.reserve(
      levels.size() * sizeof(wire::detail::SnapshotLevelWire));
  for (const wire::SnapshotLevelMessage& level : levels) {
    const wire::EncodeResult encoded =
        wire::EncodeMarketDataMessage(level, 0, 0);
    if (!encoded.ok()) {
      return 0;
    }
    payloads.insert(
        payloads.end(),
        encoded.frame.bytes.begin() +
            static_cast<std::ptrdiff_t>(wire::kWireHeaderBytes),
        encoded.frame.bytes.begin() +
            static_cast<std::ptrdiff_t>(encoded.frame.size));
  }
  return wire::ComputeCrc32(payloads);
}

class MarketDataGateway::Impl final {
 public:
  Impl(MarketDataGatewayConfig config,
       MarketFramePoller poller)
      : config_(std::move(config)),
        poller_(std::move(poller)) {
    if (!poller_) {
      throw std::invalid_argument("行情来源轮询器不能为空");
    }
    if (config_.history_capacity == 0 ||
        config_.max_connections == 0 ||
        config_.max_output_buffer_bytes == 0 ||
        config_.source_batch_size == 0 ||
        config_.multicast_ttl == 0) {
      throw std::invalid_argument("行情网关配置不能为零");
    }
  }

  ~Impl() {
    Stop();
    JoinIoThread();
  }

  [[nodiscard]] bool Start(std::string* error) {
    std::lock_guard lifecycle_lock(lifecycle_mutex_);
    if (started_.load(std::memory_order_acquire)) {
      if (error != nullptr) {
        *error = "行情网关已启动";
      }
      return false;
    }

    in_addr multicast_addr{};
    if (::inet_pton(AF_INET, config_.multicast_address.c_str(),
                    &multicast_addr) != 1 ||
        !IN_MULTICAST(ntohl(multicast_addr.s_addr))) {
      if (error != nullptr) {
        *error = "组播地址无效";
      }
      return false;
    }
    if (!config_.multicast_interface.empty()) {
      in_addr iface_addr{};
      if (::inet_pton(AF_INET, config_.multicast_interface.c_str(),
                      &iface_addr) != 1) {
        if (error != nullptr) {
          *error = FormatErrnoError("IP_MULTICAST_IF", EINVAL);
        }
        return false;
      }
    }
    if (!config_.tcp_bind_address.empty()) {
      in_addr bind_addr{};
      if (::inet_pton(AF_INET, config_.tcp_bind_address.c_str(),
                      &bind_addr) != 1) {
        if (error != nullptr) {
          *error = "TCP 监听地址无效";
        }
        return false;
      }
    }

    {
      std::lock_guard start_lock(start_mutex_);
      start_finished_ = false;
      start_ok_ = false;
      start_error_.clear();
    }
    {
      std::lock_guard state_lock(state_mutex_);
      run_requested_ = false;
      stopping_.store(false, std::memory_order_release);
    }
    {
      std::lock_guard done_lock(done_mutex_);
      done_ = false;
    }

    try {
      io_thread_ = std::thread([this]() { RunIoThread(); });
    } catch (const std::exception& ex) {
      if (error != nullptr) {
        *error = std::string("io_thread: ") + ex.what();
      }
      return false;
    }

    std::unique_lock start_lock(start_mutex_);
    start_cv_.wait(start_lock, [this]() { return start_finished_; });
    const bool ok = start_ok_;
    std::string start_error = std::move(start_error_);
    start_lock.unlock();

    if (!ok) {
      JoinIoThread();
      if (error != nullptr) {
        *error = std::move(start_error);
      }
      return false;
    }

    started_.store(true, std::memory_order_release);
    return true;
  }

  void Stop() noexcept {
    std::lock_guard lock(state_mutex_);
    stopping_.store(true, std::memory_order_release);
    if (loop_ != nullptr) {
      loop_->Quit();
    }
    run_cv_.notify_all();
  }

  void Run() noexcept {
    if (!started_.load(std::memory_order_acquire)) {
      return;
    }
    {
      std::lock_guard lock(state_mutex_);
      run_requested_ = true;
      run_cv_.notify_all();
    }
    {
      std::unique_lock lock(done_mutex_);
      done_cv_.wait(lock, [this]() { return done_; });
    }
    JoinIoThread();
  }

  [[nodiscard]] std::uint16_t tcp_port() const noexcept {
    return tcp_port_.load(std::memory_order_acquire);
  }

  [[nodiscard]] std::uint16_t multicast_port() const noexcept {
    return multicast_port_.load(std::memory_order_acquire);
  }

  [[nodiscard]] MarketDataGatewayStats Stats() const noexcept {
    return stats_.Snapshot();
  }

 private:
  void SignalStartFailure(std::string message) noexcept {
    {
      std::lock_guard lock(start_mutex_);
      start_ok_ = false;
      start_error_ = std::move(message);
      start_finished_ = true;
    }
    start_cv_.notify_all();
    {
      std::lock_guard lock(done_mutex_);
      done_ = true;
    }
    done_cv_.notify_all();
  }

  void RunIoThread() noexcept {
    std::unique_ptr<te::net::EventLoop> loop;
    std::unique_ptr<te::net::TcpServer> server;

    try {
      std::uint16_t multicast_port = config_.multicast_port;
      if (multicast_port == 0) {
        int saved_errno = 0;
        te::net::UdpSocket probe =
            te::net::UdpSocket::Create(AF_INET, &saved_errno);
        if (!probe.Valid()) {
          SignalStartFailure(
              FormatErrnoError("socket(UDP port probe)", saved_errno));
          return;
        }
        const te::net::InetAddress any_addr(0, false, false);
        if (!probe.Bind(any_addr, &saved_errno)) {
          SignalStartFailure(
              FormatErrnoError("allocate(UDP port)", saved_errno));
          return;
        }
        multicast_port = probe.LocalAddress().Port();
        if (multicast_port == 0) {
          SignalStartFailure("allocate(UDP port): local port is 0");
          return;
        }
      }

      multicast_endpoint_ = te::net::InetAddress(
          config_.multicast_address, multicast_port, false);
      if (!multicast_endpoint_.Valid()) {
        SignalStartFailure("组播地址无效");
        return;
      }

      int saved_errno = 0;
      udp_socket_ = te::net::UdpSocket::Create(AF_INET, &saved_errno);
      if (!udp_socket_.Valid()) {
        SignalStartFailure(
            FormatErrnoError("socket(AF_INET, SOCK_DGRAM)", saved_errno));
        return;
      }
      if (!udp_socket_.SetMulticastLoop(true) ||
          !udp_socket_.SetMulticastTtl(
              static_cast<int>(config_.multicast_ttl))) {
        const int err = errno;
        udp_socket_.Close();
        SignalStartFailure(
            FormatErrnoError("setsockopt(IP_MULTICAST)", err));
        return;
      }
      if (!config_.multicast_interface.empty()) {
        const te::net::InetAddress iface_addr(
            config_.multicast_interface, 0, false);
        if (!iface_addr.Valid() ||
            !udp_socket_.SetMulticastInterface(iface_addr)) {
          const int err = errno;
          udp_socket_.Close();
          SignalStartFailure(
              FormatErrnoError("IP_MULTICAST_IF", err));
          return;
        }
      }

      loop = std::make_unique<te::net::EventLoop>();
      const te::net::InetAddress listen_addr =
          config_.tcp_bind_address.empty()
              ? te::net::InetAddress(config_.tcp_port, false, false)
              : te::net::InetAddress(config_.tcp_bind_address,
                                     config_.tcp_port, false);
      server = std::make_unique<te::net::TcpServer>(
          loop.get(), listen_addr, "market_data_gateway");
      server->SetThreadNum(0);
      server->SetConnectionCallback(
          [this](const te::net::TcpConnectionPtr& conn) {
            OnConnection(conn);
          });
      server->SetMessageCallback(
          [this](const te::net::TcpConnectionPtr& conn,
                 te::net::Buffer* buffer, te::net::Timestamp) {
            OnMessage(conn, buffer);
          });

      if (!server->Start(&saved_errno)) {
        server.reset();
        udp_socket_.Close();
        loop.reset();
        SignalStartFailure(
            FormatErrnoError("bind/listen(TCP)", saved_errno));
        return;
      }

      tcp_port_.store(server->LocalAddress().Port(),
                      std::memory_order_release);
      multicast_port_.store(multicast_port,
                            std::memory_order_release);

      {
        std::lock_guard lock(state_mutex_);
        loop_ = loop.get();
        if (stopping_.load(std::memory_order_acquire)) {
          loop_->Quit();
        }
      }

      {
        std::lock_guard lock(start_mutex_);
        start_ok_ = true;
        start_finished_ = true;
      }
      start_cv_.notify_all();

      // 等待调用方进入 Run() 后再轮询行情源，避免在组播接收端就绪前发出首批帧。
      {
        std::unique_lock lock(state_mutex_);
        run_cv_.wait(lock, [this]() {
          return run_requested_ ||
                 stopping_.load(std::memory_order_acquire);
        });
      }

      const int idle_timeout_ms = static_cast<int>(
          std::min<std::uint32_t>(
              config_.poll_interval_ms,
              static_cast<std::uint32_t>(
                  std::numeric_limits<int>::max())));

      while (!stopping_.load(std::memory_order_acquire)) {
        const bool had_source_frames = PollSourceBatch();
        if (stopping_.load(std::memory_order_acquire)) {
          break;
        }
        loop->LoopOnce(had_source_frames ? 0 : idle_timeout_ms);
      }
    } catch (const std::exception& ex) {
      CleanupAfterException(loop, server,
                            std::string("te_net_init: ") + ex.what());
      return;
    } catch (...) {
      CleanupAfterException(loop, server,
                            "te_net_init: unknown exception");
      return;
    }

    // 在销毁 loop 和 server 前摘除跨线程可见指针，避免 Stop() UAF。
    {
      std::lock_guard lock(state_mutex_);
      loop_ = nullptr;
    }

    // 满足 te::net::TcpServer::~TcpServer() 的所属 loop 线程断言。
    server.reset();
    connections_.clear();
    udp_socket_.Close();
    loop.reset();

    {
      std::lock_guard lock(done_mutex_);
      done_ = true;
    }
    done_cv_.notify_all();
  }

  void CleanupAfterException(std::unique_ptr<te::net::EventLoop>& loop,
                             std::unique_ptr<te::net::TcpServer>& server,
                             std::string message) noexcept {
    stopping_.store(true, std::memory_order_release);
    {
      std::lock_guard lock(state_mutex_);
      loop_ = nullptr;
    }
    // 满足 te::net::TcpServer::~TcpServer() 的所属 loop 线程断言。
    server.reset();
    connections_.clear();
    udp_socket_.Close();
    loop.reset();

    bool notify_start = false;
    {
      std::lock_guard lock(start_mutex_);
      notify_start = !start_finished_;
    }
    if (notify_start) {
      SignalStartFailure(std::move(message));
      return;
    }
    {
      std::lock_guard lock(done_mutex_);
      done_ = true;
    }
    done_cv_.notify_all();
  }

  void JoinIoThread() noexcept {
    std::lock_guard lock(join_mutex_);
    if (!io_thread_.joinable()) {
      return;
    }
    if (io_thread_.get_id() == std::this_thread::get_id()) {
      return;
    }
    io_thread_.join();
  }

  [[nodiscard]] bool PollSourceBatch() {
    std::size_t processed = 0;
    while (processed < config_.source_batch_size &&
           !stopping_.load(std::memory_order_acquire)) {
      trading::MarketFeedFrame frame;
      const MarketFrameSourceStatus status = poller_(frame);
      if (status == MarketFrameSourceStatus::kEmpty) {
        break;
      }
      ++processed;
      if (status == MarketFrameSourceStatus::kOverrun) {
        stats_.source_overruns.fetch_add(
            1, std::memory_order_relaxed);
        InvalidateBooks();
        continue;
      }
      ProcessSourceFrame(frame);
    }
    return processed > 0;
  }

  void InvalidateBooks() {
    // 来源已经不可信，后续只允许完整来源快照重新建立盘口。
    books_.clear();
    staged_snapshot_.reset();
    has_source_sequence_ = false;
    source_faulted_ = true;
  }

  void ProcessSourceFrame(const trading::MarketFeedFrame& frame) {
    if (frame.feed_seq_num == 0) {
      stats_.invalid_source_frames.fetch_add(
          1, std::memory_order_relaxed);
      return;
    }
    if (has_source_sequence_) {
      if (frame.feed_seq_num <= last_source_sequence_) {
        stats_.duplicate_source_frames.fetch_add(
            1, std::memory_order_relaxed);
        return;
      }
      if (frame.feed_seq_num != last_source_sequence_ + 1) {
        stats_.source_gaps.fetch_add(
            1, std::memory_order_relaxed);
        InvalidateBooks();
      }
    }
    has_source_sequence_ = true;
    last_source_sequence_ = frame.feed_seq_num;

    switch (frame.frame_type) {
      case trading::MarketFeedFrameType::kSnapshotBegin: {
        StagedSnapshot snapshot;
        snapshot.snapshot_id = frame.snapshot_id;
        snapshot.symbol_id = frame.symbol_id;
        snapshot.timestamp_ns = frame.timestamp_ns;
        staged_snapshot_ = std::move(snapshot);
        return;
      }
      case trading::MarketFeedFrameType::kL2LevelUpdate:
        HandleL2Frame(frame);
        return;
      case trading::MarketFeedFrameType::kSnapshotEnd:
        CommitStagedSnapshot(frame);
        return;
      case trading::MarketFeedFrameType::kTrade:
        HandleTradeFrame(frame);
        return;
    }
    stats_.invalid_source_frames.fetch_add(
        1, std::memory_order_relaxed);
  }

  void HandleL2Frame(const trading::MarketFeedFrame& frame) {
    if (!IsValidL2Frame(frame)) {
      stats_.invalid_source_frames.fetch_add(
          1, std::memory_order_relaxed);
      return;
    }
    const bool in_snapshot =
        (frame.flags & trading::kMarketFeedFlagSnapshot) != 0;
    if (in_snapshot) {
      if (!staged_snapshot_.has_value() ||
          staged_snapshot_->snapshot_id != frame.snapshot_id ||
          staged_snapshot_->symbol_id != frame.symbol_id) {
        stats_.invalid_source_frames.fetch_add(
            1, std::memory_order_relaxed);
        return;
      }
      staged_snapshot_->timestamp_ns =
          std::max(staged_snapshot_->timestamp_ns,
                   frame.timestamp_ns);
      staged_snapshot_->levels.push_back({
          .timestamp_ns = frame.timestamp_ns,
          .snapshot_id = frame.snapshot_id,
          .price = frame.price,
          .qty = frame.qty,
          .symbol_id = frame.symbol_id,
          .order_count = 0,
          .side = frame.side,
          .flags = wire::kMarketSnapshotFlag,
      });
      return;
    }

    if (!source_faulted_ || books_.contains(frame.symbol_id)) {
      LocalBook& book = books_[frame.symbol_id];
      ApplyLevel(book, frame);
    }

    wire::LevelDeltaMessage message{
        .timestamp_ns = frame.timestamp_ns,
        .price = frame.price,
        .qty = frame.qty,
        .symbol_id = frame.symbol_id,
        .order_count = 0,
        .side = frame.side,
        .flags = static_cast<std::uint8_t>(
            frame.flags & trading::kMarketFeedFlagDelete),
    };
    PublishIncremental(std::move(message));
  }

  void CommitStagedSnapshot(const trading::MarketFeedFrame& frame) {
    if (!staged_snapshot_.has_value() ||
        staged_snapshot_->snapshot_id != frame.snapshot_id ||
        staged_snapshot_->symbol_id != frame.symbol_id) {
      stats_.invalid_source_frames.fetch_add(
          1, std::memory_order_relaxed);
      return;
    }

    LocalBook book;
    book.snapshot_id = frame.snapshot_id;
    book.timestamp_ns =
        std::max(staged_snapshot_->timestamp_ns,
                 frame.timestamp_ns);
    for (const wire::SnapshotLevelMessage& level :
         staged_snapshot_->levels) {
      if (level.qty == 0) {
        continue;
      }
      const BookLevel state{
          .qty = level.qty,
          .order_count = level.order_count,
      };
      if (level.side == trading::Side::kBuy) {
        book.bids[level.price] = state;
      } else {
        book.asks[level.price] = state;
      }
    }
    books_[frame.symbol_id] = std::move(book);
    staged_snapshot_.reset();
  }

  void HandleTradeFrame(const trading::MarketFeedFrame& frame) {
    if (!IsValidTradeFrame(frame)) {
      stats_.invalid_source_frames.fetch_add(
          1, std::memory_order_relaxed);
      return;
    }
    if ((frame.flags & trading::kMarketFeedFlagSnapshot) != 0) {
      stats_.invalid_source_frames.fetch_add(
          1, std::memory_order_relaxed);
      return;
    }
    wire::TradeMessage message{
        .timestamp_ns = frame.timestamp_ns,
        .trade_id = 0,
        .price = frame.price,
        .qty = frame.qty,
        .symbol_id = frame.symbol_id,
        .side = frame.side,
        .flags = static_cast<std::uint8_t>(
            frame.flags & wire::kKnownMarketFlags),
    };
    PublishIncremental(std::move(message));
  }

  static void ApplyLevel(LocalBook& book,
                         const trading::MarketFeedFrame& frame) {
    // 数量归零表示删除价位，其余更新直接覆盖该价位的聚合数量。
    if (frame.qty == 0) {
      if (frame.side == trading::Side::kBuy) {
        book.bids.erase(frame.price);
      } else {
        book.asks.erase(frame.price);
      }
    } else {
      if (frame.side == trading::Side::kBuy) {
        book.bids[frame.price] = {
            .qty = frame.qty,
            .order_count = 0,
        };
      } else {
        book.asks[frame.price] = {
            .qty = frame.qty,
            .order_count = 0,
        };
      }
    }
    book.timestamp_ns =
        std::max(book.timestamp_ns, frame.timestamp_ns);
  }

  template <typename Message>
  void PublishIncremental(Message message) {
    if (last_external_sequence_ ==
        std::numeric_limits<trading::SeqNum>::max()) {
      stats_.unsupported_requests.fetch_add(
          1, std::memory_order_relaxed);
      return;
    }
    const trading::SeqNum sequence = ++last_external_sequence_;
    const wire::EncodeResult encoded =
        wire::EncodeMarketDataMessage(message, sequence);
    if (!encoded.ok()) {
      stats_.unsupported_requests.fetch_add(
          1, std::memory_order_relaxed);
      return;
    }

    history_[sequence] = HistoryEntry{
        .sequence = sequence,
        .message = std::move(message),
    };
    // 历史只保留最近窗口，发送失败时仍可由后续 TCP 补包恢复。
    while (history_.size() > config_.history_capacity) {
      history_.erase(history_.begin());
    }
    stats_.published_incrementals.fetch_add(
        1, std::memory_order_relaxed);

    int saved_errno = 0;
    const ssize_t sent = udp_socket_.SendTo(
        encoded.frame.bytes.data(), encoded.frame.size,
        multicast_endpoint_, &saved_errno,
        MSG_DONTWAIT | MSG_NOSIGNAL);
    if (sent == static_cast<ssize_t>(encoded.frame.size)) {
      stats_.broadcast_frames.fetch_add(
          1, std::memory_order_relaxed);
    } else {
      stats_.udp_send_failures.fetch_add(
          1, std::memory_order_relaxed);
    }
  }

  void OnConnection(const te::net::TcpConnectionPtr& conn) noexcept {
    if (conn->Connected()) {
      if (connections_.size() >= config_.max_connections) {
        conn->ForceClose();
        return;
      }
      conn->SetTcpNoDelay(true);
      connections_.emplace(
          conn.get(), Connection{.conn = conn, .request_decoded = false});
      return;
    }
    connections_.erase(conn.get());
  }

  void OnMessage(const te::net::TcpConnectionPtr& conn,
                 te::net::Buffer* buffer) noexcept {
    te::net::TcpConnection* const raw_conn = conn.get();
    const auto it = connections_.find(raw_conn);
    if (it == connections_.end()) {
      return;
    }
    if (it->second.request_decoded) {
      CloseConnection(raw_conn);
      return;
    }

    // 固定 32 字节请求在凑满前不解码，半包保留到下一次可读事件。
    if (buffer->ReadableBytes() < kMarketDataRequestBytes) {
      return;
    }

    const std::span<const std::byte> request_bytes(
        reinterpret_cast<const std::byte*>(buffer->Peek()),
        kMarketDataRequestBytes);
    MarketDataRequest request;
    const bool valid_request =
        DecodeMarketDataRequest(request_bytes, &request);
    buffer->RetrieveAll();
    it->second.request_decoded = true;

    if (!valid_request) {
      stats_.invalid_requests.fetch_add(
          1, std::memory_order_relaxed);
      CloseConnection(raw_conn);
      return;
    }

    std::vector<std::byte> response;
    if (request.type == MarketDataRequestType::kSnapshot) {
      stats_.snapshot_requests.fetch_add(
          1, std::memory_order_relaxed);
      if (!AppendSnapshotResponse(request, &response)) {
        stats_.unsupported_requests.fetch_add(
            1, std::memory_order_relaxed);
        CloseConnection(raw_conn);
        return;
      }
    } else {
      stats_.gap_fill_requests.fetch_add(
          1, std::memory_order_relaxed);
      if (!AppendGapFillResponse(request, &response)) {
        stats_.unsupported_requests.fetch_add(
            1, std::memory_order_relaxed);
        CloseConnection(raw_conn);
        return;
      }
    }

    if (response.empty()) {
      CloseConnection(raw_conn);
      return;
    }

    const std::size_t pending = conn->OutputBuffer()->ReadableBytes();
    if (pending > config_.max_output_buffer_bytes ||
        response.size() > config_.max_output_buffer_bytes - pending) {
      stats_.unsupported_requests.fetch_add(
          1, std::memory_order_relaxed);
      CloseConnection(raw_conn);
      return;
    }

    conn->Send(response.data(), response.size());
    conn->Shutdown();
    // 兜底回收只读不关的半开连接，避免 max_connections 槽位永久泄漏。
    conn->ForceCloseWithDelay(1.0);
  }

  void CloseConnection(te::net::TcpConnection* raw_conn) noexcept {
    const auto it = connections_.find(raw_conn);
    if (it == connections_.end()) {
      return;
    }
    te::net::TcpConnectionPtr conn = std::move(it->second.conn);
    connections_.erase(it);
    if (conn) {
      conn->ForceClose();
    }
  }

  [[nodiscard]] bool AppendSnapshotResponse(
      const MarketDataRequest& request,
      std::vector<std::byte>* output) {
    // 事件循环单线程生成完整快照，档位和 last_incremental_sequence 对应同一水位。
    const auto book = books_.find(request.symbol_id);
    if (source_faulted_ && book == books_.end()) {
      return false;
    }

    std::vector<wire::SnapshotLevelMessage> levels;
    if (book != books_.end()) {
      const LocalBook& current = book->second;
      std::size_t bid_count = 0;
      for (const auto& [price, level] : current.bids) {
        if (bid_count++ == kSnapshotDepth) {
          break;
        }
        levels.push_back({
            .timestamp_ns = current.timestamp_ns,
            .snapshot_id = 0,
            .price = price,
            .qty = level.qty,
            .symbol_id = request.symbol_id,
            .order_count = level.order_count,
            .side = trading::Side::kBuy,
            .flags = wire::kMarketSnapshotFlag,
        });
      }
      std::size_t ask_count = 0;
      for (const auto& [price, level] : current.asks) {
        if (ask_count++ == kSnapshotDepth) {
          break;
        }
        levels.push_back({
            .timestamp_ns = current.timestamp_ns,
            .snapshot_id = 0,
            .price = price,
            .qty = level.qty,
            .symbol_id = request.symbol_id,
            .order_count = level.order_count,
            .side = trading::Side::kSell,
            .flags = wire::kMarketSnapshotFlag,
        });
      }
    }

    const std::uint64_t snapshot_id = next_snapshot_id_++;
    for (wire::SnapshotLevelMessage& level : levels) {
      level.snapshot_id = snapshot_id;
    }
    const std::uint64_t timestamp_ns =
        book == books_.end() ? 0 : book->second.timestamp_ns;

    std::vector<wire::EncodedFrame> encoded;
    encoded.reserve(levels.size() + 2);
    const wire::EncodeResult begin = wire::EncodeMarketDataMessage(
        wire::SnapshotBeginMessage{
            .timestamp_ns = timestamp_ns,
            .snapshot_id = snapshot_id,
            .last_incremental_sequence = last_external_sequence_,
            .symbol_id = request.symbol_id,
            .total_levels = static_cast<std::uint32_t>(levels.size()),
        },
        last_external_sequence_);
    if (!begin.ok()) {
      return false;
    }
    encoded.push_back(begin.frame);
    for (const wire::SnapshotLevelMessage& level : levels) {
      const wire::EncodeResult result =
          wire::EncodeMarketDataMessage(level, last_external_sequence_);
      if (!result.ok()) {
        return false;
      }
      encoded.push_back(result.frame);
    }
    const wire::EncodeResult end = wire::EncodeMarketDataMessage(
        wire::SnapshotEndMessage{
            .timestamp_ns = timestamp_ns,
            .snapshot_id = snapshot_id,
            .symbol_id = request.symbol_id,
            .level_count = static_cast<std::uint32_t>(levels.size()),
            .levels_crc32 = ComputeSnapshotLevelsCrc32(levels),
        },
        last_external_sequence_);
    if (!end.ok()) {
      return false;
    }
    encoded.push_back(end.frame);

    std::size_t total_size = 0;
    for (const wire::EncodedFrame& frame : encoded) {
      total_size += frame.size;
    }
    if (total_size > config_.max_output_buffer_bytes) {
      return false;
    }
    output->reserve(total_size);
    for (const wire::EncodedFrame& frame : encoded) {
      AppendEncoded(output, frame);
    }
    return true;
  }

  [[nodiscard]] bool AppendGapFillResponse(
      const MarketDataRequest& request,
      std::vector<std::byte>* output) {
    std::vector<wire::EncodedFrame> encoded;
    auto entry = history_.lower_bound(request.from_seq);
    while (entry != history_.end() &&
           entry->first <= request.to_seq) {
      const wire::EncodeResult frame =
          wire::EncodeMarketDataMessage(
              entry->second.message, entry->first);
      if (!frame.ok()) {
        return false;
      }
      encoded.push_back(frame.frame);
      ++entry;
    }

    std::size_t total_size = 0;
    for (const wire::EncodedFrame& frame : encoded) {
      total_size += frame.size;
    }
    if (total_size > config_.max_output_buffer_bytes) {
      return false;
    }
    output->reserve(total_size);
    for (const wire::EncodedFrame& frame : encoded) {
      AppendEncoded(output, frame);
    }
    stats_.gap_fill_frames.fetch_add(
        encoded.size(), std::memory_order_relaxed);
    return true;
  }

  MarketDataGatewayConfig config_;
  MarketFramePoller poller_;
  AtomicGatewayStats stats_;

  std::atomic<std::uint16_t> tcp_port_{0};
  std::atomic<std::uint16_t> multicast_port_{0};
  std::atomic<bool> started_{false};
  std::atomic<bool> stopping_{false};

  std::mutex lifecycle_mutex_;
  std::mutex join_mutex_;
  std::thread io_thread_;

  std::mutex start_mutex_;
  std::condition_variable start_cv_;
  bool start_finished_{false};
  bool start_ok_{false};
  std::string start_error_;

  std::mutex done_mutex_;
  std::condition_variable done_cv_;
  bool done_{false};

  std::mutex state_mutex_;
  std::condition_variable run_cv_;
  te::net::EventLoop* loop_{nullptr};
  bool run_requested_{false};

  // 以下状态仅在 IO 线程访问。
  te::net::UdpSocket udp_socket_;
  te::net::InetAddress multicast_endpoint_;
  std::map<trading::SeqNum, HistoryEntry> history_;
  std::unordered_map<trading::SymbolId, LocalBook> books_;
  std::optional<StagedSnapshot> staged_snapshot_;
  std::unordered_map<te::net::TcpConnection*, Connection> connections_;
  trading::SeqNum last_source_sequence_{0};
  trading::SeqNum last_external_sequence_{0};
  std::uint64_t next_snapshot_id_{1};
  bool has_source_sequence_{false};
  bool source_faulted_{false};
};

MarketDataGateway::MarketDataGateway(
    MarketDataGatewayConfig config,
    MarketFramePoller poller)
    : impl_(std::make_unique<Impl>(
          std::move(config), std::move(poller))) {}

MarketDataGateway::~MarketDataGateway() = default;

bool MarketDataGateway::Start(std::string* error) {
  return impl_->Start(error);
}

void MarketDataGateway::Stop() noexcept {
  impl_->Stop();
}

void MarketDataGateway::Run() noexcept {
  impl_->Run();
}

std::uint16_t MarketDataGateway::tcp_port() const noexcept {
  return impl_->tcp_port();
}

std::uint16_t MarketDataGateway::multicast_port() const noexcept {
  return impl_->multicast_port();
}

MarketDataGatewayStats MarketDataGateway::stats() const noexcept {
  return impl_->Stats();
}

}  // namespace gateway::market
