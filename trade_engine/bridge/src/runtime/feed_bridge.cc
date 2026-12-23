#include "tradebridge/runtime/feed_bridge.h"

#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <span>
#include <stop_token>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include "feedhub/protocol/decoder.h"
#include "feedhub/protocol/wire_format.h"

namespace tradebridge {
namespace {

constexpr std::uint16_t kUdpEndMagic = 0x4649;
constexpr std::size_t kTcpReceiveChunkSize = 37;

[[nodiscard]] sockaddr_in LoopbackAddress(std::uint16_t port) {
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  return address;
}

void CloseFd(int& fd) noexcept {
  if (fd >= 0) {
    close(fd);
    fd = -1;
  }
}

void SetTcpNoDelay(int fd) noexcept {
  const int enabled = 1;
  static_cast<void>(setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enabled,
                               sizeof(enabled)));
}

[[nodiscard]] feedhub::RawTickWire EncodeFrame(
    const trading::MarketFeedFrame& frame) {
  const std::uint8_t reserved = static_cast<std::uint8_t>(
      (frame.side == trading::Side::kSell ? 0x01U : 0U) |
      static_cast<std::uint8_t>(frame.flags << 1U));
  return {
      .magic = feedhub::ToBigEndian(feedhub::kRawTickMagic),
      .msg_type = static_cast<std::uint8_t>(
          static_cast<std::uint8_t>(frame.frame_type) + 1U),
      .reserved = reserved,
      .symbol_id = feedhub::ToBigEndian(frame.symbol_id),
      .seq_num = feedhub::ToBigEndian(frame.feed_seq_num),
      .timestamp_ns = feedhub::ToBigEndian(frame.timestamp_ns),
      .price = feedhub::ToBigEndian(frame.price),
      .qty = feedhub::ToBigEndian(frame.qty),
  };
}

[[nodiscard]] bool DecodeFrame(const feedhub::RawTickWire& wire,
                               trading::MarketFeedFrame& frame) {
  if (wire.msg_type < 1 || wire.msg_type > 4) {
    return false;
  }
  frame = {
      .feed_seq_num = wire.seq_num,
      .timestamp_ns = wire.timestamp_ns,
      .price = wire.price,
      .qty = wire.qty,
      .snapshot_id = 0,
      .symbol_id = wire.symbol_id,
      .frame_type = static_cast<trading::MarketFeedFrameType>(
          wire.msg_type - 1U),
      .side = (wire.reserved & 0x01U) != 0 ? trading::Side::kSell
                                           : trading::Side::kBuy,
      .flags = static_cast<std::uint8_t>((wire.reserved >> 1U) & 0x03U),
      .reserved = 0,
  };
  return true;
}

}  // namespace

struct FeedBridge::Impl {
  Impl(FeedBus& output, FeedBridgeOptions options)
      : output_(output), options_(options) {}

  ~Impl() { Close(); }

  bool Start() {
    std::lock_guard lock(lifecycle_mutex_);
    if (started_) {
      return false;
    }
    closed_.store(false, std::memory_order_release);

    if (options_.mode == FeedBridgeMode::kInProcess) {
      started_ = true;
      return true;
    }
    if (options_.mode == FeedBridgeMode::kLoopbackTcp) {
      if (!StartTcp()) {
        return false;
      }
    } else {
      if (!StartUdp()) {
        return false;
      }
    }
    started_ = true;
    return true;
  }

  void Close() {
    std::lock_guard lock(lifecycle_mutex_);
    if (!started_) {
      return;
    }

    if (options_.mode == FeedBridgeMode::kLoopbackTcp) {
      if (send_fd_ >= 0) {
        static_cast<void>(shutdown(send_fd_, SHUT_WR));
      }
      if (receiver_thread_.joinable()) {
        receiver_thread_.join();
      }
    } else if (options_.mode == FeedBridgeMode::kLoopbackUdp) {
      SendUdpEndMarker();
      if (receiver_thread_.joinable()) {
        receiver_thread_.join();
      }
    }

    CloseFd(send_fd_);
    CloseFd(receive_fd_);
    closed_.store(true, std::memory_order_release);
    started_ = false;
  }

