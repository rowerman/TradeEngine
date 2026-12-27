#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
#include <random>
#include <span>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include "gateway/protocol/md_wire.h"
#include "gateway/protocol/order_wire.h"
#include "gateway/protocol/wire_frame.h"
#include "mm/live_gateway_transport.h"
#include "mm/local_book_mirror.h"
#include "mm/multi_symbol_mm.h"
#include "mm/transport.h"
#include "trading_common/types.h"

namespace {

namespace wire = gateway::wire;

using trading::Price;
using trading::Qty;
using trading::Side;
using trading::SymbolId;

constexpr std::uint64_t kAccount = 42;
constexpr std::uint64_t kSession = 7;
constexpr SymbolId kSymA = 1;
constexpr SymbolId kSymB = 2;
constexpr Price kTick = trading::kPriceTick;
constexpr Qty kBookQty = 100;
constexpr std::uint64_t kStepNs = 100'000'000ULL;

bool OpenLoopbackListener(int& fd, std::uint16_t& port) {
  fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    return false;
  }
  const int reuse = 1;
  const int reuse_rc =
      ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  (void)reuse_rc;
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;
  if (::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) !=
      0) {
    ::close(fd);
    fd = -1;
    return false;
  }
  if (::listen(fd, 16) != 0) {
    ::close(fd);
    fd = -1;
    return false;
  }
  socklen_t length = sizeof(address);
  if (::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) !=
      0) {
    ::close(fd);
    fd = -1;
    return false;
  }
  port = ntohs(address.sin_port);
  return true;
}

void SetNoDelay(int fd) noexcept {
  const int one = 1;
  const int rc =
      ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  (void)rc;
}

