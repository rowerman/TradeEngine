#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "gateway/protocol/md_wire.h"
#include "gateway/protocol/order_wire.h"
#include "mm/strategy_client.h"
#include "mm/transport.h"
#include "trading_common/types.h"

namespace {

using namespace std::chrono_literals;

using mm::ClientSessionState;
using mm::StrategyClient;
using mm::StrategyClientConfig;
using trading::Side;
using trading::SymbolId;

using gateway::wire::CancelOrderMessage;
using gateway::wire::ExecReportMessage;
using gateway::wire::ExecType;
using gateway::wire::HeartbeatMessage;
using gateway::wire::LevelDeltaMessage;
using gateway::wire::LogonMessage;
using gateway::wire::MarketDataMessage;
using gateway::wire::NewOrderMessage;
using gateway::wire::OrderMessage;
using gateway::wire::ResendRequestMessage;
using gateway::wire::TestRequestMessage;

static_assert(sizeof(mm::StrategyClient) < 4096,
              "StrategyClient must stay small on the stack");

template <typename Predicate>
bool WaitFor(Predicate&& predicate, std::chrono::milliseconds timeout = 5000ms) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(1ms);
  }
  return predicate();
}

class LoopbackTransport final : public mm::IStrategyTransport {
 public:
  struct QueuedInbound {
    bool is_market_data{false};
    MarketDataMessage market_data{};
    OrderMessage order_message{};
  };

  void SetListener(mm::IStrategyEventListener* listener) { listener_ = listener; }
  void SetConnected(bool connected) {
    connected_.store(connected, std::memory_order_release);
  }
  void SetAutoEcho(bool auto_echo) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto_echo_ = auto_echo;
  }
  void SetFailLogons(int count) {
    fail_logons_.store(count, std::memory_order_release);
  }

  bool SendLogon(const LogonMessage& message) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (fail_logons_.load(std::memory_order_acquire) > 0) {
      fail_logons_.fetch_sub(1, std::memory_order_acq_rel);
      return false;
    }
    if (!connected_.load(std::memory_order_acquire)) {
      return false;
    }
    logons_.push_back(message);
    return true;
  }

  bool SendHeartbeat(const HeartbeatMessage& message) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!connected_.load(std::memory_order_acquire)) {
      return false;
    }
    heartbeats_.push_back(message);
    return true;
  }

  bool SendTestRequest(const TestRequestMessage& message) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!connected_.load(std::memory_order_acquire)) {
      return false;
    }
    test_requests_.push_back(message);
    return true;
  }

  bool SendResendRequest(const ResendRequestMessage& message) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!connected_.load(std::memory_order_acquire)) {
      return false;
    }
    resend_requests_.push_back(message);
    if (auto_echo_) {
      ExecReportMessage report;
      report.order_id = 9000 + message.begin_sequence;
      report.request_id = message.begin_sequence;
      report.timestamp_ns = message.timestamp_ns;
      report.price = 100000;
      report.qty = 10;
      report.leaves_qty = 10;
      report.symbol_id = 101;
      report.side = Side::kBuy;
      report.exec_type = ExecType::kAck;
      QueuedInbound queued;
      queued.order_message = report;
      inbound_.push_back(std::move(queued));
    }
    return true;
  }

  bool SendNewOrder(const NewOrderMessage& message) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!connected_.load(std::memory_order_acquire)) {
      return false;
    }
    new_orders_.push_back(message);
    if (auto_echo_) {
      ExecReportMessage report;
      report.order_id = message.request_id + 1000;
      report.request_id = message.request_id;
      report.timestamp_ns = message.timestamp_ns;
      report.account_id = message.account_id;
      report.price = message.price;
      report.qty = message.qty;
      report.leaves_qty = message.qty;
      report.symbol_id = message.symbol_id;
      report.side = message.side;
      report.order_type = message.order_type;
      report.exec_type = ExecType::kAck;
      QueuedInbound queued;
      queued.order_message = report;
      inbound_.push_back(std::move(queued));
    }
    return true;
  }

  bool SendCancelOrder(const CancelOrderMessage& message) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!connected_.load(std::memory_order_acquire)) {
      return false;
    }
    cancel_orders_.push_back(message);
    if (auto_echo_) {
      ExecReportMessage report;
      report.order_id = message.order_id;
      report.request_id = message.request_id;
      report.timestamp_ns = message.timestamp_ns;
      report.symbol_id = message.symbol_id;
      report.exec_type = ExecType::kCanceled;
      QueuedInbound queued;
      queued.order_message = report;
      inbound_.push_back(std::move(queued));
    }
    return true;
  }

  std::size_t Poll(std::size_t max_events) override {
    {
      std::unique_lock<std::mutex> lock(mutex_);
      if (block_poll_) {
        poll_entered_.store(true, std::memory_order_release);
        cv_.wait(lock, [this] { return !block_poll_; });
      }
    }
    if (max_events == 0) {
      return 0;
    }

    struct BatchItem {
      bool is_market_data{false};
      std::uint64_t sequence{0};
      MarketDataMessage market_data{};
      OrderMessage order_message{};
    };
    std::vector<BatchItem> batch;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      while (!inbound_.empty() && batch.size() < max_events) {
        QueuedInbound queued = std::move(inbound_.front());
        inbound_.pop_front();
        BatchItem item;
        item.is_market_data = queued.is_market_data;
        item.sequence = ++inbound_sequence_;
        item.market_data = std::move(queued.market_data);
        item.order_message = std::move(queued.order_message);
        batch.push_back(std::move(item));
      }
    }

    mm::IStrategyEventListener* listener = listener_;
    if (listener == nullptr) {
      return 0;
    }
    std::size_t dispatched = 0;
    for (BatchItem& item : batch) {
      if (item.is_market_data) {
        listener->OnMarketData(item.market_data, item.sequence);
      } else {
        listener->OnOrderMessage(item.order_message, item.sequence);
      }
      ++dispatched;
    }
    return dispatched;
  }

  [[nodiscard]] bool IsConnected() const noexcept override {
    return connected_.load(std::memory_order_acquire);
  }

  void EnqueueMarketData(const MarketDataMessage& message) {
    std::lock_guard<std::mutex> lock(mutex_);
    QueuedInbound queued;
    queued.is_market_data = true;
    queued.market_data = message;
    inbound_.push_back(std::move(queued));
  }

  void EnqueueOrderMessage(const OrderMessage& message) {
    std::lock_guard<std::mutex> lock(mutex_);
    QueuedInbound queued;
    queued.order_message = message;
    inbound_.push_back(std::move(queued));
  }

  std::size_t PendingInbound() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return inbound_.size();
  }

  std::vector<LogonMessage> Logons() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return logons_;
  }
  std::vector<HeartbeatMessage> Heartbeats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return heartbeats_;
  }
  std::vector<TestRequestMessage> TestRequests() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return test_requests_;
  }
  std::vector<ResendRequestMessage> ResendRequests() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return resend_requests_;
  }
  std::vector<NewOrderMessage> NewOrders() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return new_orders_;
  }
  std::vector<CancelOrderMessage> CancelOrders() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cancel_orders_;
  }

  void BlockPoll() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      block_poll_ = true;
    }
    poll_entered_.store(false, std::memory_order_release);
  }

  void UnblockPoll() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      block_poll_ = false;
    }
    cv_.notify_all();
  }

  bool WaitForPollEntered(std::chrono::milliseconds timeout = 2000ms) const {
    return WaitFor(
        [this] {
          return poll_entered_.load(std::memory_order_acquire);
        },
        timeout);
  }

 private:
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  bool block_poll_{false};
  bool auto_echo_{true};
  std::atomic<bool> poll_entered_{false};
  std::atomic<bool> connected_{true};
  std::atomic<int> fail_logons_{0};
  mm::IStrategyEventListener* listener_{nullptr};
  std::uint64_t inbound_sequence_{0};
  std::deque<QueuedInbound> inbound_;
  std::vector<LogonMessage> logons_;
  std::vector<HeartbeatMessage> heartbeats_;
  std::vector<TestRequestMessage> test_requests_;
  std::vector<ResendRequestMessage> resend_requests_;
  std::vector<NewOrderMessage> new_orders_;
  std::vector<CancelOrderMessage> cancel_orders_;
};

