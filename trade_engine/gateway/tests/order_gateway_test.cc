#include "gateway/order/order_gateway.h"
#include "gateway/order/session_fsm.h"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>
#include <variant>
#include <vector>

#include "event_bus/shm_channel.h"
#include "event_bus/shm_journal.h"
#include "gateway/protocol/order_wire.h"

namespace {

using namespace std::chrono_literals;
namespace wire = gateway::wire;

bool CredentialMatches(const std::array<char, wire::kCredentialBytes>& field,
                       std::string_view expected) {
  if (expected.size() > field.size()) {
    return false;
  }
  for (std::size_t index = 0; index < field.size(); ++index) {
    const char actual = field[index];
    const char wanted =
        index < expected.size() ? expected[index] : '\0';
    if (actual != wanted) {
      return false;
    }
  }
  return true;
}

std::array<char, wire::kCredentialBytes> Credential(std::string_view value) {
  std::array<char, wire::kCredentialBytes> output{};
  std::copy_n(value.begin(), value.size(), output.begin());
  return output;
}

wire::LogonMessage MakeLogon(std::uint64_t session_id = 7) {
  return wire::LogonMessage{
      .session_id = session_id,
      .timestamp_ns = 100,
      .heartbeat_interval_ms = 1000,
      .username = Credential("trader"),
      .password = Credential("secret"),
  };
}

wire::NewOrderMessage MakeNewOrder(std::uint64_t account_id = 42) {
  return wire::NewOrderMessage{
      .request_id = 1001,
      .account_id = account_id,
      .timestamp_ns = 200,
      .price = 10'200,
      .qty = 300,
      .client_order_id = Credential("client-order-1"),
      .symbol_id = 12,
      .side = trading::Side::kBuy,
      .order_type = trading::OrderType::kLimit,
  };
}

wire::DecodedOrderFrame MakeFrame(wire::OrderMessage message,
                                  std::uint64_t sequence) {
  return wire::DecodedOrderFrame{
      .header =
          wire::FrameHeader{
              .flags = 0,
              .sequence = sequence,
          },
      .message = std::move(message),
  };
}

wire::ExecReportMessage MakeExecReport(std::uint64_t order_id,
                                       trading::Qty qty) {
  return wire::ExecReportMessage{
      .order_id = order_id,
      .request_id = 1001,
      .trade_id = order_id + 100,
      .timestamp_ns = 300 + order_id,
      .account_id = 42,
      .price = 10'200,
      .qty = 300,
      .exec_price = 10'200,
      .exec_qty = qty,
      .leaves_qty = 300 - qty,
      .symbol_id = 12,
      .side = trading::Side::kBuy,
      .order_type = trading::OrderType::kLimit,
      .exec_type = wire::ExecType::kFill,
  };
}

std::optional<trading::AccountId> Authenticate(
    std::uint64_t, const wire::LogonMessage& logon) {
  if ((logon.session_id == 7 || logon.session_id == 8) &&
      CredentialMatches(logon.username, "trader") &&
      CredentialMatches(logon.password, "secret")) {
    return 42;
  }
  return std::nullopt;
}

int ConnectTo(std::uint16_t port) {
  const int fd =
      ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    return -1;
  }
  timeval timeout{.tv_sec = 3, .tv_usec = 0};
  static_cast<void>(
      ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout,
                   sizeof(timeout)));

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
        ::send(fd, bytes.data() + offset, bytes.size() - offset,
               MSG_NOSIGNAL);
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

bool SendFrame(int fd, const wire::OrderMessage& message,
               std::uint64_t sequence) {
  const wire::EncodeResult encoded =
      wire::EncodeOrderMessage(message, sequence);
  return encoded.ok() &&
         SendAll(fd, std::span<const std::byte>(
                         encoded.frame.bytes.data(), encoded.frame.size));
}

