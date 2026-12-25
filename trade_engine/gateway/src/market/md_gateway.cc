#include "gateway/market/md_gateway.h"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace gateway::market {

namespace {

inline constexpr std::uint32_t kMarketDataRequestMagic = 0x4D445131U;
inline constexpr std::uint8_t kMarketDataRequestVersion = 1;
inline constexpr std::size_t kSnapshotDepth = 10;
inline constexpr int kMaxEpollEvents = 64;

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

void SetError(std::string* error, const char* operation) {
  if (error != nullptr) {
    *error = std::string(operation) + ": " + std::strerror(errno);
  }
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

void UpdateEpollInterest(int epoll_fd, int fd, std::uint32_t events) {
  epoll_event event{};
  event.events = events;
  event.data.fd = fd;
  static_cast<void>(
      ::epoll_ctl(epoll_fd, EPOLL_CTL_MOD, fd, &event));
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
  std::map<trading::Price, BookLevel, std::greater<>>
      bids;
  std::map<trading::Price, BookLevel, std::less<>>
      asks;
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
  std::array<std::byte, kMarketDataRequestBytes> input{};
  std::size_t input_size{0};
  bool request_decoded{false};
  std::vector<std::byte> output;
  std::size_t output_offset{0};
  bool close_after_write{true};
};

[[nodiscard]] std::uint32_t EncodeIpv4(
    const std::string& text, in_addr* output,
    bool allow_any) {
  if (text.empty() && allow_any) {
    output->s_addr = htonl(INADDR_ANY);
    return 0;
  }
  if (::inet_pton(AF_INET, text.c_str(), output) != 1) {
    return EINVAL;
  }
  return 0;
}

}  // namespace

EncodedMarketDataRequest EncodeMarketDataRequest(
    const MarketDataRequest& request) {
  EncodedMarketDataRequest output{};
  WriteBigEndian(
      &output, 0, static_cast<std::uint32_t>(
                      kMarketDataRequestMagic));
  output[4] = static_cast<std::byte>(
      kMarketDataRequestVersion);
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
      levels.size() * (sizeof(wire::detail::SnapshotLevelWire)));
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
    CloseDescriptors();
  }

  [[nodiscard]] bool Start(std::string* error) {
    if (started_) {
      if (error != nullptr) {
        *error = "行情网关已启动";
      }
      return false;
    }

    sockaddr_in multicast_endpoint{};
    if (::inet_pton(AF_INET, config_.multicast_address.c_str(),
                    &multicast_endpoint.sin_addr) != 1 ||
        !IN_MULTICAST(ntohl(multicast_endpoint.sin_addr.s_addr))) {
      if (error != nullptr) {
        *error = "组播地址无效";
      }
      return false;
    }
    multicast_endpoint.sin_family = AF_INET;
    multicast_port_ = config_.multicast_port;
    if (multicast_port_ == 0) {
      const int probe_fd =
          ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
      if (probe_fd < 0) {
        SetError(error, "socket(UDP port probe)");
        return false;
      }
      sockaddr_in probe_endpoint{};
      probe_endpoint.sin_family = AF_INET;
      probe_endpoint.sin_addr.s_addr = htonl(INADDR_ANY);
      probe_endpoint.sin_port = 0;
      socklen_t probe_length = sizeof(probe_endpoint);
      const bool allocated =
          ::bind(
              probe_fd,
              reinterpret_cast<const sockaddr*>(&probe_endpoint),
              sizeof(probe_endpoint)) == 0 &&
          ::getsockname(
              probe_fd,
              reinterpret_cast<sockaddr*>(&probe_endpoint),
              &probe_length) == 0;
      if (!allocated) {
        SetError(error, "allocate(UDP port)");
        ::close(probe_fd);
        return false;
      }
      multicast_port_ = ntohs(probe_endpoint.sin_port);
      ::close(probe_fd);
    }
    multicast_endpoint.sin_port = htons(multicast_port_);
    multicast_endpoint_ = multicast_endpoint;

    epoll_fd_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd_ < 0) {
      SetError(error, "epoll_create1");
      return false;
    }
    wake_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wake_fd_ < 0) {
      SetError(error, "eventfd");
      CloseDescriptors();
      return false;
    }

    udp_fd_ = ::socket(
        AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (udp_fd_ < 0) {
      SetError(error, "socket(AF_INET, SOCK_DGRAM)");
      CloseDescriptors();
      return false;
    }
    const int loop = 1;
    const int ttl = config_.multicast_ttl;
    if (::setsockopt(udp_fd_, IPPROTO_IP, IP_MULTICAST_LOOP,
                     &loop, sizeof(loop)) < 0 ||
        ::setsockopt(udp_fd_, IPPROTO_IP, IP_MULTICAST_TTL,
                     &ttl, sizeof(ttl)) < 0) {
      SetError(error, "setsockopt(IP_MULTICAST)");
      CloseDescriptors();
      return false;
    }
    if (!config_.multicast_interface.empty()) {
      in_addr interface_address{};
      if (EncodeIpv4(config_.multicast_interface,
                     &interface_address, false) != 0 ||
          ::setsockopt(udp_fd_, IPPROTO_IP, IP_MULTICAST_IF,
                       &interface_address,
                       sizeof(interface_address)) < 0) {
        SetError(error, "IP_MULTICAST_IF");
        CloseDescriptors();
        return false;
      }
    }

    listen_fd_ = ::socket(
        AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listen_fd_ < 0) {
      SetError(error, "socket(AF_INET, SOCK_STREAM)");
      CloseDescriptors();
      return false;
    }
    const int reuse = 1;
    static_cast<void>(
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR,
                     &reuse, sizeof(reuse)));
    sockaddr_in listen_endpoint{};
    listen_endpoint.sin_family = AF_INET;
    listen_endpoint.sin_port = htons(config_.tcp_port);
    if (EncodeIpv4(config_.tcp_bind_address,
                   &listen_endpoint.sin_addr, true) != 0) {
      if (error != nullptr) {
        *error = "TCP 监听地址无效";
      }
      CloseDescriptors();
      return false;
    }
    if (::bind(listen_fd_,
               reinterpret_cast<const sockaddr*>(&listen_endpoint),
               sizeof(listen_endpoint)) < 0 ||
        ::listen(listen_fd_, 128) < 0) {
      SetError(error, "bind/listen(TCP)");
      CloseDescriptors();
      return false;
    }
    socklen_t listen_length = sizeof(listen_endpoint);
    if (::getsockname(
            listen_fd_,
            reinterpret_cast<sockaddr*>(&listen_endpoint),
            &listen_length) < 0) {
      SetError(error, "getsockname(TCP)");
      CloseDescriptors();
      return false;
    }
    tcp_port_ = ntohs(listen_endpoint.sin_port);

    if (!AddEpollFd(listen_fd_, EPOLLIN) ||
        !AddEpollFd(wake_fd_, EPOLLIN)) {
      SetError(error, "epoll_ctl");
      CloseDescriptors();
      return false;
    }
    stopping_.store(false, std::memory_order_release);
    started_ = true;
    return true;
  }

  void Stop() noexcept {
    stopping_.store(true, std::memory_order_release);
    if (wake_fd_ >= 0) {
      const std::uint64_t value = 1;
      const ssize_t ignored =
          ::write(wake_fd_, &value, sizeof(value));
      static_cast<void>(ignored);
    }
  }

  void Run() noexcept {
    if (!started_) {
      return;
    }
    try {
      while (!stopping_.load(std::memory_order_acquire)) {
        const bool had_source_frames = PollSourceBatch();
        std::array<epoll_event, kMaxEpollEvents> events{};
        const int timeout = had_source_frames
                                ? 0
                                : static_cast<int>(
                                      config_.poll_interval_ms);
        const int ready = ::epoll_wait(
            epoll_fd_, events.data(), kMaxEpollEvents, timeout);
        if (ready < 0) {
          if (errno == EINTR) {
            continue;
          }
          stopping_.store(true, std::memory_order_release);
          break;
        }
        for (int index = 0; index < ready; ++index) {
          HandleEpollEvent(events[static_cast<std::size_t>(index)]);
          if (stopping_.load(std::memory_order_acquire)) {
            break;
          }
        }
      }
    } catch (...) {
      stopping_.store(true, std::memory_order_release);
    }
  }

  [[nodiscard]] std::uint16_t tcp_port() const noexcept {
    return tcp_port_;
  }

  [[nodiscard]] std::uint16_t multicast_port() const noexcept {
    return multicast_port_;
  }

  [[nodiscard]] MarketDataGatewayStats Stats() const noexcept {
    return stats_.Snapshot();
  }

 private:
  [[nodiscard]] bool AddEpollFd(int fd, std::uint32_t events) {
    epoll_event event{};
    event.events = events;
    event.data.fd = fd;
    return ::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &event) == 0;
  }

  [[nodiscard]] bool PollSourceBatch() {
    std::size_t processed = 0;
    while (processed < config_.source_batch_size &&
           !stopping_.load(std::memory_order_acquire)) {
      trading::MarketFeedFrame frame;
      const MarketFrameSourceStatus status =
          poller_(frame);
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

  void ProcessSourceFrame(
      const trading::MarketFeedFrame& frame) {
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

  void HandleL2Frame(
      const trading::MarketFeedFrame& frame) {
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

  void CommitStagedSnapshot(
      const trading::MarketFeedFrame& frame) {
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

  void HandleTradeFrame(
      const trading::MarketFeedFrame& frame) {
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
    const trading::SeqNum sequence =
        ++last_external_sequence_;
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

    const ssize_t sent = ::sendto(
        udp_fd_, encoded.frame.bytes.data(), encoded.frame.size,
        MSG_DONTWAIT | MSG_NOSIGNAL,
        reinterpret_cast<const sockaddr*>(&multicast_endpoint_),
        sizeof(multicast_endpoint_));
    if (sent == static_cast<ssize_t>(encoded.frame.size)) {
      stats_.broadcast_frames.fetch_add(
          1, std::memory_order_relaxed);
    } else {
      stats_.udp_send_failures.fetch_add(
          1, std::memory_order_relaxed);
    }
  }

  void HandleEpollEvent(const epoll_event& event) {
    const int fd = event.data.fd;
    if (fd == wake_fd_) {
      std::uint64_t value = 0;
      while (::read(wake_fd_, &value, sizeof(value)) > 0) {
      }
      return;
    }
    if (fd == listen_fd_) {
      AcceptConnections();
      return;
    }
    const auto connection = connections_.find(fd);
    if (connection == connections_.end()) {
      return;
    }
    if ((event.events & EPOLLERR) != 0 ||
        (event.events & EPOLLHUP) != 0) {
      CloseConnection(fd);
      return;
    }
    if (!connection->second->request_decoded &&
        (event.events & EPOLLIN) != 0 &&
        !ReadRequest(fd, connection->second.get())) {
      CloseConnection(fd);
      return;
    }
    if ((event.events & EPOLLOUT) != 0 &&
        !FlushResponse(fd, connection->second.get())) {
      CloseConnection(fd);
    }
  }

  void AcceptConnections() {
    while (true) {
      const int fd = ::accept4(
          listen_fd_, nullptr, nullptr,
          SOCK_NONBLOCK | SOCK_CLOEXEC);
      if (fd < 0) {
        if (errno == EINTR) {
          continue;
        }
        return;
      }
      if (connections_.size() >= config_.max_connections) {
        ::close(fd);
        continue;
      }
      if (!AddEpollFd(fd, EPOLLIN)) {
        ::close(fd);
        continue;
      }
      connections_.emplace(fd, std::make_unique<Connection>());
    }
  }

  [[nodiscard]] bool ReadRequest(int fd, Connection* connection) {
    // 固定请求在凑满 32 字节前不解码，半包保留到下一次可读事件。
    while (connection->input_size < kMarketDataRequestBytes) {
      const ssize_t received = ::recv(
          fd,
          connection->input.data() + connection->input_size,
          kMarketDataRequestBytes - connection->input_size, 0);
      if (received > 0) {
        connection->input_size +=
            static_cast<std::size_t>(received);
        continue;
      }
      if (received == 0) {
        return false;
      }
      if (errno == EINTR) {
        continue;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        return true;
      }
      return false;
    }

    connection->request_decoded = true;
    MarketDataRequest request;
    if (!DecodeMarketDataRequest(connection->input, &request)) {
      stats_.invalid_requests.fetch_add(
          1, std::memory_order_relaxed);
      return false;
    }
    if (request.type == MarketDataRequestType::kSnapshot) {
      stats_.snapshot_requests.fetch_add(
          1, std::memory_order_relaxed);
      if (!AppendSnapshotResponse(request, &connection->output)) {
        stats_.unsupported_requests.fetch_add(
            1, std::memory_order_relaxed);
        return false;
      }
    } else {
      stats_.gap_fill_requests.fetch_add(
          1, std::memory_order_relaxed);
      if (!AppendGapFillResponse(request, &connection->output)) {
        stats_.unsupported_requests.fetch_add(
            1, std::memory_order_relaxed);
        return false;
      }
    }

    if (connection->output.empty()) {
      return false;
    }
    UpdateEpollInterest(epoll_fd_, fd, EPOLLOUT);
    return true;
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
            .last_incremental_sequence =
                last_external_sequence_,
            .symbol_id = request.symbol_id,
            .total_levels =
                static_cast<std::uint32_t>(levels.size()),
        },
        last_external_sequence_);
    if (!begin.ok()) {
      return false;
    }
    encoded.push_back(begin.frame);
    for (const wire::SnapshotLevelMessage& level : levels) {
      const wire::EncodeResult result =
          wire::EncodeMarketDataMessage(
              level, last_external_sequence_);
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
            .level_count =
                static_cast<std::uint32_t>(levels.size()),
            .levels_crc32 =
                ComputeSnapshotLevelsCrc32(levels),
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

  [[nodiscard]] bool FlushResponse(int fd,
                                   Connection* connection) {
    // 响应写完后通知调用方关闭；短写后保留剩余数据继续等待 EPOLLOUT。
    while (connection->output_offset <
           connection->output.size()) {
      const ssize_t sent = ::send(
          fd,
          connection->output.data() +
              connection->output_offset,
          connection->output.size() -
              connection->output_offset,
          MSG_NOSIGNAL);
      if (sent > 0) {
        connection->output_offset +=
            static_cast<std::size_t>(sent);
        continue;
      }
      if (sent < 0 && errno == EINTR) {
        continue;
      }
      if (sent < 0 &&
          (errno == EAGAIN || errno == EWOULDBLOCK)) {
        return true;
      }
      return false;
    }
    if (connection->close_after_write) {
      static_cast<void>(connection);
      return false;
    }
    return true;
  }

  void CloseConnection(int fd) {
    const auto connection = connections_.find(fd);
    if (connection == connections_.end()) {
      return;
    }
    static_cast<void>(
        ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr));
    ::close(fd);
    connections_.erase(connection);
  }

  void CloseDescriptors() noexcept {
    for (const auto& [fd, connection] : connections_) {
      static_cast<void>(connection);
      ::close(fd);
    }
    connections_.clear();
    if (listen_fd_ >= 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
    }
    if (udp_fd_ >= 0) {
      ::close(udp_fd_);
      udp_fd_ = -1;
    }
    if (wake_fd_ >= 0) {
      ::close(wake_fd_);
      wake_fd_ = -1;
    }
    if (epoll_fd_ >= 0) {
      ::close(epoll_fd_);
      epoll_fd_ = -1;
    }
    started_ = false;
  }

  MarketDataGatewayConfig config_;
  MarketFramePoller poller_;
  AtomicGatewayStats stats_;
  std::map<trading::SeqNum, HistoryEntry> history_;
  std::unordered_map<trading::SymbolId, LocalBook> books_;
  std::optional<StagedSnapshot> staged_snapshot_;
  std::unordered_map<int, std::unique_ptr<Connection>>
      connections_;

  sockaddr_in multicast_endpoint_{};
  trading::SeqNum last_source_sequence_{0};
  trading::SeqNum last_external_sequence_{0};
  std::uint64_t next_snapshot_id_{1};
  std::uint16_t tcp_port_{0};
  std::uint16_t multicast_port_{0};
  int epoll_fd_{-1};
  int wake_fd_{-1};
  int udp_fd_{-1};
  int listen_fd_{-1};
  bool started_{false};
  bool has_source_sequence_{false};
  bool source_faulted_{false};
  std::atomic<bool> stopping_{false};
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