class RecordingListener final : public mm::IStrategyEventListener {
 public:
  void OnMarketData(const MarketDataMessage& message,
                    std::uint64_t sequence) override {
    market_data.emplace_back(message, sequence);
  }

  void OnOrderMessage(const OrderMessage& message,
                      std::uint64_t sequence) override {
    order_messages.emplace_back(message, sequence);
  }

  void OnConnected() override { ++connected_count; }
  void OnDisconnected() override { ++disconnected_count; }

  std::vector<std::pair<MarketDataMessage, std::uint64_t>> market_data;
  std::vector<std::pair<OrderMessage, std::uint64_t>> order_messages;
  int connected_count{0};
  int disconnected_count{0};
};

struct SubscribeRecorder {
  void Record(SymbolId symbol_id) {
    std::lock_guard<std::mutex> lock(mutex);
    symbols.push_back(symbol_id);
  }
  std::vector<SymbolId> Snapshot() const {
    std::lock_guard<std::mutex> lock(mutex);
    return symbols;
  }
  mutable std::mutex mutex;
  std::vector<SymbolId> symbols;
};

StrategyClientConfig MakeConfig() {
  StrategyClientConfig config;
  config.session_id = 4242;
  config.heartbeat_interval_ms = 1;
  config.username = {'m', 'm', '-', 'u', 's', 'e', 'r'};
  config.password = {'s', 'e', 'c', 'r', 'e', 't'};
  config.subscribe_symbols = {101, 202};
  config.io_poll_batch = 32;
  return config;
}

NewOrderMessage MakeNewOrder(std::uint64_t request_id, SymbolId symbol_id) {
  NewOrderMessage message;
  message.request_id = request_id;
  message.account_id = 7;
  message.timestamp_ns = 1000 + request_id;
  message.price = 1234500;
  message.qty = 10;
  message.symbol_id = symbol_id;
  message.side = Side::kBuy;
  return message;
}

