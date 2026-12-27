#include "mm/strategy_client.h"

#include <chrono>
#include <utility>

namespace mm {

namespace {

using gateway::wire::CancelOrderMessage;
using gateway::wire::HeartbeatMessage;
using gateway::wire::LogonMessage;
using gateway::wire::MarketDataMessage;
using gateway::wire::NewOrderMessage;
using gateway::wire::OrderMessage;
using gateway::wire::ResendRequestMessage;
using gateway::wire::TestRequestMessage;

constexpr std::uint64_t kLogonRetryBackoffNs = 50'000'000ULL;

template <typename Message>
StrategyOutboundCommand MakeOutbound(StrategyOutboundKind kind,
                                     const Message& message) {
  StrategyOutboundCommand command;
  command.kind = kind;
  command.payload = message;
  return command;
}

}  // namespace

StrategyClient::StrategyClient(StrategyClientConfig config,
                               IStrategyTransport& transport,
                               SubscribeCallback on_subscribe)
    : config_(std::move(config)),
      transport_(transport),
      on_subscribe_(std::move(on_subscribe)),
      inbound_queue_(std::make_unique<InboundQueue>()),
      outbound_queue_(std::make_unique<OutboundQueue>()) {}

StrategyClient::~StrategyClient() { Stop(); }

bool StrategyClient::Start() {
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  if (config_.queue_capacity < 2 ||
      (config_.queue_capacity & (config_.queue_capacity - 1)) != 0 ||
      config_.queue_capacity > kQueueCapacity || config_.io_poll_batch == 0) {
    return false;
  }
  if (running_.load(std::memory_order_acquire) || io_thread_.joinable()) {
    return false;
  }
  ClearQueues();
  last_heartbeat_ns_ = 0;
  state_.store(ClientSessionState::kStarting, std::memory_order_release);
  running_.store(true, std::memory_order_release);
  try {
    io_thread_ = std::thread([this] { IoLoop(); });
  } catch (...) {
    running_.store(false, std::memory_order_release);
    state_.store(ClientSessionState::kStopped, std::memory_order_release);
    return false;
  }
  return true;
}

void StrategyClient::Stop() noexcept {
  if (io_thread_id_.load(std::memory_order_acquire) ==
      std::this_thread::get_id()) {
    running_.store(false, std::memory_order_release);
    return;
  }
  std::lock_guard<std::mutex> lock(lifecycle_mutex_);
  const bool was_running =
      running_.exchange(false, std::memory_order_acq_rel);
  if (io_thread_.joinable()) {
    if (was_running) {
      state_.store(ClientSessionState::kStopping, std::memory_order_release);
    }
    try {
      io_thread_.join();
    } catch (...) {
    }
  }
  ClearQueues();
  state_.store(ClientSessionState::kStopped, std::memory_order_release);
}

bool StrategyClient::IsRunning() const noexcept {
  return running_.load(std::memory_order_acquire);
}

ClientSessionState StrategyClient::state() const noexcept {
  return state_.load(std::memory_order_acquire);
}

StrategyClientStats StrategyClient::stats() const noexcept {
  StrategyClientStats snapshot;
  snapshot.inbound_enqueued = inbound_enqueued_.load(std::memory_order_relaxed);
  snapshot.inbound_dropped = inbound_dropped_.load(std::memory_order_relaxed);
  snapshot.inbound_processed =
      inbound_processed_.load(std::memory_order_relaxed);
  snapshot.outbound_enqueued =
      outbound_enqueued_.load(std::memory_order_relaxed);
  snapshot.outbound_dropped =
      outbound_dropped_.load(std::memory_order_relaxed);
  snapshot.outbound_sent = outbound_sent_.load(std::memory_order_relaxed);
  snapshot.outbound_send_failed =
      outbound_send_failed_.load(std::memory_order_relaxed);
  snapshot.heartbeats_sent =
      heartbeats_sent_.load(std::memory_order_relaxed);
  snapshot.polls = polls_.load(std::memory_order_relaxed);
  return snapshot;
}

std::size_t StrategyClient::DrainInbound(IStrategyEventListener& listener,
                                         std::size_t max_events) {
  std::size_t processed = 0;
  StrategyInboundEvent event;
  while (processed < max_events && inbound_queue_->TryPop(event)) {
    switch (event.kind) {
      case StrategyInboundKind::kConnected:
        listener.OnConnected();
        break;
      case StrategyInboundKind::kDisconnected:
        listener.OnDisconnected();
        break;
      case StrategyInboundKind::kMarketData:
        if (const auto* message =
                std::get_if<MarketDataMessage>(&event.payload)) {
          listener.OnMarketData(*message, event.sequence);
        }
        break;
      case StrategyInboundKind::kOrderMessage:
        if (const auto* message =
                std::get_if<OrderMessage>(&event.payload)) {
          listener.OnOrderMessage(*message, event.sequence);
        }
        break;
    }
    inbound_processed_.fetch_add(1, std::memory_order_relaxed);
    ++processed;
  }
  return processed;
}

bool StrategyClient::SubmitLogon(const LogonMessage& message) {
  return EnqueueOutbound(MakeOutbound(StrategyOutboundKind::kLogon, message));
}

bool StrategyClient::SubmitHeartbeat(const HeartbeatMessage& message) {
  return EnqueueOutbound(
      MakeOutbound(StrategyOutboundKind::kHeartbeat, message));
}

bool StrategyClient::SubmitTestRequest(const TestRequestMessage& message) {
  return EnqueueOutbound(
      MakeOutbound(StrategyOutboundKind::kTestRequest, message));
}

bool StrategyClient::SubmitResendRequest(const ResendRequestMessage& message) {
  return EnqueueOutbound(
      MakeOutbound(StrategyOutboundKind::kResendRequest, message));
}

bool StrategyClient::SubmitNewOrder(const NewOrderMessage& message) {
  return EnqueueOutbound(
      MakeOutbound(StrategyOutboundKind::kNewOrder, message));
}

bool StrategyClient::SubmitCancelOrder(const CancelOrderMessage& message) {
  return EnqueueOutbound(
      MakeOutbound(StrategyOutboundKind::kCancelOrder, message));
}

bool StrategyClient::SubmitSubscribe(trading::SymbolId symbol_id) {
  StrategyOutboundCommand command;
  command.kind = StrategyOutboundKind::kSubscribe;
  command.payload = symbol_id;
  return EnqueueOutbound(std::move(command));
}

void StrategyClient::OnMarketData(const MarketDataMessage& message,
                                  std::uint64_t sequence) {
  StrategyInboundEvent event;
  event.kind = StrategyInboundKind::kMarketData;
  event.sequence = sequence;
  event.recv_time_ns = NowNs();
  event.payload = message;
  PushInboundEvent(std::move(event));
}

void StrategyClient::OnOrderMessage(const OrderMessage& message,
                                    std::uint64_t sequence) {
  StrategyInboundEvent event;
  event.kind = StrategyInboundKind::kOrderMessage;
  event.sequence = sequence;
  event.recv_time_ns = NowNs();
  event.payload = message;
  PushInboundEvent(std::move(event));
}

std::uint64_t StrategyClient::NowNs() noexcept {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

void StrategyClient::PushInboundEvent(StrategyInboundEvent&& event) noexcept {
  if (inbound_queue_->TryPush(std::move(event))) {
    inbound_enqueued_.fetch_add(1, std::memory_order_relaxed);
  } else {
    inbound_dropped_.fetch_add(1, std::memory_order_relaxed);
  }
}

bool StrategyClient::EnqueueOutbound(StrategyOutboundCommand&& command) {
  if (!running_.load(std::memory_order_acquire)) {
    return false;
  }
  if (!outbound_queue_->TryPush(std::move(command))) {
    outbound_dropped_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  outbound_enqueued_.fetch_add(1, std::memory_order_relaxed);
  return true;
}

void StrategyClient::SetStateIfRunning(ClientSessionState next) noexcept {
  ClientSessionState expected = state_.load(std::memory_order_acquire);
  while (expected != ClientSessionState::kStopping &&
         expected != ClientSessionState::kStopped) {
    if (state_.compare_exchange_weak(expected, next,
                                     std::memory_order_acq_rel,
                                     std::memory_order_acquire)) {
      return;
    }
  }
}

void StrategyClient::ClearQueues() noexcept {
  StrategyInboundEvent event;
  while (inbound_queue_->TryPop(event)) {
  }
  StrategyOutboundCommand command;
  while (outbound_queue_->TryPop(command)) {
  }
}

void StrategyClient::IoLoop() noexcept {
  io_thread_id_.store(std::this_thread::get_id(), std::memory_order_release);

  bool transport_connected = false;
  bool logon_sent = false;
  std::uint64_t last_logon_attempt_ns = 0;
  std::size_t next_subscribe_index = 0;
  std::uint64_t link_sequence = 0;

  while (running_.load(std::memory_order_acquire)) {
    bool did_work = false;

    const bool connected = transport_.IsConnected();
    if (connected && !transport_connected) {
      transport_connected = true;
      logon_sent = false;
      last_logon_attempt_ns = 0;
      next_subscribe_index = 0;
      did_work = true;

      StrategyInboundEvent event;
      event.kind = StrategyInboundKind::kConnected;
      event.sequence = ++link_sequence;
      event.recv_time_ns = NowNs();
      PushInboundEvent(std::move(event));

      if (running_.load(std::memory_order_acquire)) {
        SetStateIfRunning(ClientSessionState::kConnected);
      }
    } else if (!connected && transport_connected) {
      transport_connected = false;
      logon_sent = false;
      last_logon_attempt_ns = 0;
      next_subscribe_index = 0;
      did_work = true;

      StrategyInboundEvent event;
      event.kind = StrategyInboundKind::kDisconnected;
      event.sequence = ++link_sequence;
      event.recv_time_ns = NowNs();
      PushInboundEvent(std::move(event));

      if (running_.load(std::memory_order_acquire)) {
        SetStateIfRunning(ClientSessionState::kStarting);
      }
    }

    if (connected && !logon_sent &&
        running_.load(std::memory_order_acquire)) {
      const std::uint64_t now_ns = NowNs();
      if (last_logon_attempt_ns == 0 ||
          (now_ns >= last_logon_attempt_ns &&
           now_ns - last_logon_attempt_ns >= kLogonRetryBackoffNs)) {
        last_logon_attempt_ns = now_ns;
        did_work = true;
        if (SendConfiguredLogon(now_ns) &&
            running_.load(std::memory_order_acquire)) {
          logon_sent = true;
          SetStateIfRunning(ClientSessionState::kLoggedOn);
        }
      }
    }

    while (connected && logon_sent && running_.load(std::memory_order_acquire) &&
           next_subscribe_index < config_.subscribe_symbols.size()) {
      if (!InvokeSubscribe(config_.subscribe_symbols[next_subscribe_index])) {
        outbound_send_failed_.fetch_add(1, std::memory_order_relaxed);
      }
      ++next_subscribe_index;
      did_work = true;
    }

    const std::size_t polled = transport_.Poll(config_.io_poll_batch);
    polls_.fetch_add(1, std::memory_order_relaxed);
    if (polled > 0) {
      did_work = true;
    }

    const std::uint64_t drained =
        DrainOutbound(NowNs(), config_.io_poll_batch);
    if (drained > 0) {
      did_work = true;
    }

    bool heartbeat_sent = false;
    if (transport_connected && config_.heartbeat_interval_ms > 0 &&
        state_.load(std::memory_order_acquire) ==
            ClientSessionState::kLoggedOn) {
      const std::uint64_t interval_ns =
          static_cast<std::uint64_t>(config_.heartbeat_interval_ms) *
          1'000'000ULL;
      const std::uint64_t now_ns = NowNs();
      if (now_ns >= last_heartbeat_ns_ &&
          now_ns - last_heartbeat_ns_ >= interval_ns) {
        HeartbeatMessage heartbeat;
        heartbeat.session_id = config_.session_id;
        heartbeat.timestamp_ns = now_ns;
        if (transport_.SendHeartbeat(heartbeat)) {
          heartbeats_sent_.fetch_add(1, std::memory_order_relaxed);
          heartbeat_sent = true;
        }
        last_heartbeat_ns_ = now_ns;
      }
    }
    if (heartbeat_sent) {
      did_work = true;
    }

    if (!did_work) {
      std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
  }

  if (transport_.IsConnected()) {
    DrainOutbound(NowNs(), 0);
  }
  io_thread_id_.store(std::thread::id{}, std::memory_order_release);
}

std::size_t StrategyClient::DrainOutbound(std::uint64_t now_ns,
                                          std::size_t max_commands) noexcept {
  std::size_t dispatched = 0;
  StrategyOutboundCommand command;
  while ((max_commands == 0 || dispatched < max_commands) &&
         outbound_queue_->TryPop(command)) {
    DispatchOutbound(command, now_ns);
    ++dispatched;
  }
  return dispatched;
}

void StrategyClient::DispatchOutbound(
    const StrategyOutboundCommand& command, std::uint64_t now_ns) noexcept {
  switch (command.kind) {
    case StrategyOutboundKind::kLogon:
      if (const auto* message =
              std::get_if<LogonMessage>(&command.payload)) {
        if (transport_.SendLogon(*message)) {
          outbound_sent_.fetch_add(1, std::memory_order_relaxed);
          if (running_.load(std::memory_order_acquire)) {
            last_heartbeat_ns_ = now_ns;
            SetStateIfRunning(ClientSessionState::kLoggedOn);
          }
        } else {
          outbound_send_failed_.fetch_add(1, std::memory_order_relaxed);
        }
      }
      break;
    case StrategyOutboundKind::kHeartbeat:
      if (const auto* message =
              std::get_if<HeartbeatMessage>(&command.payload)) {
        if (transport_.SendHeartbeat(*message)) {
          outbound_sent_.fetch_add(1, std::memory_order_relaxed);
          heartbeats_sent_.fetch_add(1, std::memory_order_relaxed);
        } else {
          outbound_send_failed_.fetch_add(1, std::memory_order_relaxed);
        }
      }
      break;
    case StrategyOutboundKind::kTestRequest:
      if (const auto* message =
              std::get_if<TestRequestMessage>(&command.payload)) {
        if (transport_.SendTestRequest(*message)) {
          outbound_sent_.fetch_add(1, std::memory_order_relaxed);
        } else {
          outbound_send_failed_.fetch_add(1, std::memory_order_relaxed);
        }
      }
      break;
    case StrategyOutboundKind::kResendRequest:
      if (const auto* message =
              std::get_if<ResendRequestMessage>(&command.payload)) {
        if (transport_.SendResendRequest(*message)) {
          outbound_sent_.fetch_add(1, std::memory_order_relaxed);
        } else {
          outbound_send_failed_.fetch_add(1, std::memory_order_relaxed);
        }
      }
      break;
    case StrategyOutboundKind::kNewOrder:
      if (const auto* message =
              std::get_if<NewOrderMessage>(&command.payload)) {
        if (transport_.SendNewOrder(*message)) {
          outbound_sent_.fetch_add(1, std::memory_order_relaxed);
        } else {
          outbound_send_failed_.fetch_add(1, std::memory_order_relaxed);
        }
      }
      break;
    case StrategyOutboundKind::kCancelOrder:
      if (const auto* message =
              std::get_if<CancelOrderMessage>(&command.payload)) {
        if (transport_.SendCancelOrder(*message)) {
          outbound_sent_.fetch_add(1, std::memory_order_relaxed);
        } else {
          outbound_send_failed_.fetch_add(1, std::memory_order_relaxed);
        }
      }
      break;
    case StrategyOutboundKind::kSubscribe:
      if (const auto* symbol =
              std::get_if<trading::SymbolId>(&command.payload)) {
        if (!transport_.IsConnected()) {
          outbound_send_failed_.fetch_add(1, std::memory_order_relaxed);
          break;
        }
        if (InvokeSubscribe(*symbol)) {
          outbound_sent_.fetch_add(1, std::memory_order_relaxed);
        } else {
          outbound_send_failed_.fetch_add(1, std::memory_order_relaxed);
        }
      }
      break;
  }
}

bool StrategyClient::SendConfiguredLogon(std::uint64_t now_ns) noexcept {
  LogonMessage message;
  message.session_id = config_.session_id;
  message.timestamp_ns = now_ns;
  message.heartbeat_interval_ms = config_.heartbeat_interval_ms;
  message.username = config_.username;
  message.password = config_.password;
  if (!transport_.SendLogon(message)) {
    outbound_send_failed_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  last_heartbeat_ns_ = now_ns;
  return true;
}

bool StrategyClient::InvokeSubscribe(trading::SymbolId symbol_id) noexcept {
  if (!on_subscribe_) {
    return true;
  }
  try {
    return on_subscribe_(symbol_id);
  } catch (...) {
    return false;
  }
}

}  // namespace mm
