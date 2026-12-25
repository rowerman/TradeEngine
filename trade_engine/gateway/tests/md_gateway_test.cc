#include "gateway/market/md_gateway.h"

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <map>
#include <netinet/in.h>
#include <span>
#include <sys/socket.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>

#include "feedhub/bus/broadcast_ring_buffer.h"

namespace {

using namespace std::chrono_literals;
namespace wire = gateway::wire;
namespace market = gateway::market;

using BidBook = std::map<trading::Price, trading::Qty, std::greater<>>;
using AskBook = std::map<trading::Price, trading::Qty, std::less<>>;

struct ReferenceBook {
  BidBook bids;
  AskBook asks;
};

struct LevelSlot {
  trading::Side side;
  trading::Price price;
};

std::array<LevelSlot, 20> MakeLevelSlots() {
  std::array<LevelSlot, 20> slots{};
  for (std::size_t index = 0; index < 10; ++index) {
    slots[index] = {
        .side = trading::Side::kBuy,
        .price = static_cast<trading::Price>(
            10'000 - static_cast<std::int64_t>(index) * 10),
    };
    slots[index + 10] = {
        .side = trading::Side::kSell,
        .price = static_cast<trading::Price>(
            10'100 + static_cast<std::int64_t>(index) * 10),
    };
  }
  return slots;
}

std::vector<trading::MarketFeedFrame> MakeFrames() {
  const std::array<LevelSlot, 20> slots = MakeLevelSlots();
  std::vector<trading::MarketFeedFrame> frames;
  frames.reserve(100);
  for (std::size_t index = 0; index < slots.size(); ++index) {
    frames.push_back({
        .feed_seq_num =
            static_cast<trading::SeqNum>(index + 1),
        .timestamp_ns = 1'000 + index,
        .price = slots[index].price,
        .qty = static_cast<trading::Qty>(1'000 + index),
        .snapshot_id = 0,
        .symbol_id = 1,
        .frame_type =
            trading::MarketFeedFrameType::kL2LevelUpdate,
        .side = slots[index].side,
        .flags = 0,
    });
  }

  for (std::size_t index = 1; index <= 80; ++index) {
    const trading::SeqNum sequence =
        static_cast<trading::SeqNum>(20 + index);
    if (index % 5 == 0) {
      frames.push_back({
          .feed_seq_num = sequence,
          .timestamp_ns = 1'000 + sequence,
          .price = static_cast<trading::Price>(
              10'000 + static_cast<std::int64_t>(index)),
          .qty = static_cast<trading::Qty>(10 + index),
          .snapshot_id = 0,
          .symbol_id = 1,
          .frame_type =
              trading::MarketFeedFrameType::kTrade,
          .side = index % 2 == 0 ? trading::Side::kBuy
                                 : trading::Side::kSell,
          .flags = 0,
      });
      continue;
    }

    const std::size_t slot_index = (index * 7) % slots.size();
    const bool deleted = index % 19 == 0;
    frames.push_back({
        .feed_seq_num = sequence,
        .timestamp_ns = 1'000 + sequence,
        .price = slots[slot_index].price,
        .qty = deleted
                  ? 0
                  : static_cast<trading::Qty>(
                        500 + index * 3),
        .snapshot_id = 0,
        .symbol_id = 1,
        .frame_type =
            trading::MarketFeedFrameType::kL2LevelUpdate,
        .side = slots[slot_index].side,
        .flags = deleted
                     ? trading::kMarketFeedFlagDelete
                     : static_cast<std::uint8_t>(0),
    });
  }
  return frames;
}

std::vector<trading::MarketFeedFrame> MakeRecoveryFrames() {
  const std::array<LevelSlot, 20> slots = MakeLevelSlots();
  std::vector<trading::MarketFeedFrame> frames;
  frames.reserve(22);
  frames.push_back({
      .feed_seq_num = 1,
      .timestamp_ns = 500,
      .snapshot_id = 9,
      .symbol_id = 1,
      .frame_type =
          trading::MarketFeedFrameType::kSnapshotBegin,
      .side = trading::Side::kBuy,
      .flags = trading::kMarketFeedFlagSnapshot,
  });
  for (std::size_t index = 0; index < slots.size(); ++index) {
    frames.push_back({
        .feed_seq_num =
            static_cast<trading::SeqNum>(index + 2),
        .timestamp_ns = 501 + index,
        .price = slots[index].price,
        .qty = static_cast<trading::Qty>(900 + index),
        .snapshot_id = 9,
        .symbol_id = 1,
        .frame_type =
            trading::MarketFeedFrameType::kL2LevelUpdate,
        .side = slots[index].side,
        .flags = trading::kMarketFeedFlagSnapshot,
    });
  }
  frames.push_back({
      .feed_seq_num = 22,
      .timestamp_ns = 521,
      .snapshot_id = 9,
      .symbol_id = 1,
      .frame_type =
          trading::MarketFeedFrameType::kSnapshotEnd,
      .side = trading::Side::kSell,
      .flags = trading::kMarketFeedFlagSnapshot,
  });
  return frames;
}

void ApplyToReference(ReferenceBook* book,
                      const trading::MarketFeedFrame& frame) {
  if (frame.frame_type !=
      trading::MarketFeedFrameType::kL2LevelUpdate) {
    return;
  }
  if (frame.side == trading::Side::kBuy) {
    if (frame.qty == 0) {
      book->bids.erase(frame.price);
    } else {
      book->bids[frame.price] = frame.qty;
    }
  } else {
    if (frame.qty == 0) {
      book->asks.erase(frame.price);
    } else {
      book->asks[frame.price] = frame.qty;
    }
  }
}

void ApplyToReferenceFromWire(
    ReferenceBook* book, const wire::LevelDeltaMessage& message) {
  if (message.side == trading::Side::kBuy) {
    if (message.qty == 0) {
      book->bids.erase(message.price);
    } else {
      book->bids[message.price] = message.qty;
    }
  } else {
    if (message.qty == 0) {
      book->asks.erase(message.price);
    } else {
      book->asks[message.price] = message.qty;
    }
  }
}

ReferenceBook ExpectedBook(
    const std::vector<trading::MarketFeedFrame>& frames) {
  ReferenceBook book;
  for (const trading::MarketFeedFrame& frame : frames) {
    ApplyToReference(&book, frame);
  }
  return book;
}

ReferenceBook Top10(const ReferenceBook& book) {
  ReferenceBook output;
  std::size_t count = 0;
  for (const auto& [price, qty] : book.bids) {
    if (count++ == 10) {
      break;
    }
    output.bids[price] = qty;
  }
  count = 0;
  for (const auto& [price, qty] : book.asks) {
    if (count++ == 10) {
      break;
    }
    output.asks[price] = qty;
  }
  return output;
}

class RunningMarketGateway final {
 public:
  explicit RunningMarketGateway(
      market::MarketDataGateway& gateway)
      : gateway_(gateway),
        thread_([&gateway] { gateway.Run(); }) {}

  ~RunningMarketGateway() {
    gateway_.Stop();
    thread_.join();
  }

  RunningMarketGateway(const RunningMarketGateway&) = delete;
  RunningMarketGateway& operator=(const RunningMarketGateway&) =
      delete;

 private:
  market::MarketDataGateway& gateway_;
  std::thread thread_;
};

int CreateMulticastReceiver(std::uint16_t port) {
  const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    return -1;
  }
  const int reuse = 1;
  static_cast<void>(
      ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR,
                   &reuse, sizeof(reuse)));
  timeval timeout{.tv_sec = 3, .tv_usec = 0};
  static_cast<void>(
      ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO,
                   &timeout, sizeof(timeout)));

  sockaddr_in endpoint{};
  endpoint.sin_family = AF_INET;
  endpoint.sin_port = htons(port);
  endpoint.sin_addr.s_addr = htonl(INADDR_ANY);
  if (::bind(fd, reinterpret_cast<sockaddr*>(&endpoint),
             sizeof(endpoint)) < 0) {
    ::close(fd);
    return -1;
  }
  ip_mreq membership{};
  if (::inet_pton(AF_INET, "239.255.42.1",
                  &membership.imr_multiaddr) != 1 ||
      ::inet_pton(AF_INET, "127.0.0.1",
                  &membership.imr_interface) != 1 ||
      ::setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP,
                   &membership, sizeof(membership)) < 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

std::vector<wire::DecodedMarketDataFrame> ReceiveDatagrams(
    int fd, std::size_t expected_count) {
  std::vector<wire::DecodedMarketDataFrame> frames;
  frames.reserve(expected_count);
  std::array<std::byte, wire::kMaxWireFrameBytes * 2> buffer{};
  while (frames.size() < expected_count) {
    const ssize_t received =
        ::recvfrom(fd, buffer.data(), buffer.size(), 0,
                   nullptr, nullptr);
    if (received <= 0) {
      break;
    }
    const auto bytes = std::span<const std::byte>(
        buffer.data(), static_cast<std::size_t>(received));
    const wire::MarketDataFrameDecodeResult decoded =
        wire::DecodeNextMarketDataFrame(bytes);
    if (!decoded.ok() ||
        decoded.consumed != bytes.size()) {
      return {};
    }
    frames.push_back(decoded.frame);
  }
  std::ranges::sort(
      frames,
      [](const wire::DecodedMarketDataFrame& lhs,
         const wire::DecodedMarketDataFrame& rhs) {
        return lhs.header.sequence < rhs.header.sequence;
      });
  return frames;
}

int ConnectTcp(std::uint16_t port) {
  const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    return -1;
  }
  timeval timeout{.tv_sec = 3, .tv_usec = 0};
  static_cast<void>(
      ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO,
                   &timeout, sizeof(timeout)));
  sockaddr_in endpoint{};
  endpoint.sin_family = AF_INET;
  endpoint.sin_port = htons(port);
  endpoint.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&endpoint),
                sizeof(endpoint)) < 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