TEST(StrategyClientTest, FullSessionLifecycle) {
  StrategyClientConfig config = MakeConfig();
  LoopbackTransport transport;
  transport.SetConnected(true);

  SubscribeRecorder recorder;
  StrategyClient client(
      config, transport,
      [&recorder](SymbolId symbol_id) {
        recorder.Record(symbol_id);
        return true;
      });
  transport.SetListener(&client);

  LevelDeltaMessage delta;
  delta.timestamp_ns = 123;
  delta.price = 1234500;
  delta.qty = 25;
  delta.symbol_id = 101;
  delta.side = Side::kBuy;
  transport.EnqueueMarketData(MarketDataMessage{delta});

  RecordingListener listener;
  ASSERT_TRUE(client.Start());
  EXPECT_TRUE(client.IsRunning());
  EXPECT_FALSE(client.Start());

  ASSERT_TRUE(WaitFor([&] {
    return client.state() == ClientSessionState::kLoggedOn;
  }));

  ASSERT_TRUE(WaitFor([&] { return !transport.Logons().empty(); }));
  {
    const auto logons = transport.Logons();
    EXPECT_EQ(logons.front().session_id, config.session_id);
    EXPECT_EQ(logons.front().heartbeat_interval_ms,
              config.heartbeat_interval_ms);
    EXPECT_EQ(logons.front().username, config.username);
    EXPECT_EQ(logons.front().password, config.password);
  }

  ASSERT_TRUE(WaitFor([&] {
    return recorder.Snapshot().size() == 2;
  }));
  {
    auto subscribed = recorder.Snapshot();
    std::sort(subscribed.begin(), subscribed.end());
    EXPECT_EQ(subscribed, (std::vector<SymbolId>{101, 202}));
  }

  ASSERT_TRUE(WaitFor([&] {
    return client.stats().heartbeats_sent >= 1 &&
           !transport.Heartbeats().empty();
  }));
  EXPECT_EQ(transport.Heartbeats().front().session_id, config.session_id);

  EXPECT_TRUE(client.SubmitNewOrder(MakeNewOrder(77, 101)));
  CancelOrderMessage cancel;
  cancel.request_id = 78;
  cancel.order_id = 1077;
  cancel.timestamp_ns = 2000;
  cancel.symbol_id = 101;
  EXPECT_TRUE(client.SubmitCancelOrder(cancel));
  ResendRequestMessage resend;
  resend.session_id = config.session_id;
  resend.begin_sequence = 10;
  resend.end_sequence = 20;
  resend.timestamp_ns = 3000;
  EXPECT_TRUE(client.SubmitResendRequest(resend));
  TestRequestMessage test_request;
  test_request.nonce = 55;
  test_request.timestamp_ns = 4000;
  EXPECT_TRUE(client.SubmitTestRequest(test_request));
  HeartbeatMessage manual_heartbeat;
  manual_heartbeat.session_id = config.session_id;
  manual_heartbeat.timestamp_ns = 5000;
  EXPECT_TRUE(client.SubmitHeartbeat(manual_heartbeat));
  LogonMessage manual_logon;
  manual_logon.session_id = config.session_id;
  manual_logon.timestamp_ns = 6000;
  manual_logon.heartbeat_interval_ms = config.heartbeat_interval_ms;
  EXPECT_TRUE(client.SubmitLogon(manual_logon));

  ASSERT_TRUE(WaitFor([&] {
    return transport.NewOrders().size() == 1 &&
           transport.CancelOrders().size() == 1 &&
           transport.ResendRequests().size() == 1 &&
           transport.TestRequests().size() == 1 &&
           transport.Logons().size() >= 2 &&
           transport.Heartbeats().size() >= 2;
  }));
  EXPECT_EQ(transport.NewOrders().front().request_id, 77u);
  EXPECT_EQ(transport.CancelOrders().front().order_id, 1077u);
  EXPECT_EQ(transport.ResendRequests().front().begin_sequence, 10u);
  EXPECT_EQ(transport.TestRequests().front().nonce, 55u);

  EXPECT_TRUE(client.SubmitSubscribe(303));
  ASSERT_TRUE(WaitFor([&] {
    const auto subscribed = recorder.Snapshot();
    return std::find(subscribed.begin(), subscribed.end(), 303u) !=
           subscribed.end();
  }));

  auto drain_and_check = [&] {
    bool ok = true;
    for (int attempt = 0; attempt < 1000 && ok; ++attempt) {
      client.DrainInbound(listener, 64);
      const bool connected_seen = listener.connected_count >= 1;
      const bool market_seen = !listener.market_data.empty();
      const bool ack_seen = std::any_of(
          listener.order_messages.begin(), listener.order_messages.end(),
          [](const auto& entry) {
            const auto* report = std::get_if<ExecReportMessage>(&entry.first);
            return report != nullptr && report->request_id == 77 &&
                   report->exec_type == ExecType::kAck;
          });
      const bool cancel_seen = std::any_of(
          listener.order_messages.begin(), listener.order_messages.end(),
          [](const auto& entry) {
            const auto* report = std::get_if<ExecReportMessage>(&entry.first);
            return report != nullptr && report->request_id == 78 &&
                   report->exec_type == ExecType::kCanceled;
          });
      const bool resend_seen = std::any_of(
          listener.order_messages.begin(), listener.order_messages.end(),
          [](const auto& entry) {
            const auto* report = std::get_if<ExecReportMessage>(&entry.first);
            return report != nullptr && report->request_id == 10;
          });
      ok = connected_seen && market_seen && ack_seen && cancel_seen &&
           resend_seen;
      if (!ok) {
        std::this_thread::sleep_for(1ms);
      }
    }
    return ok;
  };
  EXPECT_TRUE(drain_and_check());

  ASSERT_FALSE(listener.market_data.empty());
  const auto& [market, market_sequence] = listener.market_data.front();
  const auto* market_delta = std::get_if<LevelDeltaMessage>(&market);
  ASSERT_NE(market_delta, nullptr);
  EXPECT_EQ(market_delta->symbol_id, 101u);
  EXPECT_EQ(market_delta->price, 1234500);
  EXPECT_EQ(market_delta->qty, 25);
  EXPECT_GT(market_sequence, 0u);

  for (const auto& [message, sequence] : listener.order_messages) {
    EXPECT_GT(sequence, 0u);
    if (const auto* report = std::get_if<ExecReportMessage>(&message)) {
      if (report->request_id == 77) {
        EXPECT_EQ(report->order_id, 1077u);
        EXPECT_EQ(report->exec_type, ExecType::kAck);
        EXPECT_EQ(report->symbol_id, 101u);
      }
    }
  }

  ASSERT_TRUE(WaitFor([&] {
    const auto snapshot = client.stats();
    return snapshot.outbound_sent == snapshot.outbound_enqueued &&
           snapshot.outbound_enqueued >= 7;
  }));

  client.Stop();
  EXPECT_FALSE(client.IsRunning());
  EXPECT_EQ(client.state(), ClientSessionState::kStopped);
  client.Stop();
  EXPECT_EQ(client.state(), ClientSessionState::kStopped);

  while (client.DrainInbound(listener, 256) > 0) {
  }

  const auto stats = client.stats();
  EXPECT_GT(stats.polls, 0u);
  EXPECT_EQ(stats.inbound_dropped, 0u);
  EXPECT_EQ(stats.outbound_dropped, 0u);
  EXPECT_EQ(stats.inbound_processed, stats.inbound_enqueued);
  EXPECT_EQ(stats.outbound_sent, stats.outbound_enqueued);
}