std::vector<wire::DecodedOrderFrame> ReadFrames(int fd,
                                                std::size_t expected) {
  std::vector<wire::DecodedOrderFrame> frames;
  std::vector<std::byte> input;
  std::array<std::byte, 4096> chunk{};

  while (frames.size() < expected) {
    const ssize_t received =
        ::recv(fd, chunk.data(), chunk.size(), 0);
    if (received <= 0) {
      break;
    }
    input.insert(
        input.end(), chunk.begin(),
        chunk.begin() + static_cast<std::ptrdiff_t>(received));
    while (true) {
      const wire::OrderFrameDecodeResult decoded =
          wire::DecodeNextOrderFrame(input);
      if (decoded.status == wire::CodecStatus::kNeedMoreData) {
        break;
      }
      if (!decoded.ok()) {
        return {};
      }
      frames.push_back(decoded.frame);
      input.erase(
          input.begin(),
          input.begin() +
              static_cast<std::ptrdiff_t>(decoded.consumed));
    }
  }
  return frames;
}

bool WaitForOrder(event_bus::ShmSubscriber<trading::OrderCommand>& subscriber,
                  trading::OrderCommand& command) {
  for (int attempt = 0; attempt < 200; ++attempt) {
    if (subscriber.TryPop(command)) {
      return true;
    }
    std::this_thread::sleep_for(5ms);
  }
  return false;
}

std::string UniqueJournalName() {
  static std::atomic<std::uint32_t> next{0};
  return "/tradeengine_f52_" + std::to_string(::getpid()) + "_" +
         std::to_string(next.fetch_add(1));
}

class RunningGateway final {
 public:
  explicit RunningGateway(gateway::order::OrderEntryGateway& gateway)
      : gateway_(gateway), thread_([&gateway] { gateway.Run(); }) {}

  ~RunningGateway() {
    gateway_.Stop();
    thread_.join();
  }

  RunningGateway(const RunningGateway&) = delete;
  RunningGateway& operator=(const RunningGateway&) = delete;

 private:
  gateway::order::OrderEntryGateway& gateway_;
  std::thread thread_;
};