bool SendAll(int fd, std::span<const std::byte> bytes) {
  std::size_t offset = 0;
  while (offset < bytes.size()) {
    const ssize_t sent =
        ::send(fd, bytes.data() + offset,
               bytes.size() - offset, MSG_NOSIGNAL);
    if (sent < 0 && errno == EINTR) {
      continue;
    }
    if (sent <= 0) {
      return false;
    }
    offset += static_cast<std::size_t>(sent);
  }
  return true;
}

std::vector<wire::DecodedMarketDataFrame> RequestFrames(
    std::uint16_t port,
    const market::MarketDataRequest& request,
    bool split_request = false) {
  const int fd = ConnectTcp(port);
  if (fd < 0) {
    return {};
  }
  const market::EncodedMarketDataRequest encoded =
      market::EncodeMarketDataRequest(request);
  bool sent = true;
  if (split_request) {
    sent = SendAll(fd, std::span<const std::byte>(
                           encoded.data(), 13));
    std::this_thread::sleep_for(2ms);
    if (sent) {
      sent = SendAll(fd, std::span<const std::byte>(
                             encoded.data() + 13,
                             encoded.size() - 13));
    }
  } else {
    sent = SendAll(fd, encoded);
  }
  if (!sent) {
    ::close(fd);
    return {};
  }

  std::vector<wire::DecodedMarketDataFrame> frames;
  std::vector<std::byte> pending;
  std::array<std::byte, 4096> chunk{};
  while (true) {
    const ssize_t received =
        ::recv(fd, chunk.data(), chunk.size(), 0);
    if (received == 0) {
      break;
    }
    if (received < 0) {
      ::close(fd);
      return {};
    }
    pending.insert(
        pending.end(), chunk.begin(),
        chunk.begin() +
            static_cast<std::ptrdiff_t>(received));
    while (true) {
      const wire::MarketDataFrameDecodeResult decoded =
          wire::DecodeNextMarketDataFrame(pending);
      if (decoded.status == wire::CodecStatus::kNeedMoreData) {
        break;
      }
      if (!decoded.ok()) {
        ::close(fd);
        return {};
      }
      frames.push_back(decoded.frame);
      pending.erase(
          pending.begin(),
          pending.begin() +
              static_cast<std::ptrdiff_t>(decoded.consumed));
    }
  }
  ::close(fd);
  if (!pending.empty()) {
    return {};
  }
  return frames;
}

