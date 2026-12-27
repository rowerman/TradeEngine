#include "mm/live_gateway_transport.h"

#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <span>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>

namespace mm {
namespace {

constexpr std::size_t kReadChunkBytes = 16 * 1024;
constexpr std::size_t kCompactThresholdBytes = 8 * 1024;

void SetNoDelay(int fd) noexcept {
  const int one = 1;
  const int rc =
      ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  (void)rc;
}

}  // namespace

LiveGatewayTransport::LiveGatewayTransport(std::string order_host,
                                           std::uint16_t order_port)
    : order_(std::move(order_host), order_port) {}

LiveGatewayTransport::LiveGatewayTransport(std::string order_host,
                                           std::uint16_t order_port,
                                           std::string md_host,
                                           std::uint16_t md_port)
    : order_(std::move(order_host), order_port),
      market_data_(std::move(md_host), md_port) {}

LiveGatewayTransport::~LiveGatewayTransport() {
  if (order_.fd >= 0) {
    ::close(order_.fd);
    order_.fd = -1;
  }
  if (market_data_.fd >= 0) {
    ::close(market_data_.fd);
    market_data_.fd = -1;
  }
}

void LiveGatewayTransport::SetListener(
    IStrategyEventListener* listener) noexcept {
  listener_ = listener;
}

bool LiveGatewayTransport::ConnectChannel(Channel& channel, bool is_order) {
  if (channel.state == ChannelState::kConnected) {
    return true;
  }
  if (channel.state == ChannelState::kConnecting) {
    return true;
  }
  if (channel.host.empty() || channel.port == 0) {
    return false;
  }

  char port_text[16]{};
  std::snprintf(port_text, sizeof(port_text), "%u",
                static_cast<unsigned>(channel.port));
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_protocol = IPPROTO_TCP;
  addrinfo* results = nullptr;
  if (::getaddrinfo(channel.host.c_str(), port_text, &hints, &results) != 0 ||
      results == nullptr) {
    ++stats_.connect_errors;
    return false;
  }

  bool started = false;
  for (addrinfo* entry = results; entry != nullptr && !started;
       entry = entry->ai_next) {
    const int fd =
        ::socket(entry->ai_family,
                 entry->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC,
                 entry->ai_protocol);
    if (fd < 0) {
      continue;
    }
    SetNoDelay(fd);
    const int rc = ::connect(fd, entry->ai_addr, entry->ai_addrlen);
    if (rc == 0) {
      channel.fd = fd;
      channel.state = ChannelState::kConnected;
      started = true;
      if (is_order && listener_ != nullptr) {
        listener_->OnConnected();
      }
      break;
    }
    const int error = errno;
    if (error == EINPROGRESS || error == EWOULDBLOCK || error == EINTR) {
      channel.fd = fd;
      channel.state = ChannelState::kConnecting;
      started = true;
      break;
    }
    ::close(fd);
  }
  ::freeaddrinfo(results);
  if (!started) {
    ++stats_.connect_errors;
  }
  return channel.state != ChannelState::kDisconnected;
}

void LiveGatewayTransport::UpdateChannelConnect(Channel& channel,
                                                bool is_order) {
  if (channel.state != ChannelState::kConnecting || channel.fd < 0) {
    return;
  }
  pollfd descriptor{};
  descriptor.fd = channel.fd;
  descriptor.events = POLLOUT;
  int rc = 0;
  do {
    rc = ::poll(&descriptor, 1, 0);
  } while (rc < 0 && errno == EINTR);
  if (rc < 0) {
    ++stats_.connect_errors;
    CloseChannel(channel, false);
    return;
  }
  if (rc == 0) {
    return;
  }
  int socket_error = 0;
  socklen_t length = sizeof(socket_error);
  if (::getsockopt(channel.fd, SOL_SOCKET, SO_ERROR, &socket_error,
                   &length) != 0) {
    socket_error = errno;
  }
  if (socket_error != 0) {
    ++stats_.connect_errors;
    CloseChannel(channel, false);
    return;
  }
  channel.state = ChannelState::kConnected;
  if (is_order && listener_ != nullptr) {
    listener_->OnConnected();
  }
}

void LiveGatewayTransport::CloseChannel(Channel& channel,
                                        bool notify_order_event) {
  const bool was_connected = channel.state == ChannelState::kConnected;
  if (channel.fd >= 0) {
    ::close(channel.fd);
    channel.fd = -1;
  }
  channel.state = ChannelState::kDisconnected;
  channel.pending_close = false;
  channel.rx.clear();
  channel.rx_offset = 0;
  channel.tx.clear();
  channel.tx_offset = 0;
  if (notify_order_event && was_connected && &channel == &order_ &&
      listener_ != nullptr) {
    listener_->OnDisconnected();
  }
}

bool LiveGatewayTransport::FlushChannel(Channel& channel, bool is_order) {
  if (channel.fd < 0) {
    return false;
  }
  while (channel.tx_offset < channel.tx.size()) {
    const std::size_t remaining = channel.tx.size() - channel.tx_offset;
    const ssize_t sent =
        ::send(channel.fd, channel.tx.data() + channel.tx_offset, remaining,
               MSG_NOSIGNAL);
    if (sent > 0) {
      channel.tx_offset += static_cast<std::size_t>(sent);
      if (is_order) {
        stats_.order_bytes_sent += static_cast<std::uint64_t>(sent);
      }
      continue;
    }
    if (sent < 0 && errno == EINTR) {
      continue;
    }
    if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (channel.tx_offset >= kCompactThresholdBytes) {
        channel.tx.erase(
            channel.tx.begin(),
            channel.tx.begin() +
                static_cast<std::ptrdiff_t>(channel.tx_offset));
        channel.tx_offset = 0;
      }
      ++stats_.tx_backpressure_events;
      return true;
    }
    CloseChannel(channel, true);
    return false;
  }
  channel.tx.clear();
  channel.tx_offset = 0;
  return true;
}