  void Publish(const trading::MarketFeedFrame& frame) {
    if (closed_.load(std::memory_order_acquire)) {
      send_failures_.fetch_add(1, std::memory_order_relaxed);
      NotifyBackpressure();
      return;
    }

    // 进程内模式保留引用语义，不编码、不复制到中间入口队列。
    if (options_.mode == FeedBridgeMode::kInProcess) {
      output_.Publish(frame);
      published_frames_.fetch_add(1, std::memory_order_relaxed);
      NotifyEvent();
      return;
    }

    // 回环协议沿用 FeedHub 的定长行情格式，只能承载当前 Egress 帧字段。
    if (frame.snapshot_id != 0) {
      unsupported_frames_.fetch_add(1, std::memory_order_relaxed);
      NotifyBackpressure();
      return;
    }
    const feedhub::RawTickWire wire = EncodeFrame(frame);
    const auto bytes = std::as_bytes(std::span{&wire, 1});
    if (options_.mode == FeedBridgeMode::kLoopbackTcp) {
      if (!SendAll(bytes)) {
        return;
      }
    } else if (sendto(send_fd_, bytes.data(), bytes.size(), 0, nullptr,
                      0) != static_cast<ssize_t>(bytes.size())) {
      send_failures_.fetch_add(1, std::memory_order_relaxed);
      NotifyBackpressure();
      return;
    } else {
      network_bytes_sent_.fetch_add(bytes.size(),
                                     std::memory_order_relaxed);
    }
    published_frames_.fetch_add(1, std::memory_order_relaxed);
  }

  bool StartTcp() {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0) {
      return false;
    }
    const int reuse = 1;
    static_cast<void>(setsockopt(listener, SOL_SOCKET, SO_REUSEADDR,
                                 &reuse, sizeof(reuse)));
    const sockaddr_in listen_address = LoopbackAddress(0);
    if (bind(listener, reinterpret_cast<const sockaddr*>(&listen_address),
             sizeof(listen_address)) != 0 ||
        listen(listener, 1) != 0) {
      close(listener);
      return false;
    }

    sockaddr_in bound_address{};
    socklen_t address_size = sizeof(bound_address);
    if (getsockname(listener, reinterpret_cast<sockaddr*>(&bound_address),
                    &address_size) != 0) {
      close(listener);
      return false;
    }

    send_fd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (send_fd_ < 0 ||
        connect(send_fd_,
                reinterpret_cast<const sockaddr*>(&bound_address),
                sizeof(bound_address)) != 0) {
      CloseFd(send_fd_);
      close(listener);
      return false;
    }
    receive_fd_ = accept(listener, nullptr, nullptr);
    close(listener);
    if (receive_fd_ < 0) {
      CloseFd(send_fd_);
      return false;
    }