TEST(StrategyClientTest, IdempotentStopAndDestructorShutdown) {
  {
    StrategyClientConfig config = MakeConfig();
    LoopbackTransport transport;
    StrategyClient client(config, transport);
    transport.SetListener(&client);

    client.Stop();
    EXPECT_EQ(client.state(), ClientSessionState::kStopped);
    EXPECT_FALSE(client.IsRunning());
    client.Stop();
  }

  {
    StrategyClientConfig config = MakeConfig();
    LoopbackTransport transport;
    StrategyClient client(config, transport);
    transport.SetListener(&client);
    ASSERT_TRUE(client.Start());
    ASSERT_TRUE(WaitFor([&] {
      return client.state() == ClientSessionState::kLoggedOn;
    }));
    ASSERT_TRUE(client.SubmitNewOrder(MakeNewOrder(9, 101)));
    ASSERT_TRUE(WaitFor([&] { return transport.NewOrders().size() == 1; }));
    // Destructor must join the I/O thread cleanly without explicit Stop().
  }
}

TEST(StrategyClientTest, InboundQueueFullDropsWithoutBlocking) {
  StrategyClientConfig config = MakeConfig();
  config.heartbeat_interval_ms = 60000;
  config.io_poll_batch = StrategyClient::kQueueCapacity;
  config.subscribe_symbols.clear();

  LoopbackTransport transport;
  StrategyClient client(config, transport);
  transport.SetListener(&client);

  constexpr std::size_t kOverflowEvents = StrategyClient::kQueueCapacity + 64;
  LevelDeltaMessage delta;
  delta.symbol_id = 101;
  delta.price = 1234500;
  delta.qty = 5;
  delta.side = Side::kBuy;
  for (std::size_t i = 0; i < kOverflowEvents; ++i) {
    delta.timestamp_ns = static_cast<std::uint64_t>(i + 1);
    transport.EnqueueMarketData(MarketDataMessage{delta});
  }

  ASSERT_TRUE(client.Start());
  ASSERT_TRUE(WaitFor([&] {
    const auto snapshot = client.stats();
    return snapshot.inbound_dropped > 0 &&
           snapshot.inbound_enqueued + snapshot.inbound_dropped ==
               kOverflowEvents + 1 &&
           transport.PendingInbound() == 0;
  }));

  const auto before_drain = client.stats();
  EXPECT_EQ(before_drain.inbound_enqueued,
            StrategyClient::kQueueCapacity - 1);
  EXPECT_EQ(before_drain.inbound_enqueued + before_drain.inbound_dropped,
            kOverflowEvents + 1);
  EXPECT_GT(before_drain.inbound_dropped, 0u);

  RecordingListener listener;
  while (client.DrainInbound(listener, 256) > 0) {
  }
  client.Stop();
  const auto after_drain = client.stats();
  EXPECT_EQ(after_drain.inbound_processed, after_drain.inbound_enqueued);
  EXPECT_EQ(after_drain.inbound_processed, before_drain.inbound_enqueued);
  EXPECT_EQ(listener.connected_count, 1);
  EXPECT_EQ(listener.market_data.size(),
            before_drain.inbound_enqueued - 1);
}