bool LiveGatewayTransport::ReadChannel(Channel& channel, bool is_order) {
  if (channel.fd < 0 || channel.pending_close) {
    return false;
  }
  std::array<std::byte, kReadChunkBytes> buffer{};
  while (true) {
    const ssize_t received =
        ::recv(channel.fd, buffer.data(), buffer.size(), 0);
    if (received > 0) {
      const std::size_t count = static_cast<std::size_t>(received);
      const std::size_t pending = channel.rx.size() - channel.rx_offset;
      if (pending + count > kMaxRxBufferBytes) {
        ++stats_.protocol_decode_errors;
        CloseChannel(channel, true);
        return false;
      }
      channel.rx.insert(channel.rx.end(), buffer.begin(),
                        buffer.begin() + static_cast<std::ptrdiff_t>(count));
      if (is_order) {
        stats_.order_bytes_received += static_cast<std::uint64_t>(count);
      } else {
        stats_.market_data_bytes_received +=
            static_cast<std::uint64_t>(count);
      }
      // Read one chunk per call so Poll decodes and compacts rx before the
      // next read instead of accumulating a large burst past the limit.
      return true;
    }
    if (received == 0) {
      // Defer close until buffered complete frames have been dispatched.
      channel.pending_close = true;
      return true;
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      return false;
    }
    channel.pending_close = true;
    return true;
  }
}

void LiveGatewayTransport::ProcessOrderRx(std::size_t max_events,
                                          std::size_t& dispatched) {
  while (dispatched < max_events &&
         order_.state == ChannelState::kConnected) {
    if (order_.rx_offset >= order_.rx.size()) {
      order_.rx.clear();
      order_.rx_offset = 0;
      if (order_.pending_close) {
        CloseChannel(order_, true);
      }
      return;
    }
    const std::span<const std::byte> input(
        order_.rx.data() + order_.rx_offset,
        order_.rx.size() - order_.rx_offset);
    const gateway::wire::OrderFrameDecodeResult decoded =
        gateway::wire::DecodeNextOrderFrame(input);
    if (decoded.status == gateway::wire::CodecStatus::kNeedMoreData) {
      if (order_.pending_close) {
        CloseChannel(order_, true);
      }
      return;
    }
    if (!decoded.ok()) {
      ++stats_.protocol_decode_errors;
      CloseChannel(order_, true);
      return;
    }
    order_.rx_offset += decoded.consumed;
    if (order_.rx_offset == order_.rx.size()) {
      order_.rx.clear();
      order_.rx_offset = 0;
    } else if (order_.rx_offset >= kCompactThresholdBytes) {
      order_.rx.erase(
          order_.rx.begin(),
          order_.rx.begin() +
              static_cast<std::ptrdiff_t>(order_.rx_offset));
      order_.rx_offset = 0;
    }
    ++stats_.order_frames_received;
    const gateway::wire::DecodedOrderFrame frame = decoded.frame;
    ++dispatched;
    if (listener_ != nullptr) {
      listener_->OnOrderMessage(frame.message, frame.header.sequence);
    }
  }
}