    SetTcpNoDelay(send_fd_);
    SetTcpNoDelay(receive_fd_);
    receiver_thread_ = std::jthread(
        [this] { RunTcpReceiver(); });
    return true;
  }

  bool StartUdp() {
    receive_fd_ = socket(AF_INET, SOCK_DGRAM, 0);
    if (receive_fd_ < 0) {
      return false;
    }
    const sockaddr_in bind_address = LoopbackAddress(0);
    if (bind(receive_fd_,
             reinterpret_cast<const sockaddr*>(&bind_address),
             sizeof(bind_address)) != 0) {
      CloseFd(receive_fd_);
      return false;
    }

    sockaddr_in destination{};
    socklen_t address_size = sizeof(destination);
    if (getsockname(receive_fd_,
                    reinterpret_cast<sockaddr*>(&destination),
                    &address_size) != 0) {
      CloseFd(receive_fd_);
      return false;
    }
    send_fd_ = socket(AF_INET, SOCK_DGRAM, 0);
    if (send_fd_ < 0 ||
        connect(send_fd_,
                reinterpret_cast<const sockaddr*>(&destination),
                sizeof(destination)) != 0) {
      CloseFd(send_fd_);
      CloseFd(receive_fd_);
      return false;
    }

    receiver_thread_ = std::jthread(
        [this] { RunUdpReceiver(); });
    return true;
  }

  bool SendAll(std::span<const std::byte> bytes) {
    std::size_t sent = 0;
    while (sent < bytes.size()) {
      const ssize_t count =
          send(send_fd_, bytes.data() + sent, bytes.size() - sent,
               MSG_NOSIGNAL);
      if (count <= 0) {
        send_failures_.fetch_add(1, std::memory_order_relaxed);
        NotifyBackpressure();
        return false;
      }
      sent += static_cast<std::size_t>(count);
      network_bytes_sent_.fetch_add(static_cast<std::size_t>(count),
                                    std::memory_order_relaxed);
    }
    return true;
  }

  void SendUdpEndMarker() {
    const feedhub::RawTickWire marker{
        .magic = feedhub::ToBigEndian(kUdpEndMagic),
        .reserved = 0,
    };
    const auto bytes = std::as_bytes(std::span{&marker, 1});
    if (send(send_fd_, bytes.data(), bytes.size(), MSG_NOSIGNAL) < 0) {
      receive_failures_.fetch_add(1, std::memory_order_relaxed);
    } else {
      network_bytes_sent_.fetch_add(bytes.size(),
                                     std::memory_order_relaxed);
    }
  }

  void RunTcpReceiver() {
    std::array<std::byte, kTcpReceiveChunkSize> input{};
    std::vector<std::byte> pending;
    pending.reserve(4 * sizeof(feedhub::RawTickWire));

    while (true) {
      const ssize_t count =
          recv(receive_fd_, input.data(), input.size(), 0);
      if (count == 0) {
        if (!pending.empty()) {
          invalid_frames_.fetch_add(1, std::memory_order_relaxed);
          NotifyBackpressure();
        }
        break;
      }
      if (count < 0) {
        if (errno != EINTR) {
          receive_failures_.fetch_add(1, std::memory_order_relaxed);
          NotifyBackpressure();
          break;
        }
        continue;
      }

      network_bytes_received_.fetch_add(
          static_cast<std::size_t>(count), std::memory_order_relaxed);
      pending.insert(
          pending.end(), input.begin(),
          input.begin() + static_cast<std::ptrdiff_t>(count));
      const std::size_t consumed = feedhub::DecodeBatch(
          pending, [this](const feedhub::RawTickWire& wire) {
            PublishDecoded(wire);
          });
      if (consumed == 0 &&
          pending.size() >= sizeof(feedhub::RawTickWire)) {
        invalid_frames_.fetch_add(1, std::memory_order_relaxed);
        NotifyBackpressure();
        break;
      }
      pending.erase(
          pending.begin(),
          pending.begin() + static_cast<std::ptrdiff_t>(consumed));
      NotifyQueueDepth(pending.size() / sizeof(feedhub::RawTickWire));
    }
    closed_.store(true, std::memory_order_release);
  }

  void RunUdpReceiver() {
    std::array<std::byte, 65'535> input{};
    while (true) {
      const ssize_t count = recv(receive_fd_, input.data(), input.size(), 0);
      if (count <= 0) {
        if (count < 0 && errno != EINTR) {
          receive_failures_.fetch_add(1, std::memory_order_relaxed);
          NotifyBackpressure();
        }
        break;
      }
      network_bytes_received_.fetch_add(
          static_cast<std::size_t>(count), std::memory_order_relaxed);

      if (count == sizeof(feedhub::RawTickWire)) {
        feedhub::RawTickWire raw{};
        std::memcpy(&raw, input.data(), sizeof(raw));
        if (feedhub::FromBigEndian(raw.magic) == kUdpEndMagic) {
          break;
        }
      }

      const std::span<const std::byte> datagram(
          input.data(), static_cast<std::size_t>(count));
      const std::size_t consumed = feedhub::DecodeBatch(
          datagram, [this](const feedhub::RawTickWire& wire) {
            PublishDecoded(wire);
          });
      if (consumed != datagram.size()) {
        invalid_frames_.fetch_add(1, std::memory_order_relaxed);
        NotifyBackpressure();
      }
    }
    closed_.store(true, std::memory_order_release);
  }

  void PublishDecoded(const feedhub::RawTickWire& wire) {
    trading::MarketFeedFrame frame;
    if (!DecodeFrame(wire, frame)) {
      invalid_frames_.fetch_add(1, std::memory_order_relaxed);
      NotifyBackpressure();
      return;
    }
    output_.Publish(frame);
    decoded_frames_.fetch_add(1, std::memory_order_relaxed);
    NotifyEvent();
  }

  void NotifyEvent() const noexcept {
    if (options_.telemetry_hooks.on_event != nullptr) {
      options_.telemetry_hooks.on_event(options_.telemetry_hooks.context);
    }
  }

  void NotifyBackpressure() const noexcept {
    if (options_.telemetry_hooks.on_backpressure != nullptr) {
      options_.telemetry_hooks.on_backpressure(
          options_.telemetry_hooks.context);
    }
  }

  void NotifyQueueDepth(std::size_t depth) const noexcept {
    if (options_.telemetry_hooks.on_queue_depth != nullptr) {
      options_.telemetry_hooks.on_queue_depth(
          options_.telemetry_hooks.context, depth);
    }
  }

  FeedBridgeStats Stats() const noexcept {
    return {
        .mode = options_.mode,
        .published_frames =
            published_frames_.load(std::memory_order_relaxed),
        .network_bytes_sent =
            network_bytes_sent_.load(std::memory_order_relaxed),
        .network_bytes_received =
            network_bytes_received_.load(std::memory_order_relaxed),
        .decoded_frames =
            decoded_frames_.load(std::memory_order_relaxed),
        .unsupported_frames =
            unsupported_frames_.load(std::memory_order_relaxed),
        .invalid_frames =
            invalid_frames_.load(std::memory_order_relaxed),
        .send_failures =
            send_failures_.load(std::memory_order_relaxed),
        .receive_failures =
            receive_failures_.load(std::memory_order_relaxed),
    };
  }

  FeedBus& output_;
  const FeedBridgeOptions options_;
  mutable std::mutex lifecycle_mutex_;
  std::jthread receiver_thread_;
  int send_fd_{-1};
  int receive_fd_{-1};
  bool started_{false};
  std::atomic<bool> closed_{true};
  std::atomic<std::uint64_t> published_frames_{0};
  std::atomic<std::uint64_t> network_bytes_sent_{0};
  std::atomic<std::uint64_t> network_bytes_received_{0};
  std::atomic<std::uint64_t> decoded_frames_{0};
  std::atomic<std::uint64_t> unsupported_frames_{0};
  std::atomic<std::uint64_t> invalid_frames_{0};
  std::atomic<std::uint64_t> send_failures_{0};
  std::atomic<std::uint64_t> receive_failures_{0};
};

FeedBridge::FeedBridge(FeedBus& output, FeedBridgeOptions options)
    : impl_(std::make_unique<Impl>(output, options)) {}

FeedBridge::~FeedBridge() = default;

bool FeedBridge::Start() { return impl_->Start(); }

void FeedBridge::Close() { impl_->Close(); }

bool FeedBridge::IsStarted() const noexcept {
  std::lock_guard lock(impl_->lifecycle_mutex_);
  return impl_->started_;
}

bool FeedBridge::IsClosed() const noexcept {
  return impl_->closed_.load(std::memory_order_acquire);
}

void FeedBridge::PublishMarketFeed(
    const trading::MarketFeedFrame& frame) {
  impl_->Publish(frame);
}

FeedBridgeStats FeedBridge::Stats() const noexcept {
  return impl_->Stats();
}

}  // namespace tradebridge