int AcceptLoopbackClient(int listen_fd) {
  for (int attempt = 0; attempt < 2000; ++attempt) {
    sockaddr_in peer{};
    socklen_t length = sizeof(peer);
    const int fd = ::accept4(listen_fd, reinterpret_cast<sockaddr*>(&peer),
                             &length, SOCK_CLOEXEC);
    if (fd >= 0) {
      return fd;
    }
    if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
      return -1;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return -1;
}

void AppendEncoded(std::vector<std::byte>& buffer,
                   const wire::EncodedFrame& frame) {
  buffer.insert(
      buffer.end(), frame.bytes.begin(),
      frame.bytes.begin() + static_cast<std::ptrdiff_t>(frame.size));
}

class LoopbackOrderGateway {
 public:
  struct RestingOrder {
    std::uint64_t order_id{0};
    std::uint64_t request_id{0};
    std::uint64_t account_id{0};
    SymbolId symbol_id{0};
    Side side{Side::kBuy};
    trading::OrderType order_type{trading::OrderType::kLimit};
    Price price{0};
    Qty qty{0};
    Qty leaves_qty{0};
    std::uint64_t timestamp_ns{0};
  };

  LoopbackOrderGateway() {
    started_ = OpenLoopbackListener(listen_fd_, port_);
  }
  ~LoopbackOrderGateway() {
    CloseClient();
    if (listen_fd_ >= 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
    }
  }
  LoopbackOrderGateway(const LoopbackOrderGateway&) = delete;
  LoopbackOrderGateway& operator=(const LoopbackOrderGateway&) = delete;
  LoopbackOrderGateway(LoopbackOrderGateway&&) = delete;
  LoopbackOrderGateway& operator=(LoopbackOrderGateway&&) = delete;

  bool started() const noexcept { return started_; }
  std::uint16_t port() const noexcept { return port_; }
  bool IsConnected() const noexcept { return client_fd_ >= 0; }
  bool authenticated() const noexcept { return session_authenticated_; }

  void DropClient() { CloseClient(); }

  void SetRejectAllCancels(bool reject) noexcept {
    reject_all_cancels_ = reject;
  }
  void SetRejectEveryNthCancel(std::size_t nth) noexcept {
    reject_every_nth_cancel_ = nth;
  }

  bool Poll() {
    bool progress = false;
    if (started_) {
      progress = AcceptIncoming() || progress;
    }
    if (client_fd_ < 0) {
      return progress;
    }
    std::array<std::byte, 16 * 1024> buffer{};
    while (true) {
      const ssize_t received =
          ::recv(client_fd_, buffer.data(), buffer.size(), 0);
      if (received > 0) {
        const std::size_t count = static_cast<std::size_t>(received);
        rx_.insert(rx_.end(), buffer.begin(),
                   buffer.begin() + static_cast<std::ptrdiff_t>(count));
        progress = true;
        continue;
      }
      if (received == 0) {
        CloseClient();
        return progress;
      }
      if (errno == EINTR) {
        continue;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        break;
      }
      CloseClient();
      return progress;
    }
    if (ProcessFrames()) {
      progress = true;
    }
    if (client_fd_ >= 0 && FlushTx()) {
      progress = true;
    }
    return progress;
  }

  std::size_t TakerAggress(SymbolId symbol_id, Side aggressor,
                           Price limit_price, Qty qty,
                           std::uint64_t now_ns) {
    std::size_t fills = 0;
    Qty remaining = qty;
    while (remaining > 0) {
      auto best = resting_.end();
      for (auto it = resting_.begin(); it != resting_.end(); ++it) {
        const RestingOrder& candidate = it->second;
        if (candidate.symbol_id != symbol_id ||
            candidate.side == aggressor || candidate.leaves_qty <= 0) {
          continue;
        }
        const bool eligible =
            aggressor == Side::kBuy ? candidate.price <= limit_price
                                     : candidate.price >= limit_price;
        if (!eligible) {
          continue;
        }
        if (best == resting_.end()) {
          best = it;
          continue;
        }
        const RestingOrder& current = best->second;
        const bool better_price =
            aggressor == Side::kBuy ? candidate.price < current.price
                                     : candidate.price > current.price;
        const bool tie_better =
            candidate.price == current.price &&
            candidate.order_id < current.order_id;
        if (better_price || tie_better) {
          best = it;
        }
      }
      if (best == resting_.end()) {
        break;
      }
      RestingOrder& resting = best->second;
      const Qty fill_qty = std::min(remaining, resting.leaves_qty);
      resting.leaves_qty -= fill_qty;
      remaining -= fill_qty;

      wire::ExecReportMessage report;
      report.order_id = resting.order_id;
      report.request_id = resting.request_id;
      report.trade_id = next_trade_id_++;
      report.timestamp_ns = now_ns;
      report.account_id = resting.account_id;
      report.price = resting.price;
      report.qty = resting.qty;
      report.exec_price = resting.price;
      report.exec_qty = fill_qty;
      report.leaves_qty = resting.leaves_qty;
      report.symbol_id = resting.symbol_id;
      report.side = resting.side;
      report.order_type = resting.order_type;
      report.exec_type = wire::ExecType::kFill;
      const bool erase =
          resting.leaves_qty == 0 && best != resting_.end();
      if (erase) {
        resting_.erase(best);
      }
      EmitOutput(wire::OrderMessage{report});
      ++fill_count_;
      ++fills;
    }
    return fills;
  }

  std::size_t resting_count() const noexcept { return resting_.size(); }
  bool has_resting(std::uint64_t order_id) const {
    return resting_.find(order_id) != resting_.end();
  }
  const RestingOrder* find_resting(std::uint64_t order_id) const {
    const auto it = resting_.find(order_id);
    return it == resting_.end() ? nullptr : &it->second;
  }
  std::vector<RestingOrder> resting_orders() const {
    std::vector<RestingOrder> orders;
    orders.reserve(resting_.size());
    for (const auto& [order_id, resting] : resting_) {
      (void)order_id;
      orders.push_back(resting);
    }
    return orders;
  }

  std::uint64_t last_output_sequence() const noexcept {
    return output_seq_;
  }
  std::size_t logon_count() const noexcept { return logon_count_; }
  std::size_t new_order_count() const noexcept { return new_order_count_; }
  std::size_t cancel_order_count() const noexcept {
    return cancel_order_count_;
  }
  std::size_t ack_count() const noexcept { return ack_count_; }
  std::size_t fill_count() const noexcept { return fill_count_; }
  std::size_t cancel_acked_count() const noexcept {
    return cancel_acked_count_;
  }
  std::size_t cancel_reject_count() const noexcept {
    return cancel_reject_count_;
  }
  std::size_t new_order_reject_count() const noexcept {
    return new_order_reject_count_;
  }
  std::size_t resend_request_count() const noexcept {
    return resend_request_count_;
  }
  std::size_t replayed_frame_count() const noexcept {
    return replayed_frame_count_;
  }
  std::size_t self_trade_crosses() const noexcept {
    return self_trade_crosses_;
  }
  std::size_t protocol_decode_errors() const noexcept {
    return protocol_decode_errors_;
  }
  std::size_t encode_errors() const noexcept { return encode_errors_; }

 private:
  bool AcceptIncoming() {
    bool progress = false;
    while (true) {
      sockaddr_in peer{};
      socklen_t length = sizeof(peer);
      const int fd = ::accept4(
          listen_fd_, reinterpret_cast<sockaddr*>(&peer), &length,
          SOCK_NONBLOCK | SOCK_CLOEXEC);
      if (fd < 0) {
        if (errno == EINTR) {
          continue;
        }
        break;
      }
      if (client_fd_ >= 0) {
        ::close(client_fd_);
      }
      client_fd_ = fd;
      rx_.clear();
      tx_.clear();
      tx_offset_ = 0;
      SetNoDelay(fd);
      ++connection_count_;
      progress = true;
    }
    return progress;
  }

  void CloseClient() {
    if (client_fd_ >= 0) {
      ::close(client_fd_);
      client_fd_ = -1;
    }
    rx_.clear();
    tx_.clear();
    tx_offset_ = 0;
  }

  bool FlushTx() {
    if (client_fd_ < 0) {
      tx_.clear();
      tx_offset_ = 0;
      return false;
    }
    bool progress = false;
    while (tx_offset_ < tx_.size()) {
      const ssize_t sent =
          ::send(client_fd_, tx_.data() + tx_offset_,
                 tx_.size() - tx_offset_, MSG_NOSIGNAL);
      if (sent > 0) {
        tx_offset_ += static_cast<std::size_t>(sent);
        progress = true;
        continue;
      }
      if (sent < 0 && errno == EINTR) {
        continue;
      }
      if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        return progress;
      }
      CloseClient();
      return progress;
    }
    tx_.clear();
    tx_offset_ = 0;
    return progress;
  }

  bool ProcessFrames() {
    bool any = false;
    while (client_fd_ >= 0 && !rx_.empty()) {
      const wire::OrderFrameDecodeResult decoded =
          wire::DecodeNextOrderFrame(
              std::span<const std::byte>(rx_.data(), rx_.size()));
      if (decoded.status == wire::CodecStatus::kNeedMoreData) {
        break;
      }
      if (!decoded.ok()) {
        ++protocol_decode_errors_;
        CloseClient();
        break;
      }
      rx_.erase(rx_.begin(),
                rx_.begin() + static_cast<std::ptrdiff_t>(decoded.consumed));
      any = true;
      HandleFrame(decoded.frame);
    }
    return any;
  }

  bool AppendOrderFrame(const wire::OrderMessage& message,
                        std::uint64_t sequence) {
    const wire::EncodeResult encoded =
        wire::EncodeOrderMessage(message, sequence);
    if (!encoded.ok()) {
      ++encode_errors_;
      return false;
    }
    AppendEncoded(tx_, encoded.frame);
    return true;
  }

  void EmitOutput(const wire::OrderMessage& message) {
    if (output_seq_ == std::numeric_limits<std::uint64_t>::max()) {
      return;
    }
    ++output_seq_;
    output_cache_.push_back(CachedOutput{output_seq_, message});
    while (output_cache_.size() > cache_capacity_) {
      output_cache_.pop_front();
    }
    if (client_fd_ >= 0) {
      (void)AppendOrderFrame(message, output_seq_);
    }
  }

  void HandleFrame(const wire::DecodedOrderFrame& frame) {
    const std::uint64_t sequence = frame.header.sequence;
    if (const auto* logon = std::get_if<wire::LogonMessage>(&frame.message)) {
      if (sequence != next_client_seq_) {
        CloseClient();
        return;
      }
      if (session_id_ == 0) {
        session_id_ = logon->session_id;
      } else if (session_id_ != logon->session_id) {
        CloseClient();
        return;
      }
      session_authenticated_ = true;
      next_client_seq_ = sequence + 1;
      ++logon_count_;
      wire::HeartbeatMessage ack;
      ack.session_id = session_id_;
      ack.timestamp_ns = logon->timestamp_ns;
      EmitOutput(wire::OrderMessage{ack});
      return;
    }
    if (!session_authenticated_) {
      CloseClient();
      return;
    }
    if (sequence != next_client_seq_) {
      CloseClient();
      return;
    }
    next_client_seq_ = sequence + 1;

    if (std::holds_alternative<wire::HeartbeatMessage>(frame.message)) {
      return;
    }
    if (const auto* test =
            std::get_if<wire::TestRequestMessage>(&frame.message)) {
      wire::HeartbeatMessage heartbeat;
      heartbeat.session_id = session_id_;
      heartbeat.timestamp_ns = test->timestamp_ns;
      EmitOutput(wire::OrderMessage{heartbeat});
      return;
    }
    if (const auto* resend =
            std::get_if<wire::ResendRequestMessage>(&frame.message)) {
      ++resend_request_count_;
      if (resend->session_id != session_id_ ||
          resend->begin_sequence == 0 || resend->end_sequence == 0 ||
          resend->begin_sequence > resend->end_sequence) {
        return;
      }
      for (const CachedOutput& cached : output_cache_) {
        if (cached.sequence < resend->begin_sequence) {
          continue;
        }
        if (cached.sequence > resend->end_sequence) {
          break;
        }
        if (client_fd_ >= 0 &&
            AppendOrderFrame(cached.message, cached.sequence)) {
          ++replayed_frame_count_;
        }
      }
      return;
    }
    if (const auto* order = std::get_if<wire::NewOrderMessage>(&frame.message)) {
      HandleNewOrder(*order);
      return;
    }
    if (const auto* cancel =
            std::get_if<wire::CancelOrderMessage>(&frame.message)) {
      HandleCancel(*cancel);
      return;
    }
  }

  void HandleNewOrder(const wire::NewOrderMessage& order) {
    ++new_order_count_;
    if (order.request_id == 0 || order.qty <= 0 || order.price <= 0) {
      ++new_order_reject_count_;
      wire::RejectMessage reject;
      reject.request_id = order.request_id;
      reject.order_id = 0;
      reject.timestamp_ns = order.timestamp_ns;
      reject.price = order.price;
      reject.qty = order.qty;
      reject.symbol_id = order.symbol_id;
      reject.side = order.side;
      reject.cmd_type = trading::CmdType::kNewOrder;
      reject.reason = trading::RejectReason::kInvalidOrder;
      EmitOutput(wire::OrderMessage{reject});
      return;
    }
    for (const auto& [order_id, resting] : resting_) {
      (void)order_id;
      if (resting.symbol_id != order.symbol_id ||
          resting.side == order.side) {
        continue;
      }
      const bool crosses =
          order.side == Side::kBuy ? order.price >= resting.price
                                    : order.price <= resting.price;
      if (crosses) {
        ++self_trade_crosses_;
      }
    }
    const std::uint64_t order_id = next_order_id_++;
    RestingOrder resting;
    resting.order_id = order_id;
    resting.request_id = order.request_id;
    resting.account_id = order.account_id;
    resting.symbol_id = order.symbol_id;
    resting.side = order.side;
    resting.order_type = order.order_type;
    resting.price = order.price;
    resting.qty = order.qty;
    resting.leaves_qty = order.qty;
    resting.timestamp_ns = order.timestamp_ns;
    resting_.emplace(order_id, resting);

    ++ack_count_;
    wire::ExecReportMessage ack;
    ack.order_id = order_id;
    ack.request_id = order.request_id;
    ack.trade_id = 0;
    ack.timestamp_ns = order.timestamp_ns;
    ack.account_id = order.account_id;
    ack.price = order.price;
    ack.qty = order.qty;
    ack.exec_price = 0;
    ack.exec_qty = 0;
    ack.leaves_qty = order.qty;
    ack.symbol_id = order.symbol_id;
    ack.side = order.side;
    ack.order_type = order.order_type;
    ack.exec_type = wire::ExecType::kAck;
    EmitOutput(wire::OrderMessage{ack});
  }

  void HandleCancel(const wire::CancelOrderMessage& cancel) {
    ++cancel_order_count_;
    const auto it = resting_.find(cancel.order_id);
    if (it == resting_.end()) {
      ++cancel_reject_count_;
      EmitCancelReject(cancel, nullptr);
      return;
    }
    ++cancel_attempts_;
    const bool reject =
        reject_all_cancels_ ||
        (reject_every_nth_cancel_ > 0 &&
         cancel_attempts_ % reject_every_nth_cancel_ == 0);
    if (reject) {
      ++cancel_reject_count_;
      EmitCancelReject(cancel, &it->second);
      return;
    }
    const RestingOrder resting = it->second;
    resting_.erase(it);
    ++cancel_acked_count_;
    wire::ExecReportMessage canceled;
    canceled.order_id = resting.order_id;
    canceled.request_id = cancel.request_id;
    canceled.trade_id = 0;
    canceled.timestamp_ns = cancel.timestamp_ns;
    canceled.account_id = resting.account_id;
    canceled.price = resting.price;
    canceled.qty = resting.qty;
    canceled.exec_price = 0;
    canceled.exec_qty = 0;
    canceled.leaves_qty = 0;
    canceled.symbol_id = resting.symbol_id;
    canceled.side = resting.side;
    canceled.order_type = resting.order_type;
    canceled.exec_type = wire::ExecType::kCanceled;
    EmitOutput(wire::OrderMessage{canceled});
  }

  void EmitCancelReject(const wire::CancelOrderMessage& cancel,
                        const RestingOrder* resting) {
    wire::RejectMessage reject;
    reject.request_id = cancel.request_id;
    reject.order_id = cancel.order_id;
    reject.timestamp_ns = cancel.timestamp_ns;
    if (resting != nullptr) {
      reject.price = resting->price;
      reject.qty = resting->qty;
      reject.symbol_id = resting->symbol_id;
      reject.side = resting->side;
    } else {
      reject.symbol_id = cancel.symbol_id;
      reject.side = Side::kBuy;
    }
    reject.cmd_type = trading::CmdType::kCancelOrder;
    reject.reason = trading::RejectReason::kSystemUnavailable;
    EmitOutput(wire::OrderMessage{reject});
  }

  struct CachedOutput {
    std::uint64_t sequence{0};
    wire::OrderMessage message;
  };

  bool started_{false};
  int listen_fd_{-1};
  std::uint16_t port_{0};
  int client_fd_{-1};
  std::vector<std::byte> rx_;
  std::vector<std::byte> tx_;
  std::size_t tx_offset_{0};

  bool session_authenticated_{false};
  std::uint64_t session_id_{0};
  std::uint64_t next_client_seq_{1};
  std::uint64_t output_seq_{0};
  std::size_t cache_capacity_{200'000};
  std::deque<CachedOutput> output_cache_;

  std::map<std::uint64_t, RestingOrder> resting_;
  std::uint64_t next_order_id_{1};
  std::uint64_t next_trade_id_{1};

  bool reject_all_cancels_{false};
  std::size_t reject_every_nth_cancel_{0};
  std::size_t cancel_attempts_{0};

  std::size_t connection_count_{0};
  std::size_t logon_count_{0};
  std::size_t new_order_count_{0};
  std::size_t cancel_order_count_{0};
  std::size_t ack_count_{0};
  std::size_t fill_count_{0};
  std::size_t cancel_acked_count_{0};
  std::size_t cancel_reject_count_{0};
  std::size_t new_order_reject_count_{0};
  std::size_t resend_request_count_{0};
  std::size_t replayed_frame_count_{0};
  std::size_t self_trade_crosses_{0};
  std::size_t protocol_decode_errors_{0};
  std::size_t encode_errors_{0};
};

class LoopbackMdGateway {
 public:
  LoopbackMdGateway() {
    started_ = OpenLoopbackListener(listen_fd_, port_);
  }
  ~LoopbackMdGateway() {
    CloseClient();
    if (listen_fd_ >= 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
    }
  }
  LoopbackMdGateway(const LoopbackMdGateway&) = delete;
  LoopbackMdGateway& operator=(const LoopbackMdGateway&) = delete;
  LoopbackMdGateway(LoopbackMdGateway&&) = delete;
  LoopbackMdGateway& operator=(LoopbackMdGateway&&) = delete;

  bool started() const noexcept { return started_; }
  std::uint16_t port() const noexcept { return port_; }
  bool IsClientConnected() const noexcept { return client_fd_ >= 0; }

  void DropClient() { CloseClient(); }

  void SendBytes(std::span<const std::byte> bytes) {
    tx_.insert(tx_.end(), bytes.begin(), bytes.end());
  }

  bool Poll() {
    bool progress = false;
    if (started_) {
      progress = AcceptIncoming() || progress;
    }
    if (client_fd_ < 0) {
      return progress;
    }
    std::array<std::byte, 4096> buffer{};
    while (true) {
      const ssize_t received =
          ::recv(client_fd_, buffer.data(), buffer.size(), 0);
      if (received > 0) {
        progress = true;
        continue;
      }
      if (received == 0) {
        CloseClient();
        return progress;
      }
      if (errno == EINTR) {
        continue;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        break;
      }
      CloseClient();
      return progress;
    }
    if (FlushTx()) {
      progress = true;
    }
    return progress;
  }

 private:
  bool AcceptIncoming() {
    bool progress = false;
    while (true) {
      sockaddr_in peer{};
      socklen_t length = sizeof(peer);
      const int fd = ::accept4(
          listen_fd_, reinterpret_cast<sockaddr*>(&peer), &length,
          SOCK_NONBLOCK | SOCK_CLOEXEC);
      if (fd < 0) {
        if (errno == EINTR) {
          continue;
        }
        break;
      }
      if (client_fd_ >= 0) {
        ::close(client_fd_);
      }
      client_fd_ = fd;
      tx_.clear();
      tx_offset_ = 0;
      SetNoDelay(fd);
      progress = true;
    }
    return progress;
  }

  void CloseClient() {
    if (client_fd_ >= 0) {
      ::close(client_fd_);
      client_fd_ = -1;
    }
    tx_.clear();
    tx_offset_ = 0;
  }

  bool FlushTx() {
    if (client_fd_ < 0) {
      tx_.clear();
      tx_offset_ = 0;
      return false;
    }
    bool progress = false;
    while (tx_offset_ < tx_.size()) {
      const ssize_t sent =
          ::send(client_fd_, tx_.data() + tx_offset_,
                 tx_.size() - tx_offset_, MSG_NOSIGNAL);
      if (sent > 0) {
        tx_offset_ += static_cast<std::size_t>(sent);
        progress = true;
        continue;
      }
      if (sent < 0 && errno == EINTR) {
        continue;
      }
      if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        return progress;
      }
      CloseClient();
      return progress;
    }
    tx_.clear();
    tx_offset_ = 0;
    return progress;
  }

  bool started_{false};
  int listen_fd_{-1};
  std::uint16_t port_{0};
  int client_fd_{-1};
  std::vector<std::byte> tx_;
  std::size_t tx_offset_{0};
};