TEST(MarketDataGatewayTest, RoundTripsRequestsAndChecksSnapshotCrc) {
  const std::array requests{
      market::MarketDataRequest{
          .type = market::MarketDataRequestType::kSnapshot,
          .symbol_id = 12,
      },
      market::MarketDataRequest{
          .type = market::MarketDataRequestType::kGapFill,
          .symbol_id = 0,
          .from_seq = 100,
          .to_seq = 150,
      },
  };
  for (const market::MarketDataRequest& request : requests) {
    const auto encoded =
        market::EncodeMarketDataRequest(request);
    market::MarketDataRequest decoded;
    ASSERT_TRUE(market::DecodeMarketDataRequest(
        encoded, &decoded));
    EXPECT_EQ(decoded, request);
  }

  auto invalid = market::EncodeMarketDataRequest(requests[0]);
  invalid[0] ^= std::byte{0xFF};
  market::MarketDataRequest ignored;
  EXPECT_FALSE(market::DecodeMarketDataRequest(
      invalid, &ignored));
  invalid = market::EncodeMarketDataRequest(requests[1]);
  invalid[23] = std::byte{0xFF};
  EXPECT_FALSE(market::DecodeMarketDataRequest(
      invalid, &ignored));

  const std::array levels{
      wire::SnapshotLevelMessage{
          .timestamp_ns = 10,
          .snapshot_id = 7,
          .price = 10'000,
          .qty = 100,
          .symbol_id = 1,
          .order_count = 0,
          .side = trading::Side::kBuy,
          .flags = wire::kMarketSnapshotFlag,
      },
      wire::SnapshotLevelMessage{
          .timestamp_ns = 11,
          .snapshot_id = 7,
          .price = 10'100,
          .qty = 200,
          .symbol_id = 1,
          .order_count = 0,
          .side = trading::Side::kSell,
          .flags = wire::kMarketSnapshotFlag,
      },
  };
  const std::uint32_t checksum =
      market::ComputeSnapshotLevelsCrc32(levels);
  EXPECT_NE(checksum, 0U);
  EXPECT_NE(checksum,
            market::ComputeSnapshotLevelsCrc32(
                std::span(levels).last(1)));

  std::array reversed{levels[1], levels[0]};
  EXPECT_NE(checksum,
            market::ComputeSnapshotLevelsCrc32(reversed));
}