TEST(StrategyClientTest, OutboundQueueFullDropsWithoutBlocking) {
  StrategyClientConfig config = MakeConfig();
  config.heartbeat_interval_ms = 60000;
  config.io_poll_batch = 16;
  config.subscribe_symbols.clear();

  LoopbackTransport transport;
  transport.SetAutoEcho(false);
  transport.BlockPoll();
  StrategyClient client(config, transport);
  transport.SetListener(&client);

  ASSERT_TRUE(client.Start());
  ASSERT_TRUE(transport.WaitForPollEntered());
  ASSERT_TRUE(WaitFor([&] {
    return client.state() == ClientSessionState::kLoggedOn;
  }));

  std::size_t accepted = 0;
  std::size_t rejected = 0;
  for (std::size_t i = 0; i < StrategyClient::kQueueCapacity + 8; ++i) {
    if (client.SubmitNewOrder(
            MakeNewOrder(static_cast<std::uint64_t>(i + 1), 101))) {
      ++accepted;
    } else {
      ++rejected;
    }
  }

  EXPECT_EQ(accepted, StrategyClient::kQueueCapacity - 1);
  EXPECT_EQ(rejected, 9u);
  const auto while_blocked = client.stats();
  EXPECT_EQ(while_blocked.outbound_enqueued, accepted);
  EXPECT_EQ(while_blocked.outbound_dropped, rejected);

  transport.UnblockPoll();
  ASSERT_TRUE(WaitFor([&] {
    return client.stats().outbound_sent == accepted;
  }));
  EXPECT_EQ(transport.NewOrders().size(), accepted);

  client.Stop();
  const auto final_stats = client.stats();
  EXPECT_EQ(final_stats.outbound_sent, accepted);
  EXPECT_EQ(final_stats.outbound_dropped, rejected);
}

TEST(StrategyClientTest, ConcurrentSubmitAndPollStress) {
  StrategyClientConfig config = MakeConfig();
  config.heartbeat_interval_ms = 1;
  config.io_poll_batch = 64;
  config.subscribe_symbols.clear();

  LoopbackTransport transport;
  StrategyClient client(config, transport);
  transport.SetListener(&client);

  RecordingListener listener;
  ASSERT_TRUE(client.Start());
  ASSERT_TRUE(WaitFor([&] {
    return client.state() == ClientSessionState::kLoggedOn;
  }));

  constexpr std::uint64_t kOrderCount = 500;
  for (std::uint64_t i = 0; i < kOrderCount; ++i) {
    ASSERT_TRUE(client.SubmitNewOrder(
        MakeNewOrder(static_cast<std::uint64_t>(i + 1), 101)));
    if ((i % 8) == 0) {
      client.DrainInbound(listener, 64);
    }
  }

  ASSERT_TRUE(WaitFor([&] {
    client.DrainInbound(listener, 128);
    std::size_t ack_count = 0;
    for (const auto& [message, sequence] : listener.order_messages) {
      (void)sequence;
      const auto* report = std::get_if<ExecReportMessage>(&message);
      if (report != nullptr && report->exec_type == ExecType::kAck &&
          report->request_id >= 1 && report->request_id <= kOrderCount) {
        ++ack_count;
      }
    }
    return ack_count == kOrderCount;
  }));

  client.Stop();
  while (client.DrainInbound(listener, 256) > 0) {
  }

  ASSERT_EQ(transport.NewOrders().size(), kOrderCount);
  std::vector<std::uint64_t> echoed_request_ids;
  for (const auto& [message, sequence] : listener.order_messages) {
    EXPECT_GT(sequence, 0u);
    if (const auto* report = std::get_if<ExecReportMessage>(&message)) {
      if (report->exec_type == ExecType::kAck &&
          report->request_id >= 1 && report->request_id <= kOrderCount) {
        echoed_request_ids.push_back(report->request_id);
      }
    }
  }
  std::sort(echoed_request_ids.begin(), echoed_request_ids.end());
  EXPECT_EQ(echoed_request_ids.size(), kOrderCount);
  for (std::uint64_t i = 0; i < kOrderCount; ++i) {
    EXPECT_EQ(echoed_request_ids[i], i + 1);
  }

  const auto stats = client.stats();
  EXPECT_EQ(stats.outbound_enqueued, kOrderCount);
  EXPECT_EQ(stats.outbound_sent, kOrderCount);
  EXPECT_EQ(stats.outbound_dropped, 0u);
  EXPECT_EQ(stats.inbound_dropped, 0u);
  EXPECT_EQ(stats.inbound_processed, stats.inbound_enqueued);
}