TEST(SessionFsmTest, AuthenticatesConvertsAndDeduplicatesOrders) {
  gateway::order::SessionFSM session(
      7, Authenticate,
      gateway::order::SessionConfig{
          .heartbeat_timeout_ns = 5'000,
          .output_cache_capacity = 8,
          .rate_limit = {},
      });

  gateway::order::SessionResult logon =
      session.OnClientFrame(
          MakeFrame(MakeLogon(), 1), 1'000);
  ASSERT_TRUE(logon.ok());
  ASSERT_EQ(logon.outputs.size(), 1U);
  EXPECT_EQ(logon.outputs.front().sequence, 1U);
  EXPECT_TRUE(session.authenticated());

  const wire::NewOrderMessage new_order = MakeNewOrder();
  gateway::order::SessionResult accepted =
      session.OnClientFrame(MakeFrame(new_order, 2), 2'000);
  ASSERT_TRUE(accepted.ok());
  ASSERT_TRUE(accepted.command.has_value());
  EXPECT_EQ(accepted.command->req_id, new_order.request_id);
  EXPECT_EQ(accepted.command->account_id, 42U);
  EXPECT_EQ(accepted.command->qty, new_order.qty);
  EXPECT_EQ(accepted.command->meta.ts_ingress_ns, 2'000U);

  gateway::order::SessionResult duplicate =
      session.OnClientFrame(MakeFrame(new_order, 2), 3'000);
  EXPECT_EQ(duplicate.status,
            gateway::order::SessionStatus::kDuplicateRequest);
  EXPECT_FALSE(duplicate.command.has_value());

  gateway::order::SessionResult cancel =
      session.OnClientFrame(
          MakeFrame(
              wire::CancelOrderMessage{
                  .request_id = 1002,
                  .order_id = 9001,
                  .timestamp_ns = 4'000,
                  .symbol_id = 12,
              },
              3),
          4'000);
  ASSERT_TRUE(cancel.ok());
  ASSERT_TRUE(cancel.command.has_value());
  EXPECT_EQ(cancel.command->cmd_type,
            trading::CmdType::kCancelOrder);
  EXPECT_EQ(cancel.command->account_id, 42U);
  EXPECT_EQ(cancel.command->order_id, 9001U);

  gateway::order::SessionResult gap =
      session.OnClientFrame(MakeFrame(new_order, 6), 5'000);
  EXPECT_EQ(gap.status,
            gateway::order::SessionStatus::kSequenceGap);
}

TEST(SessionFsmTest, RejectsInvalidCredentialsBeforeAccessingSession) {
  gateway::order::SessionFSM session(
      7, Authenticate,
      gateway::order::SessionConfig{
          .heartbeat_timeout_ns = 5'000,
          .output_cache_capacity = 8,
          .rate_limit = {},
      });
  wire::LogonMessage logon = MakeLogon();
  logon.password = Credential("wrong");

  gateway::order::SessionResult result =
      session.OnClientFrame(MakeFrame(logon, 1), 1'000);
  EXPECT_EQ(result.status,
            gateway::order::SessionStatus::kAuthenticationFailed);
  EXPECT_FALSE(result.ok());
  EXPECT_FALSE(session.authenticated());

  gateway::order::SessionResult unauthenticated =
      session.OnClientFrame(
          MakeFrame(wire::HeartbeatMessage{
                        .session_id = 7,
                        .timestamp_ns = 2'000,
                    },
                    2),
          2'000);
  EXPECT_EQ(unauthenticated.status,
            gateway::order::SessionStatus::kNotAuthenticated);
}

TEST(SessionFsmTest, RejectsInvalidOrdersWithoutConsumingSubmitRole) {
  gateway::order::SessionFSM session(
      7, Authenticate,
      gateway::order::SessionConfig{
          .heartbeat_timeout_ns = 5'000,
          .output_cache_capacity = 8,
          .rate_limit = {},
      });
  ASSERT_TRUE(
      session.OnClientFrame(MakeFrame(MakeLogon(), 1), 1'000).ok());

  gateway::order::SessionResult mismatch =
      session.OnClientFrame(
          MakeFrame(MakeNewOrder(99), 2), 2'000);
  EXPECT_EQ(mismatch.status,
            gateway::order::SessionStatus::kAccountMismatch);
  EXPECT_FALSE(mismatch.command.has_value());
  ASSERT_EQ(mismatch.outputs.size(), 1U);
  const auto* reject =
      std::get_if<wire::RejectMessage>(
          &mismatch.outputs.front().message);
  ASSERT_NE(reject, nullptr);
  EXPECT_EQ(reject->reason, trading::RejectReason::kInvalidOrder);
  EXPECT_EQ(session.next_input_sequence(), 3U);
}

TEST(SessionFsmTest, TimesOutClientAndResendsCompleteOutputRanges) {
  gateway::order::SessionFSM session(
      7, Authenticate,
      gateway::order::SessionConfig{
          .heartbeat_timeout_ns = 5'000,
          .output_cache_capacity = 2,
          .rate_limit = {},
      });
  ASSERT_TRUE(
      session.OnClientFrame(MakeFrame(MakeLogon(), 1), 1'000).ok());
  EXPECT_EQ(
      session.OnHeartbeatTimer(5'999),
      gateway::order::SessionStatus::kOk);
  EXPECT_EQ(
      session.OnHeartbeatTimer(6'000),
      gateway::order::SessionStatus::kHeartbeatTimeout);

  ASSERT_TRUE(
      session.EnqueueReport(MakeExecReport(1, 50)).ok());
  ASSERT_TRUE(
      session.EnqueueReport(MakeExecReport(2, 100)).ok());
  ASSERT_EQ(session.last_output_sequence(), 3U);
  ASSERT_EQ(session.cached_output_count(), 2U);

  gateway::order::SessionResult resend =
      session.HandleResendRequest(2, 3);
  ASSERT_TRUE(resend.ok());
  ASSERT_EQ(resend.outputs.size(), 2U);
  EXPECT_EQ(resend.outputs[0].sequence, 2U);
  EXPECT_EQ(resend.outputs[1].sequence, 3U);

  EXPECT_EQ(
      session.HandleResendRequest(1, 3).status,
      gateway::order::SessionStatus::kResendUnavailable);
  EXPECT_EQ(
      session.HandleResendRequest(3, 2).status,
      gateway::order::SessionStatus::kResendRangeInvalid);
}

TEST(OrderEntryGatewayTest,
     ReplaysReportsAfterReconnectAndBlocksDuplicateOrders) {
  const std::string journal_name = UniqueJournalName();
  const auto layout = event_bus::ShmJournalLayout::Create(
      event_bus::kShmSlotSize<trading::OrderCommand>, 16);
  ASSERT_TRUE(layout.has_value());
  auto journal =
      event_bus::ShmJournal::Create(journal_name, *layout);
  ASSERT_NE(journal, nullptr);

  event_bus::ShmPublisher<trading::OrderCommand> publisher(*journal);
  event_bus::ShmSubscriber<trading::OrderCommand> subscriber(*journal);
  ASSERT_TRUE(publisher.valid());
  ASSERT_TRUE(subscriber.valid());

  gateway::order::OrderEntryGatewayConfig config;
  config.port = 0;
  config.session.heartbeat_timeout_ns = 2'000'000'000ULL;
  gateway::order::OrderEntryGateway gateway(
      config, Authenticate,
      [&publisher](const trading::OrderCommand& command) {
        return publisher.TryPush(command);
      });
  ASSERT_TRUE(gateway.Start());
  RunningGateway running(gateway);

  const int first_fd = ConnectTo(gateway.local_port());
  ASSERT_GE(first_fd, 0);

  // 首帧拆成两次发送，随后与下一帧合并，覆盖半包和粘包。
  const wire::EncodeResult encoded_logon =
      wire::EncodeOrderMessage(MakeLogon(), 1);
  const wire::EncodeResult encoded_new =
      wire::EncodeOrderMessage(MakeNewOrder(), 2);
  ASSERT_TRUE(encoded_logon.ok());
  ASSERT_TRUE(encoded_new.ok());
  ASSERT_TRUE(SendAll(
      first_fd,
      std::span<const std::byte>(encoded_logon.frame.bytes.data(), 10)));
  std::this_thread::sleep_for(20ms);
  ASSERT_TRUE(SendAll(
      first_fd,
      std::span<const std::byte>(
          encoded_logon.frame.bytes.data() + 10,
          encoded_logon.frame.size - 10)));
  ASSERT_TRUE(SendAll(
      first_fd,
      std::span<const std::byte>(
          encoded_new.frame.bytes.data(), encoded_new.frame.size)));

  const std::vector<wire::DecodedOrderFrame> first_responses =
      ReadFrames(first_fd, 1);
  ASSERT_EQ(first_responses.size(), 1U);
  EXPECT_EQ(first_responses.front().header.sequence, 1U);
  EXPECT_TRUE(std::holds_alternative<wire::HeartbeatMessage>(
      first_responses.front().message));

  trading::OrderCommand submitted;
  ASSERT_TRUE(WaitForOrder(subscriber, submitted));
  EXPECT_EQ(submitted.req_id, 1001U);
  EXPECT_EQ(submitted.account_id, 42U);

  ASSERT_TRUE(SendFrame(first_fd, MakeNewOrder(), 2));
  std::this_thread::sleep_for(50ms);
  trading::OrderCommand duplicate;
  EXPECT_FALSE(subscriber.TryPop(duplicate));

  ASSERT_TRUE(gateway.PublishReport(
      7, MakeExecReport(101, 50)));
  const std::vector<wire::DecodedOrderFrame> first_report =
      ReadFrames(first_fd, 1);
  ASSERT_EQ(first_report.size(), 1U);
  EXPECT_EQ(first_report.front().header.sequence, 2U);
  ::close(first_fd);
  std::this_thread::sleep_for(80ms);

  ASSERT_TRUE(gateway.PublishReport(
      7, MakeExecReport(102, 100)));
  ASSERT_TRUE(gateway.PublishReport(
      7, MakeExecReport(103, 150)));
  std::this_thread::sleep_for(80ms);

  const int second_fd = ConnectTo(gateway.local_port());
  ASSERT_GE(second_fd, 0);
  ASSERT_TRUE(SendFrame(second_fd, MakeLogon(), 3));
  ASSERT_TRUE(SendFrame(
      second_fd,
      wire::ResendRequestMessage{
          .session_id = 7,
          .begin_sequence = 2,
          .end_sequence = 4,
          .timestamp_ns = 8'000,
      },
      4));

  const std::vector<wire::DecodedOrderFrame> replay_messages =
      ReadFrames(second_fd, 4);
  ASSERT_EQ(replay_messages.size(), 4U);
  EXPECT_EQ(replay_messages[0].header.sequence, 5U);
  EXPECT_TRUE(std::holds_alternative<wire::HeartbeatMessage>(
      replay_messages[0].message));
  for (std::size_t index = 1; index < replay_messages.size(); ++index) {
    EXPECT_EQ(replay_messages[index].header.sequence, index + 1U);
    EXPECT_TRUE(std::holds_alternative<wire::ExecReportMessage>(
        replay_messages[index].message));
  }

  ASSERT_TRUE(SendFrame(second_fd, MakeNewOrder(), 2));
  std::this_thread::sleep_for(50ms);
  EXPECT_FALSE(subscriber.TryPop(duplicate));

  ::close(second_fd);
  static_cast<void>(event_bus::ShmJournal::Unlink(journal_name));
}

TEST(OrderEntryGatewayTest, RejectsSubmissionFailureAndClosesOnBadFrames) {
  gateway::order::OrderEntryGatewayConfig config;
  config.port = 0;
  config.session.heartbeat_timeout_ns = 2'000'000'000ULL;
  gateway::order::OrderEntryGateway gateway(
      config, Authenticate,
      [](const trading::OrderCommand&) { return false; });
  ASSERT_TRUE(gateway.Start());
  RunningGateway running(gateway);

  const int fd = ConnectTo(gateway.local_port());
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(SendFrame(fd, MakeLogon(), 1));
  ASSERT_TRUE(SendFrame(fd, MakeNewOrder(), 2));

  const std::vector<wire::DecodedOrderFrame> responses =
      ReadFrames(fd, 2);
  ASSERT_EQ(responses.size(), 2U);
  EXPECT_EQ(responses[0].header.sequence, 1U);
  EXPECT_TRUE(std::holds_alternative<wire::HeartbeatMessage>(
      responses[0].message));
  EXPECT_EQ(responses[1].header.sequence, 2U);
  const auto* reject =
      std::get_if<wire::RejectMessage>(&responses[1].message);
  ASSERT_NE(reject, nullptr);
  EXPECT_EQ(reject->reason,
            trading::RejectReason::kSystemUnavailable);

  ASSERT_TRUE(SendFrame(
      fd,
      wire::TestRequestMessage{
          .nonce = 77,
          .timestamp_ns = 9'000,
      },
      3));
  const std::vector<wire::DecodedOrderFrame> test_response =
      ReadFrames(fd, 1);
  ASSERT_EQ(test_response.size(), 1U);
  EXPECT_EQ(test_response.front().header.sequence, 3U);
  EXPECT_TRUE(std::holds_alternative<wire::HeartbeatMessage>(
      test_response.front().message));

  const wire::EncodeResult encoded =
      wire::EncodeOrderMessage(MakeNewOrder(), 4);
  ASSERT_TRUE(encoded.ok());
  std::array<std::byte, 24> invalid_prefix{};
  std::copy_n(
      encoded.frame.bytes.begin(),
      static_cast<std::ptrdiff_t>(invalid_prefix.size()),
      invalid_prefix.begin());
  invalid_prefix[0] = std::byte{0};
  ASSERT_TRUE(SendAll(fd, invalid_prefix));

  std::byte byte{};
  EXPECT_EQ(::recv(fd, &byte, 1, 0), 0);
  ::close(fd);
}

TEST(OrderEntryGatewayTest, ClosesSessionAfterHeartbeatTimeout) {
  gateway::order::OrderEntryGatewayConfig config;
  config.port = 0;
  config.session.heartbeat_timeout_ns = 20'000'000ULL;
  gateway::order::OrderEntryGateway gateway(
      config, Authenticate,
      [](const trading::OrderCommand&) { return true; });
  ASSERT_TRUE(gateway.Start());
  RunningGateway running(gateway);

  const int fd = ConnectTo(gateway.local_port());
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(SendFrame(fd, MakeLogon(), 1));
  ASSERT_EQ(ReadFrames(fd, 1).size(), 1U);
  std::this_thread::sleep_for(120ms);

  std::byte byte{};
  EXPECT_EQ(::recv(fd, &byte, 1, 0), 0);
  ::close(fd);
}

TEST(OrderEntryGatewayTest, LimitsOneSessionWithoutBlockingAnother) {
  const std::string journal_name = UniqueJournalName();
  const auto layout = event_bus::ShmJournalLayout::Create(
      event_bus::kShmSlotSize<trading::OrderCommand>, 8);
  ASSERT_TRUE(layout.has_value());
  auto journal =
      event_bus::ShmJournal::Create(journal_name, *layout);
  ASSERT_NE(journal, nullptr);
  event_bus::ShmPublisher<trading::OrderCommand> publisher(*journal);
  event_bus::ShmSubscriber<trading::OrderCommand> subscriber(*journal);

  gateway::order::OrderEntryGatewayConfig config;
  config.port = 0;
  config.session.rate_limit =
      gateway::order::TokenBucketConfig{
          .burst_tokens = 1,
          .refill_tokens_per_second = 1,
      };
  gateway::order::OrderEntryGateway gateway(
      config, Authenticate,
      [&publisher](const trading::OrderCommand& command) {
        return publisher.TryPush(command);
      });
  ASSERT_TRUE(gateway.Start());
  RunningGateway running(gateway);

  const int limited_fd = ConnectTo(gateway.local_port());
  ASSERT_GE(limited_fd, 0);
  ASSERT_TRUE(SendFrame(limited_fd, MakeLogon(7), 1));
  ASSERT_EQ(ReadFrames(limited_fd, 1).size(), 1U);

  const int other_fd = ConnectTo(gateway.local_port());
  ASSERT_GE(other_fd, 0);
  ASSERT_TRUE(SendFrame(other_fd, MakeLogon(8), 1));
  ASSERT_EQ(ReadFrames(other_fd, 1).size(), 1U);

  wire::NewOrderMessage first = MakeNewOrder();
  first.request_id = 2001;
  wire::NewOrderMessage other = MakeNewOrder();
  other.request_id = 2002;
  wire::NewOrderMessage limited = MakeNewOrder();
  limited.request_id = 2003;

  ASSERT_TRUE(SendFrame(limited_fd, first, 2));
  ASSERT_TRUE(SendFrame(other_fd, other, 2));
  ASSERT_TRUE(SendFrame(limited_fd, limited, 3));

  const std::vector<wire::DecodedOrderFrame> reject_frame =
      ReadFrames(limited_fd, 1);
  ASSERT_EQ(reject_frame.size(), 1U);
  EXPECT_EQ(reject_frame.front().header.sequence, 2U);
  const auto* reject =
      std::get_if<wire::RejectMessage>(&reject_frame.front().message);
  ASSERT_NE(reject, nullptr);
  EXPECT_EQ(reject->request_id, 2003U);
  EXPECT_EQ(reject->reason, trading::RejectReason::kRateLimited);

  std::vector<std::uint64_t> accepted_ids;
  for (int index = 0; index < 2; ++index) {
    trading::OrderCommand command;
    ASSERT_TRUE(WaitForOrder(subscriber, command));
    accepted_ids.push_back(command.req_id);
  }
  std::sort(accepted_ids.begin(), accepted_ids.end());
  EXPECT_EQ(accepted_ids,
            (std::vector<std::uint64_t>{2001, 2002}));

  std::this_thread::sleep_for(50ms);
  trading::OrderCommand blocked;
  EXPECT_FALSE(subscriber.TryPop(blocked));

  ASSERT_TRUE(SendFrame(
      limited_fd,
      wire::TestRequestMessage{.nonce = 1, .timestamp_ns = 10'000},
      4));
  const std::vector<wire::DecodedOrderFrame> test_response =
      ReadFrames(limited_fd, 1);
  ASSERT_EQ(test_response.size(), 1U);
  EXPECT_EQ(test_response.front().header.sequence, 3U);
  EXPECT_TRUE(std::holds_alternative<wire::HeartbeatMessage>(
      test_response.front().message));

  ::close(limited_fd);
  ::close(other_fd);
  static_cast<void>(event_bus::ShmJournal::Unlink(journal_name));
}

TEST(OrderEntryGatewayTest, AcceptsValidBurstLargerThanInputBufferLimit) {
  constexpr std::size_t kOrderCount = 840;  // 840 * 88 B = 73,920 B (> 64 KiB)
  std::atomic<std::size_t> submitted_count{0};
  std::atomic<std::uint64_t> last_req_id{0};

  gateway::order::OrderEntryGatewayConfig config;
  config.port = 0;
  ASSERT_EQ(config.max_input_buffer_bytes, 64U * 1024U);
  config.session.heartbeat_timeout_ns = 5'000'000'000ULL;
  config.session.rate_limit = gateway::order::TokenBucketConfig{
      .burst_tokens = 2000,
      .refill_tokens_per_second = 2000,
  };
  gateway::order::OrderEntryGateway gateway(
      config, Authenticate,
      [&](const trading::OrderCommand& command) {
        last_req_id.store(command.req_id, std::memory_order_release);
        submitted_count.fetch_add(1, std::memory_order_acq_rel);
        return true;
      });
  ASSERT_TRUE(gateway.Start());
  RunningGateway running(gateway);

  const int fd = ConnectTo(gateway.local_port());
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(SendFrame(fd, MakeLogon(), 1));
  ASSERT_EQ(ReadFrames(fd, 1).size(), 1U);

  std::vector<std::byte> burst;
  burst.reserve(kOrderCount * 88);
  for (std::size_t i = 0; i < kOrderCount; ++i) {
    wire::NewOrderMessage order = MakeNewOrder();
    order.request_id = 10'000 + i;
    const wire::EncodeResult encoded =
        wire::EncodeOrderMessage(order, 2 + i);
    ASSERT_TRUE(encoded.ok());
    burst.insert(burst.end(), encoded.frame.bytes.begin(),
                 encoded.frame.bytes.begin() +
                     static_cast<std::ptrdiff_t>(encoded.frame.size));
  }
  ASSERT_GT(burst.size(), config.max_input_buffer_bytes);
  ASSERT_TRUE(SendAll(fd, burst));

  ASSERT_TRUE(SendFrame(
      fd,
      wire::TestRequestMessage{.nonce = 99, .timestamp_ns = 20'000},
      2 + kOrderCount));
  const std::vector<wire::DecodedOrderFrame> response =
      ReadFrames(fd, 1);
  ASSERT_EQ(response.size(), 1U);
  EXPECT_EQ(response.front().header.sequence, 2U);
  EXPECT_TRUE(std::holds_alternative<wire::HeartbeatMessage>(
      response.front().message));
  EXPECT_EQ(submitted_count.load(std::memory_order_acquire), kOrderCount);
  EXPECT_EQ(last_req_id.load(std::memory_order_acquire),
            10'000U + kOrderCount - 1U);

  ::close(fd);
}

TEST(OrderEntryGatewayTest, ClosesOnIncompleteFrameExceedingInputBufferLimit) {
  gateway::order::OrderEntryGatewayConfig config;
  config.port = 0;
  config.max_input_buffer_bytes = 16;  // 小于 24 B 帧头，17 B 合法前缀即触发超限。
  config.session.heartbeat_timeout_ns = 5'000'000'000ULL;
  gateway::order::OrderEntryGateway gateway(
      config, Authenticate,
      [](const trading::OrderCommand&) { return true; });
  ASSERT_TRUE(gateway.Start());
  RunningGateway running(gateway);

  const int fd = ConnectTo(gateway.local_port());
  ASSERT_GE(fd, 0);
  const wire::EncodeResult encoded =
      wire::EncodeOrderMessage(MakeLogon(), 1);
  ASSERT_TRUE(encoded.ok());
  ASSERT_GT(encoded.frame.size, config.max_input_buffer_bytes);
  const std::size_t prefix_len = config.max_input_buffer_bytes + 1;
  ASSERT_TRUE(SendAll(
      fd, std::span<const std::byte>(encoded.frame.bytes.data(), prefix_len)));

  std::byte byte{};
  EXPECT_EQ(::recv(fd, &byte, 1, 0), 0);
  ::close(fd);
}

}  // namespace