TEST(MarketDataGatewayTest,
     RecoversMulticastDropsByTcpGapFillAndServesSnapshot) {
  const std::vector<trading::MarketFeedFrame> source_frames =
      MakeFrames();
  ASSERT_EQ(source_frames.size(), 100U);
  std::vector<trading::MarketFeedFrame> stream_frames =
      MakeRecoveryFrames();
  const trading::SeqNum source_offset =
      static_cast<trading::SeqNum>(stream_frames.size());
  for (trading::MarketFeedFrame frame : source_frames) {
    frame.feed_seq_num += source_offset;
    stream_frames.push_back(frame);
  }
  const ReferenceBook expected =
      ExpectedBook(stream_frames);
  const ReferenceBook expected_top = Top10(expected);

  feedhub::BroadcastRingBuffer<
      trading::MarketFeedFrame, 256>
      feed_bus;
  feedhub::BroadcastRingBuffer<
      trading::MarketFeedFrame, 256>::ConsumerCursor cursor(
      feed_bus);
  for (const trading::MarketFeedFrame& frame : stream_frames) {
    feed_bus.Publish(frame);
  }

  market::MarketDataGatewayConfig config{
      .multicast_address = "239.255.42.1",
      .multicast_port = 0,
      .multicast_interface = "127.0.0.1",
      .multicast_ttl = 1,
      .tcp_bind_address = "127.0.0.1",
      .tcp_port = 0,
      .history_capacity = 256,
      .max_connections = 32,
      .max_output_buffer_bytes = 64 * 1024,
      .poll_interval_ms = 1,
      .source_batch_size = 128,
  };
  market::MarketDataGateway gateway(config, cursor);
  std::string error;
  ASSERT_TRUE(gateway.Start(&error)) << error;

  const int receiver =
      CreateMulticastReceiver(gateway.multicast_port());
  ASSERT_GE(receiver, 0);
  RunningMarketGateway runner(gateway);

  std::vector<wire::DecodedMarketDataFrame> datagrams =
      ReceiveDatagrams(receiver, source_frames.size());
  ::close(receiver);
  ASSERT_EQ(datagrams.size(), source_frames.size());

  std::vector<wire::DecodedMarketDataFrame> dropped;
  for (const wire::DecodedMarketDataFrame& frame : datagrams) {
    if (frame.header.sequence % 20 == 0) {
      dropped.push_back(frame);
    }
  }
  ASSERT_EQ(dropped.size(), 5U);

  std::map<trading::SeqNum, wire::MarketDataMessage> client_stream;
  for (const wire::DecodedMarketDataFrame& frame : datagrams) {
    if (frame.header.sequence % 20 != 0) {
      client_stream[frame.header.sequence] = frame.message;
    }
  }
  const std::vector<wire::DecodedMarketDataFrame> range_fill =
      RequestFrames(
          gateway.tcp_port(),
          market::MarketDataRequest{
              .type = market::MarketDataRequestType::kGapFill,
              .from_seq = 39,
              .to_seq = 41,
          });
  ASSERT_EQ(range_fill.size(), 3U);
  for (std::size_t index = 0; index < range_fill.size(); ++index) {
    const wire::DecodedMarketDataFrame& frame =
        range_fill[index];
    const trading::SeqNum expected_sequence =
        static_cast<trading::SeqNum>(39 + index);
    EXPECT_EQ(frame.header.sequence, expected_sequence);
    EXPECT_EQ(frame.message,
              datagrams[expected_sequence - 1].message);
    client_stream[expected_sequence] = frame.message;
  }
  for (const wire::DecodedMarketDataFrame& missing : dropped) {
    if (missing.header.sequence >= 39 &&
        missing.header.sequence <= 41) {
      continue;
    }
    const std::vector<wire::DecodedMarketDataFrame> repaired =
        RequestFrames(
            gateway.tcp_port(),
            market::MarketDataRequest{
                .type =
                    market::MarketDataRequestType::kGapFill,
                .from_seq = missing.header.sequence,
                .to_seq = missing.header.sequence,
            });
    ASSERT_EQ(repaired.size(), 1U);
    EXPECT_EQ(repaired.front().header.sequence,
              missing.header.sequence);
    EXPECT_EQ(repaired.front().message, missing.message);
    client_stream[missing.header.sequence] =
        repaired.front().message;
  }
  ReferenceBook client_book;
  for (const auto& [sequence, message] : client_stream) {
    static_cast<void>(sequence);
    if (const auto* level =
            std::get_if<wire::LevelDeltaMessage>(&message)) {
      ApplyToReferenceFromWire(&client_book, *level);
    }
  }
  EXPECT_EQ(client_book.bids, expected.bids);
  EXPECT_EQ(client_book.asks, expected.asks);

  const std::vector<wire::DecodedMarketDataFrame> snapshot =
      RequestFrames(
          gateway.tcp_port(),
          market::MarketDataRequest{
              .type =
                  market::MarketDataRequestType::kSnapshot,
              .symbol_id = 1,
          },
          true);
  const market::MarketDataGatewayStats before_invalid =
      gateway.stats();
  ASSERT_GE(snapshot.size(), 2U)
      << "snapshot_requests=" << before_invalid.snapshot_requests
      << ", unsupported_requests="
      << before_invalid.unsupported_requests
      << ", invalid_requests="
      << before_invalid.invalid_requests
      << ", source_gaps=" << before_invalid.source_gaps
      << ", source_overruns="
      << before_invalid.source_overruns;
  const auto* begin =
      std::get_if<wire::SnapshotBeginMessage>(
          &snapshot.front().message);
  const auto* end =
      std::get_if<wire::SnapshotEndMessage>(
          &snapshot.back().message);
  ASSERT_NE(begin, nullptr);
  ASSERT_NE(end, nullptr);
  EXPECT_EQ(begin->last_incremental_sequence, 100U);
  EXPECT_EQ(begin->total_levels,
            snapshot.size() - 2);
  EXPECT_EQ(end->level_count, begin->total_levels);
  EXPECT_EQ(end->snapshot_id, begin->snapshot_id);

  std::vector<wire::SnapshotLevelMessage> levels;
  levels.reserve(snapshot.size() - 2);
  for (std::size_t index = 1;
       index + 1 < snapshot.size(); ++index) {
    const auto* level =
        std::get_if<wire::SnapshotLevelMessage>(
            &snapshot[index].message);
    ASSERT_NE(level, nullptr);
    EXPECT_EQ(level->snapshot_id, begin->snapshot_id);
    levels.push_back(*level);
  }
  EXPECT_EQ(
      end->levels_crc32,
      market::ComputeSnapshotLevelsCrc32(levels));

  ReferenceBook snapshot_book;
  for (const wire::SnapshotLevelMessage& level : levels) {
    if (level.side == trading::Side::kBuy) {
      snapshot_book.bids[level.price] = level.qty;
    } else {
      snapshot_book.asks[level.price] = level.qty;
    }
  }
  EXPECT_EQ(snapshot_book.bids, expected_top.bids);
  EXPECT_EQ(snapshot_book.asks, expected_top.asks);

  const int invalid_fd = ConnectTcp(gateway.tcp_port());
  ASSERT_GE(invalid_fd, 0);
  const std::array<std::byte, market::kMarketDataRequestBytes>
      invalid_request{};
  ASSERT_TRUE(SendAll(invalid_fd, invalid_request));
  std::byte ignored{};
  EXPECT_EQ(::recv(invalid_fd, &ignored, sizeof(ignored), 0), 0);
  ::close(invalid_fd);

  const market::MarketDataGatewayStats stats =
      gateway.stats();
  EXPECT_EQ(stats.published_incrementals, 100U);
  EXPECT_EQ(stats.broadcast_frames, 100U);
  EXPECT_EQ(stats.gap_fill_requests, dropped.size());
  EXPECT_EQ(stats.gap_fill_frames, dropped.size() + 2);
  EXPECT_EQ(stats.invalid_requests, 1U);
  EXPECT_EQ(stats.udp_send_failures, 0U);
}