TEST(StrategyClientTest, InboundEventUsesVariantPayload) {
  mm::StrategyInboundEvent event;
  EXPECT_TRUE(std::holds_alternative<std::monostate>(event.payload));

  LevelDeltaMessage delta;
  delta.symbol_id = 101;
  delta.price = 1234500;
  delta.qty = 7;
  delta.side = Side::kBuy;
  const MarketDataMessage market_data{delta};
  event.payload = market_data;
  ASSERT_TRUE(std::holds_alternative<MarketDataMessage>(event.payload));
  const auto* stored = std::get_if<MarketDataMessage>(&event.payload);
  ASSERT_NE(stored, nullptr);
  const auto* stored_delta = std::get_if<LevelDeltaMessage>(stored);
  ASSERT_NE(stored_delta, nullptr);
  EXPECT_EQ(stored_delta->symbol_id, 101u);
  EXPECT_EQ(std::get_if<OrderMessage>(&event.payload), nullptr);
}

TEST(StrategyClientTest, StartValidatesConfig) {
  for (const std::size_t cap : {std::size_t{0}, std::size_t{1},
                                std::size_t{3}, std::size_t{4097},
                                std::size_t{8192}}) {
    StrategyClientConfig config = MakeConfig();
    config.queue_capacity = cap;
    LoopbackTransport transport;
    StrategyClient client(config, transport);
    EXPECT_FALSE(client.Start()) << "cap=" << cap;
    EXPECT_FALSE(client.IsRunning()) << "cap=" << cap;
    EXPECT_EQ(client.state(), ClientSessionState::kStopped) << "cap=" << cap;
  }
  {
    StrategyClientConfig config = MakeConfig();
    config.io_poll_batch = 0;
    LoopbackTransport transport;
    StrategyClient client(config, transport);
    EXPECT_FALSE(client.Start());
    EXPECT_EQ(client.state(), ClientSessionState::kStopped);
  }
  {
    StrategyClientConfig config = MakeConfig();
    config.queue_capacity = 2;
    LoopbackTransport transport;
    StrategyClient client(config, transport);
    ASSERT_TRUE(client.Start());
    client.Stop();
    EXPECT_EQ(client.state(), ClientSessionState::kStopped);
  }
}

TEST(StrategyClientTest, DisconnectReconnectRelogonsAndResubscribes) {
  StrategyClientConfig config = MakeConfig();
  config.heartbeat_interval_ms = 60000;
  LoopbackTransport transport;
  transport.SetConnected(true);

  SubscribeRecorder recorder;
  StrategyClient client(config, transport, [&recorder](SymbolId symbol_id) {
    recorder.Record(symbol_id);
    return true;
  });
  transport.SetListener(&client);
  RecordingListener listener;

  ASSERT_TRUE(client.Start());
  ASSERT_TRUE(WaitFor([&] {
    return client.state() == ClientSessionState::kLoggedOn;
  }));
  ASSERT_TRUE(WaitFor([&] { return recorder.Snapshot().size() == 2; }));
  ASSERT_TRUE(WaitFor([&] { return transport.Logons().size() == 1; }));

  transport.SetConnected(false);
  ASSERT_TRUE(WaitFor([&] {
    return client.state() == ClientSessionState::kStarting;
  }));
  ASSERT_TRUE(WaitFor([&] {
    client.DrainInbound(listener, 64);
    return listener.disconnected_count == 1;
  }));

  transport.SetConnected(true);
  ASSERT_TRUE(WaitFor([&] {
    return client.state() == ClientSessionState::kLoggedOn;
  }));
  ASSERT_TRUE(WaitFor([&] { return transport.Logons().size() == 2; }));
  ASSERT_TRUE(WaitFor([&] { return recorder.Snapshot().size() == 4; }));
  ASSERT_TRUE(WaitFor([&] {
    client.DrainInbound(listener, 64);
    return listener.connected_count == 2;
  }));

  // The first reconnect event pair must be connected/disconnected only once.
  client.Stop();
  EXPECT_EQ(client.state(), ClientSessionState::kStopped);
}