wire::EncodedFrame EncodeMdFrame(const wire::MarketDataMessage& message,
                                 std::uint64_t sequence) {
  const wire::EncodeResult encoded =
      wire::EncodeMarketDataMessage(message, sequence);
  EXPECT_TRUE(encoded.ok());
  return encoded.frame;
}

std::uint32_t SnapshotCrc32(
    const std::vector<wire::SnapshotLevelMessage>& levels) {
  std::vector<std::byte> payloads;
  payloads.reserve(levels.size() * 64);
  for (const wire::SnapshotLevelMessage& level : levels) {
    const wire::EncodeResult encoded =
        wire::EncodeMarketDataMessage(wire::MarketDataMessage{level}, 0);
    EXPECT_TRUE(encoded.ok());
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

mm::MultiSymbolConfig MakeTestGlobalConfig() {
  mm::MultiSymbolConfig config;
  config.account_id = kAccount;
  config.session_id = kSession;
  config.max_total_notional = 0.0;
  config.kill_switch.max_loss = 1'000'000'000.0;
  config.kill_switch.max_feed_stale_ns = 0;
  config.kill_switch.max_consecutive_rejects = 0;
  config.kill_switch.require_manual_reset = true;
  config.require_fair_value_warmup = false;
  return config;
}

mm::SymbolConfig MakeTestSymbolConfig(SymbolId symbol_id, Qty max_inv = 1000,
                                      Qty soft_limit = 800,
                                      Qty base_qty = 100) {
  mm::SymbolConfig config;
  config.symbol_id = symbol_id;
  config.pricer.max_abs_inventory = max_inv;
  config.pricer.soft_inventory_limit = soft_limit;
  config.pricer.base_quote_qty = base_qty;
  config.pricer.min_quote_qty = 1;
  config.pricer.tick_size = kTick;
  config.throttler.tick_size = kTick;
  return config;
}

wire::LogonMessage MakeLogon(std::uint64_t timestamp_ns) {
  wire::LogonMessage logon;
  logon.session_id = kSession;
  logon.timestamp_ns = timestamp_ns;
  logon.heartbeat_interval_ms = 1000;
  constexpr std::array<char, 6> kUser{'t', 'r', 'a', 'd', 'e', 'r'};
  constexpr std::array<char, 6> kPass{'s', 'e', 'c', 'r', 'e', 't'};
  std::copy(kUser.begin(), kUser.end(), logon.username.begin());
  std::copy(kPass.begin(), kPass.end(), logon.password.begin());
  return logon;
}

class ListenerAdapter final : public mm::IStrategyEventListener {
 public:
  ListenerAdapter(mm::MultiSymbolMarketMaker& maker,
                  const std::uint64_t& clock)
      : maker_(&maker), clock_(&clock) {}

  void OnMarketData(const wire::MarketDataMessage& message,
                    std::uint64_t sequence) override {
    ++md_messages;
    maker_->OnMarketData(message, sequence, *clock_);
  }

  void OnOrderMessage(const wire::OrderMessage& message,
                      std::uint64_t sequence) override {
    ++order_messages;
    if (sequence == 0) {
      Apply(message, 0);
      return;
    }
    if (sequence <= applied_sequence) {
      ++duplicate_messages;
      return;
    }
    if (sequence == applied_sequence + 1) {
      Apply(message, sequence);
      applied_sequence = sequence;
      DrainHeld();
      return;
    }
    // Gap: retain the frame for re-delivery after replay, and feed it once so
    // the strategy session tracker observes the gap and emits ResendRequest.
    held_.push_back(HeldMessage{message, sequence});
    ++gapped_messages;
    Apply(message, sequence);
  }

  void OnConnected() override { ++connects; }
  void OnDisconnected() override { ++disconnects; }

  bool has_pending_held() const noexcept { return !held_.empty(); }

  std::size_t order_messages{0};
  std::size_t md_messages{0};
  std::size_t connects{0};
  std::size_t disconnects{0};
  std::size_t gapped_messages{0};
  std::size_t duplicate_messages{0};
  std::size_t exec_reports_applied{0};
  std::size_t reject_reports_applied{0};
  std::size_t cancel_rejects{0};
  std::uint64_t applied_sequence{0};

 private:
  struct HeldMessage {
    wire::OrderMessage message;
    std::uint64_t sequence{0};
  };

  void Apply(const wire::OrderMessage& message, std::uint64_t sequence) {
    if (const auto* report = std::get_if<wire::ExecReportMessage>(&message)) {
      ++exec_reports_applied;
      maker_->OnExecReport(*report, sequence, *clock_);
      return;
    }
    if (const auto* reject = std::get_if<wire::RejectMessage>(&message)) {
      ++reject_reports_applied;
      if (reject->cmd_type == trading::CmdType::kCancelOrder) {
        ++cancel_rejects;
      }
      maker_->OnReject(*reject, sequence, *clock_);
      return;
    }
    // Non-report session message (heartbeat/test/resend echo): consume the
    // order-session sequence using a neutral report for an unregistered
    // symbol. MultiSymbolMarketMaker advances session sequence before symbol
    // dispatch, so this keeps session tracking aligned without touching state.
    wire::ExecReportMessage neutral;
    neutral.timestamp_ns = *clock_;
    neutral.symbol_id = 0;
    neutral.side = Side::kBuy;
    neutral.order_type = trading::OrderType::kLimit;
    neutral.exec_type = wire::ExecType::kAck;
    maker_->OnExecReport(neutral, sequence, *clock_);
  }

  void DrainHeld() {
    while (!held_.empty() &&
           held_.front().sequence == applied_sequence + 1) {
      const HeldMessage next = held_.front();
      held_.pop_front();
      Apply(next.message, next.sequence);
      applied_sequence = next.sequence;
    }
  }

  mm::MultiSymbolMarketMaker* maker_{nullptr};
  const std::uint64_t* clock_{nullptr};
  std::deque<HeldMessage> held_;
};

struct MmSession {
  MmSession(mm::MultiSymbolConfig global,
            std::vector<mm::SymbolConfig> symbols)
      : transport_("127.0.0.1", order_.port(), "127.0.0.1", md_.port()),
        maker_(std::move(global), transport_),
        adapter_(maker_, now_ns) {
    EXPECT_TRUE(order_.started());
    EXPECT_TRUE(md_.started());
    for (const mm::SymbolConfig& symbol : symbols) {
      EXPECT_TRUE(maker_.AddSymbol(symbol));
    }
    transport_.SetListener(&adapter_);
  }

  ~MmSession() {
    transport_.DisconnectOrder();
    transport_.DisconnectMarketData();
  }

  MmSession(const MmSession&) = delete;
  MmSession& operator=(const MmSession&) = delete;
  MmSession(MmSession&&) = delete;
  MmSession& operator=(MmSession&&) = delete;

  void Pump(int max_rounds = 128) {
    for (int round = 0; round < max_rounds; ++round) {
      bool progress = false;
      if (order_.Poll()) {
        progress = true;
      }
      if (md_.Poll()) {
        progress = true;
      }
      if (transport_.Poll(1024) > 0) {
        progress = true;
      }
      if (!progress) {
        break;
      }
    }
  }

  template <typename Predicate>
  bool PumpUntil(Predicate predicate, int max_ms = 3000) {
    const auto deadline =
        std::chrono::steady_clock::now() +
        std::chrono::milliseconds(max_ms);
    while (!predicate()) {
      Pump(8);
      if (std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    return true;
  }

  bool ConnectAndLogon(const wire::LogonMessage& logon) {
    if (!transport_.ConnectOrder()) {
      return false;
    }
    if (!PumpUntil([this] {
          return transport_.IsOrderConnected() && order_.IsConnected();
        })) {
      return false;
    }
    if (!transport_.SendLogon(logon)) {
      return false;
    }
    if (!PumpUntil([this] {
          return order_.authenticated() && adapter_.order_messages >= 1;
        })) {
      return false;
    }
    Pump();
    return order_.authenticated();
  }

  bool ConnectMarketData() {
    if (!transport_.ConnectMarketData()) {
      return false;
    }
    if (!PumpUntil([this] {
          return transport_.IsMarketDataConnected() &&
                 md_.IsClientConnected();
        })) {
      return false;
    }
    Pump();
    return transport_.IsMarketDataConnected() && md_.IsClientConnected();
  }

  void SendMd(const wire::MarketDataMessage& message, std::uint64_t sequence) {
    const wire::EncodedFrame frame = EncodeMdFrame(message, sequence);
    md_.SendBytes(
        std::span<const std::byte>(frame.bytes.data(), frame.size));
  }

  void PushSnapshot(SymbolId symbol_id, Price bid, Price ask, Qty bid_qty,
                    Qty ask_qty, std::uint64_t last_incremental_sequence,
                    std::uint64_t snapshot_id, std::uint64_t timestamp_ns) {
    std::vector<wire::SnapshotLevelMessage> levels;
    wire::SnapshotLevelMessage bid_level;
    bid_level.timestamp_ns = timestamp_ns;
    bid_level.snapshot_id = snapshot_id;
    bid_level.price = bid;
    bid_level.qty = bid_qty;
    bid_level.symbol_id = symbol_id;
    bid_level.order_count = 1;
    bid_level.side = Side::kBuy;
    bid_level.flags = wire::kMarketSnapshotFlag;
    levels.push_back(bid_level);
    wire::SnapshotLevelMessage ask_level = bid_level;
    ask_level.price = ask;
    ask_level.qty = ask_qty;
    ask_level.side = Side::kSell;
    levels.push_back(ask_level);

    const std::uint32_t crc = SnapshotCrc32(levels);
    wire::SnapshotBeginMessage begin;
    begin.timestamp_ns = timestamp_ns;
    begin.snapshot_id = snapshot_id;
    begin.last_incremental_sequence = last_incremental_sequence;
    begin.symbol_id = symbol_id;
    begin.total_levels = static_cast<std::uint32_t>(levels.size());
    wire::SnapshotEndMessage end;
    end.timestamp_ns = timestamp_ns;
    end.snapshot_id = snapshot_id;
    end.symbol_id = symbol_id;
    end.level_count = static_cast<std::uint32_t>(levels.size());
    end.levels_crc32 = crc;

    SendMd(wire::MarketDataMessage{begin}, 0);
    for (const wire::SnapshotLevelMessage& level : levels) {
      SendMd(wire::MarketDataMessage{level}, 0);
    }
    SendMd(wire::MarketDataMessage{end}, 0);
  }

  void PushLevelDelta(SymbolId symbol_id, Side side, Price price, Qty qty,
                      std::uint8_t flags, std::uint64_t sequence,
                      std::uint64_t timestamp_ns) {
    wire::LevelDeltaMessage delta;
    delta.timestamp_ns = timestamp_ns;
    delta.price = price;
    delta.qty = qty;
    delta.symbol_id = symbol_id;
    delta.order_count = qty > 0 ? 1U : 0U;
    delta.side = side;
    delta.flags = flags;
    SendMd(wire::MarketDataMessage{delta}, sequence);
  }

  LoopbackOrderGateway order_;
  LoopbackMdGateway md_;
  std::uint64_t now_ns{1'000'000'000ULL};
  mm::LiveGatewayTransport transport_;
  mm::MultiSymbolMarketMaker maker_;
  ListenerAdapter adapter_;
};

bool RiskFinite(const mm::MultiSymbolMarketMaker& maker, SymbolId symbol_id) {
  const auto global = maker.global_risk();
  const mm::PositionAndPnlTracker* tracker = maker.pnl_tracker(symbol_id);
  if (tracker == nullptr) {
    return false;
  }
  const mm::PnlSnapshot pnl = tracker->snapshot();
  return std::isfinite(global.total_net_pnl) &&
         std::isfinite(global.total_realized_pnl) &&
         std::isfinite(global.total_unrealized_pnl) &&
         std::isfinite(global.total_fees) &&
         std::isfinite(global.total_gross_notional) &&
         std::isfinite(pnl.avg_entry_price) &&
         std::isfinite(pnl.realized_pnl) &&
         std::isfinite(pnl.unrealized_pnl) &&
         std::isfinite(pnl.net_pnl) &&
         std::isfinite(pnl.spread_capture) &&
         std::isfinite(pnl.mark_price);
}

TEST(GatewayMmE2eTest, LogonSnapshotCrcAndIncrementalContinuation) {
  MmSession session(MakeTestGlobalConfig(), {MakeTestSymbolConfig(kSymA)});
  ASSERT_TRUE(session.ConnectAndLogon(MakeLogon(session.now_ns)));
  EXPECT_TRUE(session.transport_.IsOrderConnected());
  EXPECT_EQ(session.order_.logon_count(), 1U);
  EXPECT_EQ(session.adapter_.connects, 1U);
  ASSERT_GE(session.adapter_.order_messages, 1U);
  ASSERT_TRUE(session.ConnectMarketData());

  constexpr Price kBid = 100'000;
  constexpr Price kAsk = 100'100;
  constexpr std::uint64_t kSnapId = 1;
  constexpr std::uint64_t kLastIncSeq = 5;
  const std::uint64_t ts = session.now_ns;

  std::vector<wire::SnapshotLevelMessage> levels;
  wire::SnapshotLevelMessage bid_level;
  bid_level.timestamp_ns = ts;
  bid_level.snapshot_id = kSnapId;
  bid_level.price = kBid;
  bid_level.qty = kBookQty;
  bid_level.symbol_id = kSymA;
  bid_level.order_count = 1;
  bid_level.side = Side::kBuy;
  bid_level.flags = wire::kMarketSnapshotFlag;
  levels.push_back(bid_level);
  wire::SnapshotLevelMessage ask_level = bid_level;
  ask_level.price = kAsk;
  ask_level.qty = 120;
  ask_level.side = Side::kSell;
  levels.push_back(ask_level);

  const std::uint32_t levels_crc = SnapshotCrc32(levels);
  ASSERT_NE(levels_crc, 0U);
  wire::SnapshotBeginMessage begin;
  begin.timestamp_ns = ts;
  begin.snapshot_id = kSnapId;
  begin.last_incremental_sequence = kLastIncSeq;
  begin.symbol_id = kSymA;
  begin.total_levels = static_cast<std::uint32_t>(levels.size());
  wire::SnapshotEndMessage end;
  end.timestamp_ns = ts;
  end.snapshot_id = kSnapId;
  end.symbol_id = kSymA;
  end.level_count = static_cast<std::uint32_t>(levels.size());
  end.levels_crc32 = levels_crc;

  const wire::EncodedFrame begin_frame =
      EncodeMdFrame(wire::MarketDataMessage{begin}, 0);
  const wire::EncodedFrame level0_frame =
      EncodeMdFrame(wire::MarketDataMessage{levels[0]}, 0);
  const wire::EncodedFrame level1_frame =
      EncodeMdFrame(wire::MarketDataMessage{levels[1]}, 0);
  const wire::EncodedFrame end_frame =
      EncodeMdFrame(wire::MarketDataMessage{end}, 0);

  // Fragment SnapshotBegin across two TCP writes.
  constexpr std::size_t kCut = 10;
  session.md_.SendBytes(std::span<const std::byte>(
      begin_frame.bytes.data(), kCut));
  session.Pump();
  EXPECT_FALSE(session.maker_.book(kSymA)->IsSynced());

  // Complete begin and coalesce the first level in the same segment.
  session.md_.SendBytes(std::span<const std::byte>(
      begin_frame.bytes.data() + kCut, begin_frame.size - kCut));
  session.md_.SendBytes(std::span<const std::byte>(
      level0_frame.bytes.data(), level0_frame.size));
  session.Pump();
  EXPECT_FALSE(session.maker_.book(kSymA)->IsSynced());

  // Coalesce remaining level and SnapshotEnd.
  session.md_.SendBytes(std::span<const std::byte>(
      level1_frame.bytes.data(), level1_frame.size));
  session.md_.SendBytes(std::span<const std::byte>(
      end_frame.bytes.data(), end_frame.size));
  session.Pump();

  const mm::LocalBookMirror* book = session.maker_.book(kSymA);
  ASSERT_NE(book, nullptr);
  ASSERT_TRUE(book->IsSynced());
  ASSERT_TRUE(book->BestBid().has_value());
  ASSERT_TRUE(book->BestAsk().has_value());
  EXPECT_EQ(book->BestBid()->price, kBid);
  EXPECT_EQ(book->BestBid()->qty, kBookQty);
  EXPECT_EQ(book->BestAsk()->price, kAsk);
  EXPECT_EQ(book->BestAsk()->qty, 120);
  EXPECT_EQ(book->last_sequence(), kLastIncSeq);
  EXPECT_EQ(book->snapshot_id(), kSnapId);
  EXPECT_EQ(session.transport_.stats().protocol_decode_errors, 0U);
  EXPECT_EQ(session.maker_.recovery_state(), mm::RecoveryState::kNormal);

  // Seamless incremental continuation: next feed sequences are 6, 7, 8.
  wire::LevelDeltaMessage delta_bid;
  delta_bid.timestamp_ns = ts + kStepNs;
  delta_bid.price = kBid - kTick;
  delta_bid.qty = 300;
  delta_bid.symbol_id = kSymA;
  delta_bid.order_count = 1;
  delta_bid.side = Side::kBuy;
  delta_bid.flags = 0;
  const wire::EncodedFrame delta6 =
      EncodeMdFrame(wire::MarketDataMessage{delta_bid}, 6);
  // Fragment the delta frame across reads as well.
  session.md_.SendBytes(std::span<const std::byte>(
      delta6.bytes.data(), delta6.size / 2));
  session.Pump();
  session.md_.SendBytes(std::span<const std::byte>(
      delta6.bytes.data() + delta6.size / 2,
      delta6.size - delta6.size / 2));

  wire::LevelDeltaMessage delta_ask;
  delta_ask.timestamp_ns = ts + 2 * kStepNs;
  delta_ask.price = kAsk;
  delta_ask.qty = 150;
  delta_ask.symbol_id = kSymA;
  delta_ask.order_count = 1;
  delta_ask.side = Side::kSell;
  delta_ask.flags = 0;
  const wire::EncodedFrame delta7 =
      EncodeMdFrame(wire::MarketDataMessage{delta_ask}, 7);

  wire::TradeMessage trade;
  trade.timestamp_ns = ts + 3 * kStepNs;
  trade.trade_id = 77;
  trade.price = 100'050;
  trade.qty = 25;
  trade.symbol_id = kSymA;
  trade.side = Side::kBuy;
  trade.flags = 0;
  const wire::EncodedFrame trade8 =
      EncodeMdFrame(wire::MarketDataMessage{trade}, 8);
  session.md_.SendBytes(
      std::span<const std::byte>(delta7.bytes.data(), delta7.size));
  session.md_.SendBytes(
      std::span<const std::byte>(trade8.bytes.data(), trade8.size));
  session.Pump();

  ASSERT_TRUE(book->IsSynced());
  EXPECT_FALSE(book->IsCrossed());
  EXPECT_EQ(book->last_sequence(), 8U);
  ASSERT_TRUE(book->BestBid().has_value());
  EXPECT_EQ(book->BestBid()->price, kBid);
  ASSERT_TRUE(book->BestAsk().has_value());
  EXPECT_EQ(book->BestAsk()->price, kAsk);
  EXPECT_EQ(book->BestAsk()->qty, 150);
  const std::vector<mm::BookLevel> bids = book->Bids();
  ASSERT_EQ(bids.size(), 2U);
  EXPECT_EQ(bids[1].price, kBid - kTick);
  EXPECT_EQ(bids[1].qty, 300);
  EXPECT_FALSE(session.maker_.kill_switch().is_tripped());
  EXPECT_EQ(session.transport_.stats().market_data_frames_received, 7U);
  EXPECT_EQ(session.transport_.stats().protocol_decode_errors, 0U);

  session.now_ns += kStepNs;
  session.maker_.StepAll(session.now_ns);
  session.Pump();
  EXPECT_EQ(session.order_.new_order_count(), 2U);
  EXPECT_EQ(session.transport_.stats().protocol_decode_errors, 0U);
}

TEST(GatewayMmE2eTest, TwoSidedQuoteCancelRejectRollbackAndRetry) {
  MmSession session(MakeTestGlobalConfig(), {MakeTestSymbolConfig(kSymA)});
  ASSERT_TRUE(session.ConnectAndLogon(MakeLogon(session.now_ns)));
  ASSERT_TRUE(session.ConnectMarketData());

  constexpr Price kBid = 100'000;
  constexpr Price kAsk = 100'100;
  session.PushSnapshot(kSymA, kBid, kAsk, kBookQty, kBookQty, 0, 1,
                       session.now_ns);
  session.Pump();
  ASSERT_TRUE(session.maker_.book(kSymA)->IsSynced());

  session.maker_.StepAll(session.now_ns);
  session.Pump();
  ASSERT_EQ(session.order_.new_order_count(), 2U);
  ASSERT_EQ(session.order_.ack_count(), 2U);
  const mm::QuoteManager* qm = session.maker_.quote_manager(kSymA);
  ASSERT_NE(qm, nullptr);
  ASSERT_EQ(qm->slot(Side::kBuy).state, mm::QuoteSlotState::kLive);
  ASSERT_EQ(qm->slot(Side::kSell).state, mm::QuoteSlotState::kLive);
  EXPECT_EQ(session.order_.resting_count(), 2U);
  EXPECT_LT(qm->slot(Side::kBuy).price, qm->slot(Side::kSell).price);
  const std::uint64_t bid_order_id = qm->slot(Side::kBuy).order_id;
  const std::uint64_t ask_order_id = qm->slot(Side::kSell).order_id;
  const Price old_bid_price = qm->slot(Side::kBuy).price;

  // Move the book up five ticks so both quote targets change.
  session.now_ns += kStepNs;
  const Price new_bid = kBid + 5 * kTick;
  const Price new_ask = kAsk + 5 * kTick;
  session.PushLevelDelta(kSymA, Side::kBuy, kBid, 0, wire::kMarketDeleteFlag,
                         1, session.now_ns);
  session.PushLevelDelta(kSymA, Side::kSell, kAsk, 0,
                         wire::kMarketDeleteFlag, 2, session.now_ns);
  session.PushLevelDelta(kSymA, Side::kBuy, new_bid, kBookQty, 0, 3,
                         session.now_ns);
  session.PushLevelDelta(kSymA, Side::kSell, new_ask, kBookQty, 0, 4,
                         session.now_ns);
  session.Pump();
  ASSERT_TRUE(session.maker_.book(kSymA)->IsSynced());
  ASSERT_EQ(session.maker_.book(kSymA)->last_sequence(), 4U);

  // Gateway rejects the first cancel attempt for both sides.
  session.order_.SetRejectAllCancels(true);
  session.now_ns += kStepNs;
  session.maker_.StepAll(session.now_ns);
  session.Pump();
  ASSERT_EQ(session.order_.cancel_order_count(), 2U);
  EXPECT_EQ(session.order_.cancel_reject_count(), 2U);
  EXPECT_EQ(session.order_.resting_count(), 2U);
  EXPECT_TRUE(session.order_.has_resting(bid_order_id));
  EXPECT_TRUE(session.order_.has_resting(ask_order_id));
  EXPECT_GE(session.adapter_.cancel_rejects, 2U);
  // CancelReject rolls both slots back to kLive with the original orders.
  EXPECT_EQ(qm->slot(Side::kBuy).state, mm::QuoteSlotState::kLive);
  EXPECT_EQ(qm->slot(Side::kSell).state, mm::QuoteSlotState::kLive);
  EXPECT_EQ(qm->slot(Side::kBuy).order_id, bid_order_id);
  EXPECT_EQ(qm->slot(Side::kSell).order_id, ask_order_id);
  EXPECT_EQ(qm->slot(Side::kBuy).price, old_bid_price);

  // Allow cancels; the next quote cycle must retry and clear both slots.
  session.order_.SetRejectAllCancels(false);
  session.now_ns += kStepNs;
  session.maker_.StepAll(session.now_ns);
  session.Pump();
  EXPECT_EQ(session.order_.cancel_order_count(), 4U);
  EXPECT_EQ(session.order_.cancel_acked_count(), 2U);
  EXPECT_EQ(session.order_.resting_count(), 0U);
  EXPECT_EQ(qm->slot(Side::kBuy).state, mm::QuoteSlotState::kIdle);
  EXPECT_EQ(qm->slot(Side::kSell).state, mm::QuoteSlotState::kIdle);

  // Quoting resumes cleanly at the new prices.
  session.now_ns += kStepNs;
  session.maker_.StepAll(session.now_ns);
  session.Pump();
  ASSERT_EQ(qm->slot(Side::kBuy).state, mm::QuoteSlotState::kLive);
  ASSERT_EQ(qm->slot(Side::kSell).state, mm::QuoteSlotState::kLive);
  EXPECT_EQ(session.order_.new_order_count(), 4U);
  EXPECT_EQ(session.order_.resting_count(), 2U);
  EXPECT_NE(qm->slot(Side::kBuy).price, old_bid_price);
  EXPECT_LT(qm->slot(Side::kBuy).price, qm->slot(Side::kSell).price);
  EXPECT_EQ(session.transport_.stats().protocol_decode_errors, 0U);
}

TEST(GatewayMmE2eTest, OrderDisconnectReconnectResendReplayConverges) {
  MmSession session(MakeTestGlobalConfig(), {MakeTestSymbolConfig(kSymA)});
  ASSERT_TRUE(session.ConnectAndLogon(MakeLogon(session.now_ns)));
  ASSERT_TRUE(session.ConnectMarketData());

  constexpr Price kBid = 100'000;
  constexpr Price kAsk = 100'100;
  session.PushSnapshot(kSymA, kBid, kAsk, kBookQty, kBookQty, 0, 1,
                       session.now_ns);
  session.Pump();
  ASSERT_TRUE(session.maker_.book(kSymA)->IsSynced());
  session.maker_.StepAll(session.now_ns);
  session.Pump();

  const mm::QuoteManager* qm = session.maker_.quote_manager(kSymA);
  ASSERT_NE(qm, nullptr);
  ASSERT_EQ(qm->slot(Side::kBuy).state, mm::QuoteSlotState::kLive);
  ASSERT_EQ(qm->slot(Side::kSell).state, mm::QuoteSlotState::kLive);
  ASSERT_EQ(session.order_.resting_count(), 2U);
  const mm::QuoteSlotSnapshot bid_slot = qm->slot(Side::kBuy);
  const mm::QuoteSlotSnapshot ask_slot = qm->slot(Side::kSell);
  const Qty bid_qty =
      bid_slot.leaves_qty > 0 ? bid_slot.leaves_qty : bid_slot.qty;
  const Qty ask_qty =
      ask_slot.leaves_qty > 0 ? ask_slot.leaves_qty : ask_slot.qty;
  ASSERT_GT(bid_qty, 0);
  ASSERT_GT(ask_qty, 0);

  // Server drops the order connection; transport observes EOF on Poll.
  session.order_.DropClient();
  session.Pump();
  EXPECT_FALSE(session.transport_.IsOrderConnected());
  EXPECT_TRUE(session.transport_.IsMarketDataConnected());
  EXPECT_EQ(session.adapter_.disconnects, 1U);
  EXPECT_EQ(session.adapter_.gapped_messages, 0U);

  // While disconnected, the taker fully fills both resting quotes. The
  // gateway caches both ExecReports but cannot transmit them.
  session.now_ns += kStepNs;
  const std::size_t fills_ask = session.order_.TakerAggress(
      kSymA, Side::kBuy, ask_slot.price + 5 * kTick, ask_qty,
      session.now_ns);
  const std::size_t fills_bid = session.order_.TakerAggress(
      kSymA, Side::kSell, bid_slot.price - 5 * kTick, bid_qty,
      session.now_ns);
  ASSERT_EQ(fills_ask, 1U);
  ASSERT_EQ(fills_bid, 1U);
  EXPECT_EQ(session.order_.resting_count(), 0U);
  EXPECT_EQ(session.order_.fill_count(), 2U);
  const std::uint64_t seq_before_reconnect =
      session.adapter_.applied_sequence;
  EXPECT_GT(session.order_.last_output_sequence(), seq_before_reconnect);

  // Reconnect on the same logical session; re-logon continues outbound seq.
  session.now_ns += kStepNs;
  ASSERT_TRUE(session.transport_.ReconnectOrder());
  ASSERT_TRUE(session.PumpUntil([&] {
    return session.transport_.IsOrderConnected() &&
           session.order_.IsConnected();
  }));
  ASSERT_TRUE(session.transport_.SendLogon(MakeLogon(session.now_ns)));
  session.Pump();
  ASSERT_TRUE(session.PumpUntil([&] {
    return session.adapter_.applied_sequence ==
               session.order_.last_output_sequence() &&
           !session.adapter_.has_pending_held() &&
           session.maker_.recovery_state() == mm::RecoveryState::kNormal;
  }));

  EXPECT_EQ(session.adapter_.connects, 2U);
  EXPECT_GT(session.order_.resend_request_count(), 0U);
  EXPECT_GT(session.order_.replayed_frame_count(), 0U);
  EXPECT_GT(session.adapter_.gapped_messages, 0U);

  // Exact state convergence with zero orphan orders.
  EXPECT_EQ(session.maker_.recovery_state(), mm::RecoveryState::kNormal);
  EXPECT_FALSE(session.adapter_.has_pending_held());
  EXPECT_EQ(qm->slot(Side::kBuy).state, mm::QuoteSlotState::kIdle);
  EXPECT_EQ(qm->slot(Side::kSell).state, mm::QuoteSlotState::kIdle);
  EXPECT_EQ(qm->position(), 0);
  EXPECT_EQ(session.maker_.pnl_tracker(kSymA)->position(), 0);
  EXPECT_EQ(session.order_.resting_count(), 0U);
  EXPECT_EQ(session.order_.cancel_reject_count(), 0U);

  // Quoting resumes and matches the gateway book with no orphans.
  session.now_ns += kStepNs;
  session.maker_.StepAll(session.now_ns);
  session.Pump();
  EXPECT_EQ(qm->slot(Side::kBuy).state, mm::QuoteSlotState::kLive);
  EXPECT_EQ(qm->slot(Side::kSell).state, mm::QuoteSlotState::kLive);
  EXPECT_EQ(session.order_.new_order_count(), 4U);
  EXPECT_EQ(session.order_.resting_count(), 2U);
  EXPECT_TRUE(session.order_.has_resting(qm->slot(Side::kBuy).order_id));
  EXPECT_TRUE(session.order_.has_resting(qm->slot(Side::kSell).order_id));
  EXPECT_EQ(session.transport_.stats().protocol_decode_errors, 0U);
}

TEST(GatewayMmE2eTest, NoiseTakerTenThousandInteractionsZeroCrossZeroErrors) {
  mm::MultiSymbolConfig global = MakeTestGlobalConfig();
  global.kill_switch.max_loss = 1e15;
  mm::SymbolConfig symbol_a = MakeTestSymbolConfig(kSymA, 5000, 4000, 100);
  mm::SymbolConfig symbol_b = MakeTestSymbolConfig(kSymB, 5000, 4000, 100);
  for (mm::SymbolConfig* symbol : {&symbol_a, &symbol_b}) {
    symbol->throttler.max_cancel_ratio_bps = 10001;
    symbol->throttler.max_cancels_per_window = 0;
    symbol->throttler.min_reprice_ticks = 1;
    symbol->throttler.window_ns = 1'000'000'000ULL;
  }

  MmSession session(std::move(global), {symbol_a, symbol_b});
  ASSERT_TRUE(session.ConnectAndLogon(MakeLogon(session.now_ns)));
  ASSERT_TRUE(session.ConnectMarketData());

  Price bids[2] = {100'000, 200'000};
  Price asks[2] = {100'100, 200'100};
  const SymbolId symbols[2] = {kSymA, kSymB};
  for (int index = 0; index < 2; ++index) {
    session.PushSnapshot(symbols[index], bids[index], asks[index], 1000,
                         1000, 0, static_cast<std::uint64_t>(index + 1),
                         session.now_ns);
  }
  session.Pump();
  for (const SymbolId symbol_id : symbols) {
    ASSERT_TRUE(session.maker_.book(symbol_id)->IsSynced());
  }
  session.maker_.StepAll(session.now_ns);
  session.Pump();
  ASSERT_EQ(session.order_.new_order_count(), 4U);
  ASSERT_EQ(session.order_.resting_count(), 4U);

  std::mt19937_64 rng(0xC0FFEE5EEDULL);
  std::uint64_t feed_sequence = 0;
  std::uint64_t md_trade_id = 0;
  constexpr std::size_t kTargetInteractions = 10'000;
  constexpr int kMaxTicks = 20'000;
  std::size_t interactions = 0;
  int ticks = 0;
  for (; ticks < kMaxTicks; ++ticks) {
    if (session.maker_.kill_switch().is_tripped()) {
      break;
    }
    session.now_ns += kStepNs;
    const std::uint64_t now = session.now_ns;

    // Deterministic mean-reverting book random walk. Both old levels are
    // deleted before new levels are inserted so the mirror never crosses.
    for (int index = 0; index < 2; ++index) {
      int step = static_cast<int>(rng() % 3ULL) - 1;
      const Price next_bid = bids[index] + static_cast<Price>(step) * kTick;
      if (next_bid < 20'000 || next_bid > 800'000) {
        step = 0;
      }
      if (step != 0) {
        const Price next_ask = next_bid + kTick;
        session.PushLevelDelta(symbols[index], Side::kBuy, bids[index], 0,
                               wire::kMarketDeleteFlag, ++feed_sequence, now);
        session.PushLevelDelta(symbols[index], Side::kSell, asks[index], 0,
                               wire::kMarketDeleteFlag, ++feed_sequence, now);
        session.PushLevelDelta(symbols[index], Side::kBuy, next_bid, 1000, 0,
                               ++feed_sequence, now);
        session.PushLevelDelta(symbols[index], Side::kSell, next_ask, 1000, 0,
                               ++feed_sequence, now);
        bids[index] = next_bid;
        asks[index] = next_ask;
      }
    }
    {
      const int index = static_cast<int>(rng() % 2ULL);
      const Side side = (rng() & 1ULL) != 0 ? Side::kBuy : Side::kSell;
      wire::TradeMessage trade;
      trade.timestamp_ns = now;
      trade.trade_id = ++md_trade_id;
      trade.price = side == Side::kBuy ? asks[index] : bids[index];
      trade.qty = 10;
      trade.symbol_id = symbols[index];
      trade.side = side;
      trade.flags = 0;
      session.SendMd(wire::MarketDataMessage{trade}, ++feed_sequence);
    }

    // Deterministic noise-taker aggressions against the gateway book.
    for (int index = 0; index < 2; ++index) {
      if ((rng() % 10ULL) < 7ULL) {
        const bool taker_buys = (rng() & 1ULL) != 0;
        const Qty qty = 20 + static_cast<Qty>(rng() % 100ULL);
        const Price limit =
            taker_buys ? asks[index] + 50 * kTick
                       : bids[index] - 50 * kTick;
        (void)session.order_.TakerAggress(
            symbols[index], taker_buys ? Side::kBuy : Side::kSell, limit,
            qty, now);
      }
    }

    // Deliver market data and taker fills to the strategy first.
    session.Pump();
    // Strategy reacts to the new book/inventory and quotes.
    session.maker_.StepAll(now);
    // Deliver strategy orders/cancels and gateway responses.
    session.Pump();

    interactions = session.order_.new_order_count() +
                   session.order_.cancel_order_count() +
                   session.order_.fill_count();
    if (interactions >= kTargetInteractions) {
      break;
    }
  }

  session.Pump();
  EXPECT_GE(interactions, kTargetInteractions);
  EXPECT_LT(ticks, kMaxTicks);
  EXPECT_GT(session.order_.fill_count(), 1000U);
  EXPECT_GT(session.order_.new_order_count(), 1000U);
  EXPECT_GT(session.order_.cancel_order_count(), 1000U);
  EXPECT_FALSE(session.maker_.kill_switch().is_tripped());
  EXPECT_EQ(session.maker_.recovery_state(), mm::RecoveryState::kNormal);
  EXPECT_FALSE(session.adapter_.has_pending_held());
  EXPECT_EQ(session.adapter_.applied_sequence,
            session.order_.last_output_sequence());
  EXPECT_EQ(session.transport_.stats().protocol_decode_errors, 0U);
  EXPECT_EQ(session.order_.protocol_decode_errors(), 0U);
  EXPECT_EQ(session.order_.encode_errors(), 0U);
  EXPECT_EQ(session.order_.self_trade_crosses(), 0U);
  EXPECT_EQ(session.order_.new_order_reject_count(), 0U);

  std::size_t live_slots = 0;
  for (const SymbolId symbol_id : symbols) {
    const mm::QuoteManager* qm = session.maker_.quote_manager(symbol_id);
    ASSERT_NE(qm, nullptr);
    const mm::PositionAndPnlTracker* tracker =
        session.maker_.pnl_tracker(symbol_id);
    ASSERT_NE(tracker, nullptr);
    EXPECT_EQ(qm->position(), tracker->position());
    EXPECT_LE(std::abs(qm->position()), 5000);
    EXPECT_TRUE(RiskFinite(session.maker_, symbol_id));
    for (const Side side : {Side::kBuy, Side::kSell}) {
      const mm::QuoteSlotSnapshot& slot = qm->slot(side);
      EXPECT_TRUE(slot.state == mm::QuoteSlotState::kLive ||
                  slot.state == mm::QuoteSlotState::kIdle)
          << "symbol=" << symbol_id
          << " state=" << static_cast<int>(slot.state);
      if (slot.state == mm::QuoteSlotState::kLive) {
        ++live_slots;
        const LoopbackOrderGateway::RestingOrder* resting =
            session.order_.find_resting(slot.order_id);
        ASSERT_NE(resting, nullptr);
        EXPECT_EQ(resting->symbol_id, symbol_id);
        EXPECT_EQ(resting->side, side);
        EXPECT_EQ(resting->price, slot.price);
        EXPECT_EQ(resting->leaves_qty, slot.leaves_qty);
      }
    }
  }
  EXPECT_EQ(session.order_.resting_count(), live_slots);
}

class RecordingTransportListener final : public mm::IStrategyEventListener {
 public:
  enum class Event : std::uint8_t { kConnected, kOrderMessage, kDisconnected };

  void OnMarketData(const wire::MarketDataMessage&, std::uint64_t) override {}
  void OnOrderMessage(const wire::OrderMessage&, std::uint64_t) override {
    events.push_back(Event::kOrderMessage);
  }
  void OnConnected() override { events.push_back(Event::kConnected); }
  void OnDisconnected() override { events.push_back(Event::kDisconnected); }

  bool disconnected() const {
    return !events.empty() && events.back() == Event::kDisconnected;
  }

  std::vector<Event> events;
};

TEST(GatewayMmE2eTest, FinalFrameBeforePeerEofDeliveredBeforeDisconnect) {
  int listen_fd = -1;
  std::uint16_t port = 0;
  ASSERT_TRUE(OpenLoopbackListener(listen_fd, port));
  mm::LiveGatewayTransport transport("127.0.0.1", port);
  RecordingTransportListener listener;
  transport.SetListener(&listener);
  ASSERT_TRUE(transport.ConnectOrder());
  const int peer_fd = AcceptLoopbackClient(listen_fd);
  ::close(listen_fd);
  ASSERT_GE(peer_fd, 0);

  wire::ExecReportMessage report;
  report.order_id = 11;
  report.timestamp_ns = 1000;
  report.account_id = kAccount;
  report.price = 100'000;
  report.qty = 10;
  report.exec_price = 100'000;
  report.exec_qty = 10;
  report.leaves_qty = 0;
  report.symbol_id = kSymA;
  report.side = Side::kBuy;
  report.order_type = trading::OrderType::kLimit;
  report.exec_type = wire::ExecType::kFill;
  const wire::EncodeResult encoded =
      wire::EncodeOrderMessage(wire::OrderMessage{report}, 1);
  ASSERT_TRUE(encoded.ok());
  ASSERT_EQ(::send(peer_fd, encoded.frame.bytes.data(), encoded.frame.size, 0),
            static_cast<ssize_t>(encoded.frame.size));
  ::close(peer_fd);

  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(2000);
  while (!listener.disconnected() &&
         std::chrono::steady_clock::now() < deadline) {
    (void)transport.Poll(16);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  ASSERT_EQ(listener.events.size(), 3U);
  EXPECT_EQ(listener.events[0], RecordingTransportListener::Event::kConnected);
  EXPECT_EQ(listener.events[1],
            RecordingTransportListener::Event::kOrderMessage);
  EXPECT_EQ(listener.events[2],
            RecordingTransportListener::Event::kDisconnected);
  EXPECT_FALSE(transport.IsOrderConnected());
  EXPECT_EQ(transport.stats().order_frames_received, 1U);
  EXPECT_EQ(transport.stats().protocol_decode_errors, 0U);
}

TEST(GatewayMmE2eTest, MalformedFrameIncrementsErrorAndClosesCleanly) {
  int listen_fd = -1;
  std::uint16_t port = 0;
  ASSERT_TRUE(OpenLoopbackListener(listen_fd, port));
  mm::LiveGatewayTransport transport("127.0.0.1", port);
  RecordingTransportListener listener;
  transport.SetListener(&listener);
  ASSERT_TRUE(transport.ConnectOrder());
  const int peer_fd = AcceptLoopbackClient(listen_fd);
  ::close(listen_fd);
  ASSERT_GE(peer_fd, 0);

  wire::EncodeResult encoded = wire::EncodeOrderMessage(
      wire::OrderMessage{wire::ExecReportMessage{}}, 1);
  ASSERT_TRUE(encoded.ok());
  encoded.frame.bytes[wire::kWireChecksumOffset] ^= std::byte{0xFF};
  ASSERT_EQ(::send(peer_fd, encoded.frame.bytes.data(), encoded.frame.size, 0),
            static_cast<ssize_t>(encoded.frame.size));
  ::close(peer_fd);

  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(2000);
  while (!listener.disconnected() &&
         std::chrono::steady_clock::now() < deadline) {
    (void)transport.Poll(16);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  EXPECT_FALSE(transport.IsOrderConnected());
  EXPECT_EQ(transport.stats().protocol_decode_errors, 1U);
  EXPECT_EQ(transport.stats().order_frames_received, 0U);
  ASSERT_EQ(listener.events.size(), 2U);
  EXPECT_EQ(listener.events[0], RecordingTransportListener::Event::kConnected);
  EXPECT_EQ(listener.events[1],
            RecordingTransportListener::Event::kDisconnected);
}

}  // namespace