void LiveGatewayTransport::ProcessMarketDataRx(std::size_t max_events,
                                               std::size_t& dispatched) {
  while (dispatched < max_events &&
         market_data_.state == ChannelState::kConnected) {
    if (market_data_.rx_offset >= market_data_.rx.size()) {
      market_data_.rx.clear();
      market_data_.rx_offset = 0;
      if (market_data_.pending_close) {
        CloseChannel(market_data_, true);
      }
      return;
    }
    const std::span<const std::byte> input(
        market_data_.rx.data() + market_data_.rx_offset,
        market_data_.rx.size() - market_data_.rx_offset);
    const gateway::wire::MarketDataFrameDecodeResult decoded =
        gateway::wire::DecodeNextMarketDataFrame(input);
    if (decoded.status == gateway::wire::CodecStatus::kNeedMoreData) {
      if (market_data_.pending_close) {
        CloseChannel(market_data_, true);
      }
      return;
    }
    if (!decoded.ok()) {
      ++stats_.protocol_decode_errors;
      CloseChannel(market_data_, true);
      return;
    }
    market_data_.rx_offset += decoded.consumed;
    if (market_data_.rx_offset == market_data_.rx.size()) {
      market_data_.rx.clear();
      market_data_.rx_offset = 0;
    } else if (market_data_.rx_offset >= kCompactThresholdBytes) {
      market_data_.rx.erase(
          market_data_.rx.begin(),
          market_data_.rx.begin() +
              static_cast<std::ptrdiff_t>(market_data_.rx_offset));
      market_data_.rx_offset = 0;
    }
    ++stats_.market_data_frames_received;
    const gateway::wire::DecodedMarketDataFrame frame = decoded.frame;
    ++dispatched;
    if (listener_ != nullptr) {
      listener_->OnMarketData(frame.message, frame.header.sequence);
    }
  }
}

bool LiveGatewayTransport::ConnectOrder() {
  if (order_.state == ChannelState::kConnected ||
      order_.state == ChannelState::kConnecting) {
    return true;
  }
  return ConnectChannel(order_, true);
}

bool LiveGatewayTransport::ConnectMarketData() {
  if (market_data_.state == ChannelState::kConnected ||
      market_data_.state == ChannelState::kConnecting) {
    return true;
  }
  return ConnectChannel(market_data_, false);
}

void LiveGatewayTransport::DisconnectOrder() {
  CloseChannel(order_, true);
}

void LiveGatewayTransport::DisconnectMarketData() {
  CloseChannel(market_data_, false);
}

bool LiveGatewayTransport::ReconnectOrder() {
  if (order_.state != ChannelState::kDisconnected || order_.fd >= 0) {
    DisconnectOrder();
  }
  return ConnectOrder();
}

bool LiveGatewayTransport::IsOrderConnected() const noexcept {
  return order_.state == ChannelState::kConnected;
}

bool LiveGatewayTransport::IsMarketDataConnected() const noexcept {
  return market_data_.state == ChannelState::kConnected;
}