TEST(StrategyClientTest, LogonRetryGatesSubscriptions) {
  StrategyClientConfig config = MakeConfig();
  config.heartbeat_interval_ms = 60000;
  LoopbackTransport transport;
  transport.SetFailLogons(3);

  SubscribeRecorder recorder;
  std::mutex gate_mutex;
  bool subscribed_before_logon = false;
  StrategyClient client(config, transport,
                        [&](SymbolId symbol_id) {
                          if (transport.Logons().empty()) {
                            std::lock_guard<std::mutex> lock(gate_mutex);
                            subscribed_before_logon = true;
                          }
                          recorder.Record(symbol_id);
                          return true;
                        });
  transport.SetListener(&client);

  ASSERT_TRUE(client.Start());
  ASSERT_TRUE(WaitFor([&] {
    return client.state() == ClientSessionState::kConnected;
  }));
  EXPECT_TRUE(recorder.Snapshot().empty());
  EXPECT_TRUE(transport.Logons().empty());

  ASSERT_TRUE(WaitFor([&] {
    return client.state() == ClientSessionState::kLoggedOn;
  }));
  ASSERT_TRUE(WaitFor([&] { return recorder.Snapshot().size() == 2; }));
  EXPECT_EQ(transport.Logons().size(), 1u);
  EXPECT_GE(client.stats().outbound_send_failed, 3u);
  {
    std::lock_guard<std::mutex> lock(gate_mutex);
    EXPECT_FALSE(subscribed_before_logon);
  }

  client.Stop();
  EXPECT_EQ(client.state(), ClientSessionState::kStopped);
}

TEST(StrategyClientTest, SubmitRejectedWhenNotRunning) {
  StrategyClientConfig config = MakeConfig();
  config.heartbeat_interval_ms = 60000;
  config.subscribe_symbols.clear();
  LoopbackTransport transport;
  StrategyClient client(config, transport);
  transport.SetListener(&client);

  const NewOrderMessage order = MakeNewOrder(1, 101);
  EXPECT_FALSE(client.SubmitNewOrder(order));
  EXPECT_FALSE(client.SubmitSubscribe(101));
  LogonMessage logon;
  logon.session_id = config.session_id;
  EXPECT_FALSE(client.SubmitLogon(logon));
  HeartbeatMessage heartbeat;
  heartbeat.session_id = config.session_id;
  EXPECT_FALSE(client.SubmitHeartbeat(heartbeat));
  TestRequestMessage test_request;
  test_request.nonce = 1;
  EXPECT_FALSE(client.SubmitTestRequest(test_request));
  ResendRequestMessage resend;
  resend.begin_sequence = 1;
  resend.end_sequence = 2;
  EXPECT_FALSE(client.SubmitResendRequest(resend));
  CancelOrderMessage cancel;
  cancel.order_id = 1;
  EXPECT_FALSE(client.SubmitCancelOrder(cancel));

  ASSERT_TRUE(client.Start());
  ASSERT_TRUE(WaitFor([&] {
    return client.state() == ClientSessionState::kLoggedOn;
  }));
  client.Stop();
  ASSERT_EQ(client.state(), ClientSessionState::kStopped);

  EXPECT_FALSE(client.SubmitNewOrder(order));
  EXPECT_FALSE(client.SubmitSubscribe(101));
  EXPECT_FALSE(client.SubmitLogon(logon));
}

TEST(StrategyClientTest, RestartDiscardsStaleOutboundCommands) {
  StrategyClientConfig config = MakeConfig();
  config.heartbeat_interval_ms = 60000;
  config.subscribe_symbols.clear();
  LoopbackTransport transport;
  transport.SetConnected(false);
  transport.BlockPoll();
  StrategyClient client(config, transport);
  transport.SetListener(&client);

  ASSERT_TRUE(client.Start());
  ASSERT_TRUE(transport.WaitForPollEntered());
  ASSERT_TRUE(client.SubmitNewOrder(MakeNewOrder(111, 101)));

  std::thread stopper([&] { client.Stop(); });
  ASSERT_TRUE(WaitFor([&] { return !client.IsRunning(); }));
  transport.UnblockPoll();
  stopper.join();
  EXPECT_EQ(client.state(), ClientSessionState::kStopped);

  transport.SetConnected(true);
  ASSERT_TRUE(client.Start());
  ASSERT_TRUE(WaitFor([&] {
    return client.state() == ClientSessionState::kLoggedOn;
  }));
  ASSERT_TRUE(client.SubmitNewOrder(MakeNewOrder(222, 101)));
  ASSERT_TRUE(WaitFor([&] { return transport.NewOrders().size() == 1; }));
  EXPECT_EQ(transport.NewOrders().front().request_id, 222u);

  client.Stop();
  EXPECT_EQ(transport.NewOrders().size(), 1u);
}

TEST(StrategyClientTest, SubscribeFailuresAndOutboundSendFailures) {
  StrategyClientConfig config = MakeConfig();
  config.heartbeat_interval_ms = 60000;
  config.subscribe_symbols = {101, 202};
  LoopbackTransport transport;

  std::atomic<int> callback_calls{0};
  StrategyClient client(config, transport,
                        [&callback_calls](SymbolId symbol_id) -> bool {
                          callback_calls.fetch_add(1);
                          if (symbol_id == 101) {
                            throw std::runtime_error("subscribe boom");
                          }
                          return false;
                        });
  transport.SetListener(&client);

  ASSERT_TRUE(client.Start());
  ASSERT_TRUE(WaitFor([&] {
    return client.state() == ClientSessionState::kLoggedOn;
  }));
  ASSERT_TRUE(WaitFor([&] {
    return client.stats().outbound_send_failed == 2;
  }));
  EXPECT_EQ(callback_calls.load(), 2);
  EXPECT_EQ(client.stats().outbound_sent, 0u);

  ASSERT_TRUE(client.SubmitSubscribe(303));
  ASSERT_TRUE(WaitFor([&] {
    return client.stats().outbound_send_failed == 3;
  }));
  EXPECT_EQ(callback_calls.load(), 3);
  EXPECT_EQ(client.stats().outbound_sent, 0u);

  client.Stop();
}

