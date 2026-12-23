#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <utility>

#include "gateway/protocol/md_wire.h"
#include "gateway/protocol/wire_frame.h"
#include "trading_common/events.h"

namespace gateway::market {

inline constexpr std::size_t kMarketDataRequestBytes = 32;

enum class MarketDataRequestType : std::uint8_t {
  kSnapshot = 1,
  kGapFill = 2,
};

// TCP 控制面请求；快照请求忽略序号区间，补包请求忽略标的号。
struct MarketDataRequest {
  MarketDataRequestType type{MarketDataRequestType::kSnapshot};
  trading::SymbolId symbol_id{0};
  trading::SeqNum from_seq{0};
  trading::SeqNum to_seq{0};

  bool operator==(const MarketDataRequest&) const = default;
};

using EncodedMarketDataRequest =
    std::array<std::byte, kMarketDataRequestBytes>;

// 固定 32 字节大端请求编码。
[[nodiscard]] EncodedMarketDataRequest EncodeMarketDataRequest(
    const MarketDataRequest& request);

// 长度必须为 32 字节；Magic、版本、保留字段和区间语义均需合法。
[[nodiscard]] bool DecodeMarketDataRequest(
    std::span<const std::byte> input,
    MarketDataRequest* request) noexcept;

// 按快照档位顺序计算 CRC32，输入为每条 SnapshotLevel 的 48 字节负载。
[[nodiscard]] std::uint32_t ComputeSnapshotLevelsCrc32(
    std::span<const wire::SnapshotLevelMessage> levels) noexcept;

enum class MarketFrameSourceStatus : std::uint8_t {
  kFrame,
  kEmpty,
  kOverrun,
};

namespace detail {

template <typename Status>
concept FeedBusReadStatus =
    requires(Status status) {
      status == Status::kRead;
      status == Status::kEmpty;
      status == Status::kOverrun;
    };

template <typename Channel>
concept HasFeedBusReadStatus =
    requires(Channel& channel, trading::MarketFeedFrame& frame) {
      { channel.TryRead(frame) } -> FeedBusReadStatus;
    };

template <typename Channel>
concept HasMarketFrameTryPop =
    requires(Channel& channel, trading::MarketFeedFrame& frame) {
      { channel.TryPop(frame) } -> std::convertible_to<bool>;
    };

template <typename Channel>
[[nodiscard]] MarketFrameSourceStatus PollMarketFrameChannel(
    Channel& channel, trading::MarketFeedFrame& frame) {
  if constexpr (HasFeedBusReadStatus<Channel>) {
    const auto status = channel.TryRead(frame);
    if (status == decltype(status)::kRead) {
      return MarketFrameSourceStatus::kFrame;
    }
    if (status == decltype(status)::kEmpty) {
      return MarketFrameSourceStatus::kEmpty;
    }
    return MarketFrameSourceStatus::kOverrun;
  } else {
    return channel.TryPop(frame) ? MarketFrameSourceStatus::kFrame
                                 : MarketFrameSourceStatus::kEmpty;
  }
}

}  // namespace detail

using MarketFramePoller =
    std::function<MarketFrameSourceStatus(trading::MarketFeedFrame&)>;

struct MarketDataGatewayConfig {
  std::string multicast_address{"239.255.42.1"};
  std::uint16_t multicast_port{0};
  std::string multicast_interface;
  std::uint8_t multicast_ttl{1};
  std::string tcp_bind_address{"127.0.0.1"};
  std::uint16_t tcp_port{0};
  std::size_t history_capacity{65'536};
  std::size_t max_connections{1024};
  std::size_t max_output_buffer_bytes{1024 * 1024};
  std::uint32_t poll_interval_ms{1};
  std::size_t source_batch_size{1024};
};

struct MarketDataGatewayStats {
  std::uint64_t published_incrementals{0};
  std::uint64_t broadcast_frames{0};
  std::uint64_t snapshot_requests{0};
  std::uint64_t gap_fill_requests{0};
  std::uint64_t gap_fill_frames{0};
  std::uint64_t invalid_requests{0};
  std::uint64_t unsupported_requests{0};
  std::uint64_t invalid_source_frames{0};
  std::uint64_t duplicate_source_frames{0};
  std::uint64_t source_gaps{0};
  std::uint64_t source_overruns{0};
  std::uint64_t udp_send_failures{0};
};

// 单线程行情发布网关；每条外部增量使用独立、连续的 feed_seq。
class MarketDataGateway final {
 public:
  MarketDataGateway(MarketDataGatewayConfig config,
                    MarketFramePoller poller);

  template <typename FeedBusCursor>
    requires detail::HasFeedBusReadStatus<FeedBusCursor> ||
             detail::HasMarketFrameTryPop<FeedBusCursor>
  MarketDataGateway(MarketDataGatewayConfig config,
                    FeedBusCursor& cursor)
      : MarketDataGateway(
            std::move(config),
            [&cursor](trading::MarketFeedFrame& frame) {
              return detail::PollMarketFrameChannel(cursor, frame);
            }) {}

  ~MarketDataGateway();

  MarketDataGateway(const MarketDataGateway&) = delete;
  MarketDataGateway& operator=(const MarketDataGateway&) = delete;
  MarketDataGateway(MarketDataGateway&&) = delete;
  MarketDataGateway& operator=(MarketDataGateway&&) = delete;

  // 创建 UDP 发送套接字、TCP 监听套接字和 epoll 实例。
  [[nodiscard]] bool Start(std::string* error = nullptr);

  // 唤醒并结束 Run()；可在任意线程调用。
  void Stop() noexcept;

  // 在当前线程阻塞运行，直到 Stop() 或致命系统错误。
  void Run() noexcept;

  [[nodiscard]] std::uint16_t tcp_port() const noexcept;
  [[nodiscard]] std::uint16_t multicast_port() const noexcept;
  [[nodiscard]] MarketDataGatewayStats stats() const noexcept;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace gateway::market
