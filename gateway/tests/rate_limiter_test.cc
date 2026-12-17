#include "gateway/order/rate_limiter.h"
#include "gateway/order/session_fsm.h"

#include <cstdint>
#include <gtest/gtest.h>
#include <limits>
#include <optional>
#include <stdexcept>
#include <variant>

namespace {

using namespace gateway::order;
namespace wire = gateway::wire;

wire::DecodedOrderFrame MakeNewOrderFrame(
    std::uint64_t sequence, std::uint64_t request_id) {
  return wire::DecodedOrderFrame{
      .header =
          wire::FrameHeader{
              .sequence = sequence,
          },
      .message =
          wire::NewOrderMessage{
              .request_id = request_id,
              .account_id = 42,
              .timestamp_ns = sequence * 100,
              .price = 10'000,
              .qty = 100,
              .symbol_id = 1,
              .side = trading::Side::kBuy,
              .order_type = trading::OrderType::kLimit,
          },
  };
}

TEST(TokenBucketRateLimiterTest, RefillsExactlyAndTreatsTheBucketAsWholeTokens) {
  TokenBucketRateLimiter limiter(TokenBucketConfig{
      .burst_tokens = 3,
      .refill_tokens_per_second = 2,
  });
  constexpr std::uint64_t kStart = 10'000;
  EXPECT_TRUE(limiter.TryConsume(kStart));
  EXPECT_TRUE(limiter.TryConsume(kStart));
  EXPECT_TRUE(limiter.TryConsume(kStart));
  EXPECT_FALSE(limiter.TryConsume(kStart));
  EXPECT_EQ(limiter.AvailableTokens(kStart), 0U);

  // 499.999999 ms 只累计 999999998 个纳令牌，不能提前放行。
  EXPECT_FALSE(limiter.TryConsume(kStart + 499'999'999));
  EXPECT_EQ(limiter.AvailableTokens(kStart + 499'999'999), 0U);

  // 下一纳秒与上次部分累计合并后恰好形成 1 个令牌。
  EXPECT_TRUE(limiter.TryConsume(kStart + 500'000'000));
  EXPECT_FALSE(limiter.TryConsume(kStart + 500'000'000));
}

TEST(TokenBucketRateLimiterTest, CapsRefillWithoutOverflowOrBackwardTime) {
  TokenBucketRateLimiter limiter(TokenBucketConfig{
      .burst_tokens = 2,
      .refill_tokens_per_second = 3,
  });
  EXPECT_TRUE(limiter.TryConsume(1'000));
  EXPECT_TRUE(limiter.TryConsume(1'000));
  EXPECT_FALSE(limiter.TryConsume(500));

  constexpr std::uint64_t kLateTime =
      std::numeric_limits<std::uint64_t>::max();
  EXPECT_TRUE(limiter.TryConsume(kLateTime));
  EXPECT_TRUE(limiter.TryConsume(kLateTime));
  EXPECT_FALSE(limiter.TryConsume(kLateTime));
}

TEST(TokenBucketRateLimiterTest, RejectsInvalidConfiguration) {
  EXPECT_THROW(
      TokenBucketRateLimiter(TokenBucketConfig{
          .burst_tokens = 0,
          .refill_tokens_per_second = 1,
      }),
      std::invalid_argument);
  EXPECT_THROW(
      TokenBucketRateLimiter(TokenBucketConfig{
          .burst_tokens = 1,
          .refill_tokens_per_second = 0,
      }),
      std::invalid_argument);
}

TEST(SessionRateLimitTest, LimitsValidOrdersAndRefillsOnLogicalSession) {
  SessionFSM session(
      1,
      [](SessionId, const wire::LogonMessage&) {
        return std::optional<trading::AccountId>{42};
      },
      SessionConfig{
          .heartbeat_timeout_ns = 5'000'000'000ULL,
          .output_cache_capacity = 16,
          .rate_limit =
              TokenBucketConfig{
                  .burst_tokens = 3,
                  .refill_tokens_per_second = 1,
              },
      });

  ASSERT_TRUE(
      session
          .OnClientFrame(
              wire::DecodedOrderFrame{
                  .header =
                      wire::FrameHeader{
                          .sequence = 1,
                      },
                  .message =
                      wire::LogonMessage{
                          .session_id = 1,
                          .timestamp_ns = 1'000,
                      },
              },
              1'000)
          .ok());

  for (std::uint64_t sequence = 2; sequence <= 4; ++sequence) {
    const SessionResult accepted =
        session.OnClientFrame(
            MakeNewOrderFrame(sequence, sequence), 2'000);
    ASSERT_TRUE(accepted.ok());
    ASSERT_TRUE(accepted.command.has_value());
  }

  const SessionResult limited =
      session.OnClientFrame(MakeNewOrderFrame(5, 5), 2'000);
  EXPECT_EQ(limited.status, SessionStatus::kRateLimited);
  EXPECT_FALSE(limited.command.has_value());
  ASSERT_EQ(limited.outputs.size(), 1U);
  const auto* reject =
      std::get_if<wire::RejectMessage>(
          &limited.outputs.front().message);
  ASSERT_NE(reject, nullptr);
  EXPECT_EQ(reject->reason, trading::RejectReason::kRateLimited);

  const SessionResult resent = session.HandleResendRequest(2, 2);
  ASSERT_TRUE(resent.ok());
  ASSERT_EQ(resent.outputs.size(), 1U);
  EXPECT_TRUE(std::holds_alternative<wire::RejectMessage>(
      resent.outputs.front().message));

  const SessionResult refilled =
      session.OnClientFrame(
          MakeNewOrderFrame(6, 6), 1'000'002'000);
  EXPECT_TRUE(refilled.ok());
  EXPECT_TRUE(refilled.command.has_value());
}

TEST(SessionRateLimitTest, InvalidOrdersDoNotConsumeTokens) {
  SessionFSM session(
      1,
      [](SessionId, const wire::LogonMessage&) {
        return std::optional<trading::AccountId>{42};
      },
      SessionConfig{
          .heartbeat_timeout_ns = 30'000'000'000ULL,
          .output_cache_capacity = 4096,
          .rate_limit =
              TokenBucketConfig{
                  .burst_tokens = 1,
                  .refill_tokens_per_second = 1,
              },
      });
  ASSERT_TRUE(
      session
          .OnClientFrame(
              wire::DecodedOrderFrame{
                  .header =
                      wire::FrameHeader{
                          .sequence = 1,
                      },
                  .message =
                      wire::LogonMessage{
                          .session_id = 1,
                      },
              },
              1'000)
          .ok());

  wire::DecodedOrderFrame invalid = MakeNewOrderFrame(2, 2);
  std::get<wire::NewOrderMessage>(invalid.message).qty = 0;
  EXPECT_EQ(
      session.OnClientFrame(invalid, 2'000).status,
      SessionStatus::kInvalidRequest);

  const SessionResult valid =
      session.OnClientFrame(MakeNewOrderFrame(3, 3), 2'000);
  EXPECT_TRUE(valid.ok());
  EXPECT_TRUE(valid.command.has_value());
}

TEST(SessionRateLimitTest, CancelsShareTheSessionOrderBucket) {
  SessionFSM session(
      1,
      [](SessionId, const wire::LogonMessage&) {
        return std::optional<trading::AccountId>{42};
      },
      SessionConfig{
          .heartbeat_timeout_ns = 30'000'000'000ULL,
          .output_cache_capacity = 16,
          .rate_limit =
              TokenBucketConfig{
                  .burst_tokens = 1,
                  .refill_tokens_per_second = 1,
              },
      });
  ASSERT_TRUE(
      session
          .OnClientFrame(
              wire::DecodedOrderFrame{
                  .header =
                      wire::FrameHeader{
                          .sequence = 1,
                      },
                  .message =
                      wire::LogonMessage{
                          .session_id = 1,
                      },
              },
              1'000)
          .ok());
  ASSERT_TRUE(
      session.OnClientFrame(MakeNewOrderFrame(2, 2), 2'000).ok());

  const SessionResult limited =
      session.OnClientFrame(
          wire::DecodedOrderFrame{
              .header =
                  wire::FrameHeader{
                      .sequence = 3,
                  },
              .message =
                  wire::CancelOrderMessage{
                      .request_id = 3,
                      .order_id = 99,
                      .timestamp_ns = 2'000,
                      .symbol_id = 1,
                  },
          },
          2'000);
  EXPECT_EQ(limited.status, SessionStatus::kRateLimited);
  EXPECT_FALSE(limited.command.has_value());
  ASSERT_EQ(limited.outputs.size(), 1U);
  const auto* reject =
      std::get_if<wire::RejectMessage>(
          &limited.outputs.front().message);
  ASSERT_NE(reject, nullptr);
  EXPECT_EQ(reject->cmd_type, trading::CmdType::kCancelOrder);
  EXPECT_EQ(reject->reason, trading::RejectReason::kRateLimited);
}

}  // namespace