TEST(StrategyClientTest, SubscribeWhileDisconnectedFailsWithoutCallback) {
  StrategyClientConfig config = MakeConfig();
  config.heartbeat_interval_ms = 60000;
  config.subscribe_symbols.clear();
  LoopbackTransport transport;
  transport.SetConnected(false);

  std::atomic<int> callback_calls{0};
  StrategyClient client(config, transport,
                        [&callback_calls](SymbolId) {
                          callback_calls.fetch_add(1);
                          return true;
                        });
  transport.SetListener(&client);

  ASSERT_TRUE(client.Start());
  EXPECT_TRUE(client.SubmitSubscribe(404));
  ASSERT_TRUE(WaitFor([&] {
    return client.stats().outbound_send_failed == 1;
  }));
  EXPECT_EQ(callback_calls.load(), 0);
  EXPECT_EQ(client.stats().outbound_sent, 0u);

  EXPECT_TRUE(client.SubmitNewOrder(MakeNewOrder(1, 101)));
  ASSERT_TRUE(WaitFor([&] {
    return client.stats().outbound_send_failed == 2;
  }));
  EXPECT_TRUE(transport.NewOrders().empty());

  client.Stop();
}

TEST(StrategyClientTest, RingBufferWrapAroundStress) {
  StrategyClientConfig config = MakeConfig();
  config.heartbeat_interval_ms = 60000;
  config.subscribe_symbols.clear();
  config.io_poll_batch = 64;
  LoopbackTransport transport;
  StrategyClient client(config, transport);
  transport.SetListener(&client);
  RecordingListener listener;

  ASSERT_TRUE(client.Start());
  ASSERT_TRUE(WaitFor([&] {
    return client.state() == ClientSessionState::kLoggedOn;
  }));

  constexpr std::uint64_t kOrderCount = 5000;
  for (std::uint64_t i = 1; i <= kOrderCount; ++i) {
    while (!client.SubmitNewOrder(MakeNewOrder(i, 101))) {
      while (client.DrainInbound(listener, 1024) > 0) {
      }
      std::this_thread::sleep_for(100us);
    }
    if ((i % 4) == 0) {
      while (client.DrainInbound(listener, 1024) > 0) {
      }
    }
  }

  auto count_acks = [&listener] {
    std::size_t acks = 0;
    for (const auto& [message, sequence] : listener.order_messages) {
      (void)sequence;
      const auto* report = std::get_if<ExecReportMessage>(&message);
      if (report != nullptr && report->exec_type == ExecType::kAck) {
        ++acks;
      }
    }
    return acks;
  };

  ASSERT_TRUE(WaitFor([&] {
    while (client.DrainInbound(listener, 1024) > 0) {
    }
    return client.stats().outbound_sent == kOrderCount &&
           count_acks() == kOrderCount;
  }));

  client.Stop();
  while (client.DrainInbound(listener, 1024) > 0) {
  }

  EXPECT_EQ(transport.NewOrders().size(), kOrderCount);
  const auto stats = client.stats();
  EXPECT_EQ(stats.outbound_enqueued, kOrderCount);
  EXPECT_EQ(stats.outbound_sent, kOrderCount);
  EXPECT_EQ(stats.inbound_dropped, 0u);
  EXPECT_EQ(count_acks(), kOrderCount);
}

TEST(StrategyClientTest, ReentrantStopFromCallbackExitsCleanly) {
  StrategyClientConfig config = MakeConfig();
  config.heartbeat_interval_ms = 60000;
  config.subscribe_symbols = {101};
  LoopbackTransport transport;
  StrategyClient* client_ptr = nullptr;
  std::atomic<bool> armed{true};
  std::atomic<int> callback_calls{0};

  StrategyClient client(config, transport,
                        [&](SymbolId) {
                          callback_calls.fetch_add(1);
                          if (armed.exchange(false) && client_ptr != nullptr) {
                            client_ptr->Stop();
                          }
                          return true;
                        });
  client_ptr = &client;
  transport.SetListener(&client);

  ASSERT_TRUE(client.Start());
  ASSERT_TRUE(WaitFor([&] { return callback_calls.load() == 1; }));
  ASSERT_TRUE(WaitFor([&] { return !client.IsRunning(); }));
  client.Stop();
  EXPECT_EQ(client.state(), ClientSessionState::kStopped);

  ASSERT_TRUE(client.Start());
  ASSERT_TRUE(WaitFor([&] {
    return client.state() == ClientSessionState::kLoggedOn &&
           callback_calls.load() == 2;
  }));
  client.Stop();
  EXPECT_EQ(client.state(), ClientSessionState::kStopped);
}

}  // namespace