TEST(MarketDataGatewayTest,
     ReclaimsHalfOpenConnectionSlotUnderMaxConnections) {
  feedhub::BroadcastRingBuffer<
      trading::MarketFeedFrame, 16>
      feed_bus;
  feedhub::BroadcastRingBuffer<
      trading::MarketFeedFrame, 16>::ConsumerCursor cursor(
      feed_bus);

  market::MarketDataGatewayConfig config{
      .multicast_address = "239.255.42.1",
      .multicast_port = 0,
      .multicast_interface = "127.0.0.1",
      .multicast_ttl = 1,
      .tcp_bind_address = "127.0.0.1",
      .tcp_port = 0,
      .history_capacity = 16,
      .max_connections = 1,
      .max_output_buffer_bytes = 64 * 1024,
      .poll_interval_ms = 1,
      .source_batch_size = 16,
  };
  market::MarketDataGateway gateway(config, cursor);
  std::string error;
  ASSERT_TRUE(gateway.Start(&error)) << error;
  RunningMarketGateway runner(gateway);

  const market::MarketDataRequest snapshot_request{
      .type = market::MarketDataRequestType::kSnapshot,
      .symbol_id = 1,
  };
  const int first_fd = ConnectTcp(gateway.tcp_port());
  ASSERT_GE(first_fd, 0);
  ASSERT_TRUE(
      SendAll(first_fd,
              market::EncodeMarketDataRequest(snapshot_request)));

  std::vector<std::byte> first_bytes;
  std::array<std::byte, 4096> chunk{};
  while (true) {
    const ssize_t received =
        ::recv(first_fd, chunk.data(), chunk.size(), 0);
    ASSERT_GE(received, 0);
    if (received == 0) {
      break;
    }
    first_bytes.insert(
        first_bytes.end(), chunk.begin(),
        chunk.begin() +
            static_cast<std::ptrdiff_t>(received));
  }
  ASSERT_GT(first_bytes.size(), 0U);
  // 故意保持第一个客户端 fd 打开，验证服务端会在超时内回收连接槽位。

  std::vector<wire::DecodedMarketDataFrame> second_snapshot;
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  while (std::chrono::steady_clock::now() < deadline) {
    second_snapshot =
        RequestFrames(gateway.tcp_port(), snapshot_request);
    if (second_snapshot.size() >= 2U) {
      break;
    }
    std::this_thread::sleep_for(50ms);
  }
  ::close(first_fd);

  ASSERT_GE(second_snapshot.size(), 2U);
  EXPECT_NE(std::get_if<wire::SnapshotBeginMessage>(
                &second_snapshot.front().message),
            nullptr);
  EXPECT_NE(std::get_if<wire::SnapshotEndMessage>(
                &second_snapshot.back().message),
            nullptr);
  EXPECT_EQ(gateway.stats().snapshot_requests, 2U);
}

}  // namespace