bool LiveGatewayTransport::QueueOrderFrame(
    const gateway::wire::EncodedFrame& frame) {
  if (order_.state == ChannelState::kConnecting) {
    UpdateChannelConnect(order_, true);
  }
  if (order_.state != ChannelState::kConnected || order_.fd < 0) {
    return false;
  }
  std::size_t pending = order_.tx.size() - order_.tx_offset;
  if (pending + frame.size > kMaxTxBufferBytes) {
    if (!FlushChannel(order_, true) ||
        order_.state != ChannelState::kConnected) {
      return false;
    }
    pending = order_.tx.size() - order_.tx_offset;
    if (pending + frame.size > kMaxTxBufferBytes) {
      return false;
    }
  }
  order_.tx.insert(
      order_.tx.end(), frame.bytes.begin(),
      frame.bytes.begin() + static_cast<std::ptrdiff_t>(frame.size));
  return FlushChannel(order_, true) &&
         order_.state == ChannelState::kConnected;
}

bool LiveGatewayTransport::SendOrderMessage(
    const gateway::wire::OrderMessage& message) {
  if (order_.state == ChannelState::kConnecting) {
    UpdateChannelConnect(order_, true);
  }
  if (order_.state != ChannelState::kConnected) {
    return false;
  }
  const std::uint64_t sequence = order_tx_sequence_ + 1;
  const gateway::wire::EncodeResult encoded =
      gateway::wire::EncodeOrderMessage(message, sequence);
  if (!encoded.ok()) {
    return false;
  }
  if (!QueueOrderFrame(encoded.frame)) {
    return false;
  }
  // Note: under EAGAIN partial writes the frame stays queued in order_.tx and
  // order_tx_sequence_ advances; disconnecting before draining clears order_.tx.
  order_tx_sequence_ = sequence;
  ++stats_.order_frames_sent;
  return true;
}

bool LiveGatewayTransport::SendLogon(
    const gateway::wire::LogonMessage& message) {
  return SendOrderMessage(gateway::wire::OrderMessage{message});
}

bool LiveGatewayTransport::SendHeartbeat(
    const gateway::wire::HeartbeatMessage& message) {
  return SendOrderMessage(gateway::wire::OrderMessage{message});
}

bool LiveGatewayTransport::SendTestRequest(
    const gateway::wire::TestRequestMessage& message) {
  return SendOrderMessage(gateway::wire::OrderMessage{message});
}

bool LiveGatewayTransport::SendResendRequest(
    const gateway::wire::ResendRequestMessage& message) {
  return SendOrderMessage(gateway::wire::OrderMessage{message});
}

bool LiveGatewayTransport::SendNewOrder(
    const gateway::wire::NewOrderMessage& message) {
  return SendOrderMessage(gateway::wire::OrderMessage{message});
}

bool LiveGatewayTransport::SendCancelOrder(
    const gateway::wire::CancelOrderMessage& message) {
  return SendOrderMessage(gateway::wire::OrderMessage{message});
}

std::size_t LiveGatewayTransport::Poll(std::size_t max_events) {
  if (max_events == 0) {
    return 0;
  }
  UpdateChannelConnect(order_, true);
  UpdateChannelConnect(market_data_, false);
  if (order_.state == ChannelState::kConnected) {
    (void)FlushChannel(order_, true);
  }
  if (market_data_.state == ChannelState::kConnected) {
    (void)FlushChannel(market_data_, false);
  }

  std::size_t dispatched = 0;
  while (dispatched < max_events) {
    if (order_.state == ChannelState::kConnected) {
      ProcessOrderRx(max_events, dispatched);
    }
    if (dispatched >= max_events) {
      break;
    }
    if (market_data_.state == ChannelState::kConnected) {
      ProcessMarketDataRx(max_events, dispatched);
    }
    if (dispatched >= max_events) {
      break;
    }
    bool received = false;
    if (order_.state == ChannelState::kConnected) {
      received = ReadChannel(order_, true) || received;
    }
    if (market_data_.state == ChannelState::kConnected) {
      received = ReadChannel(market_data_, false) || received;
    }
    if (!received) {
      break;
    }
  }
  if (order_.state == ChannelState::kConnected) {
    (void)FlushChannel(order_, true);
  }
  return dispatched;
}

bool LiveGatewayTransport::IsConnected() const noexcept {
  return IsOrderConnected();
}

}  // namespace mm
