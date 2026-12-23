#include "trading_common/events.h"
#include "trading_common/types.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <type_traits>
#include <variant>

namespace {

static_assert(std::is_standard_layout_v<trading::TraceAndOrderMeta>);
static_assert(std::is_trivially_copyable_v<trading::TraceAndOrderMeta>);
static_assert(sizeof(trading::TraceAndOrderMeta) == 64);
static_assert(alignof(trading::TraceAndOrderMeta) == 64);

static_assert(std::is_standard_layout_v<trading::OrderCommand>);
static_assert(std::is_trivially_copyable_v<trading::OrderCommand>);
static_assert(sizeof(trading::OrderCommand) == 128);
static_assert(alignof(trading::OrderCommand) == 64);
static_assert(offsetof(trading::OrderCommand, meta) == 64);

static_assert(std::is_trivially_copyable_v<trading::MatchEvent>);
static_assert(sizeof(trading::MatchEvent) == 256);
static_assert(alignof(trading::MatchEvent) == 64);
static_assert(std::variant_size_v<trading::MatchEvent> == 4);

static_assert(std::is_standard_layout_v<trading::MarketFeedFrame>);
static_assert(std::is_trivially_copyable_v<trading::MarketFeedFrame>);
static_assert(sizeof(trading::MarketFeedFrame) == 128);
static_assert(alignof(trading::MarketFeedFrame) == 64);
static_assert(offsetof(trading::MarketFeedFrame, meta) == 64);

static_assert(std::is_standard_layout_v<trading::SessionTransitionEvent>);
static_assert(std::is_trivially_copyable_v<trading::SessionTransitionEvent>);
static_assert(sizeof(trading::SessionTransitionEvent) == 128);
static_assert(alignof(trading::SessionTransitionEvent) == 64);
static_assert(offsetof(trading::SessionTransitionEvent, previous_phase) == 8);
static_assert(offsetof(trading::SessionTransitionEvent, next_phase) == 9);
static_assert(offsetof(trading::SessionTransitionEvent, meta) == 64);

TEST(LayoutTest, InitializesTraceMetaToSafeValues) {
  const trading::TraceAndOrderMeta meta{};

  EXPECT_EQ(meta.seq_no, 0U);
  EXPECT_EQ(meta.term_epoch, 0U);
  EXPECT_EQ(meta.ts_ingress_ns, 0U);
  EXPECT_EQ(meta.ts_risk_ns, 0U);
  EXPECT_EQ(meta.ts_match_ns, 0U);
  EXPECT_EQ(meta.ts_egress_ns, 0U);
  EXPECT_EQ(meta.event_type, 0U);
  EXPECT_EQ(meta.session_phase, 0U);
  EXPECT_EQ(meta.flags, 0U);
  for (const std::uint8_t byte : meta.reserved) {
    EXPECT_EQ(byte, 0U);
  }
}

TEST(LayoutTest, PreservesMetaInOrderAndMarketContracts) {
  trading::OrderCommand command{};
  command.meta.seq_no = 11;
  command.meta.term_epoch = 7;
  command.meta.ts_ingress_ns = 101;

  trading::MarketFeedFrame frame{};
  frame.meta.seq_no = 12;
  frame.meta.event_type = 3;
  frame.meta.session_phase = 2;
  frame.meta.flags = trading::kMarketFeedFlagSnapshot;

  EXPECT_EQ(command.meta.seq_no, 11U);
  EXPECT_EQ(command.meta.term_epoch, 7U);
  EXPECT_EQ(command.meta.ts_ingress_ns, 101U);
  EXPECT_EQ(frame.meta.seq_no, 12U);
  EXPECT_EQ(frame.meta.event_type, 3U);
  EXPECT_EQ(frame.meta.session_phase, 2U);
  EXPECT_EQ(frame.meta.flags, trading::kMarketFeedFlagSnapshot);
}

TEST(LayoutTest, InitializesSessionTransitionEventWithSafeDefaults) {
  const trading::SessionTransitionEvent event{};

  EXPECT_EQ(event.timestamp_ns, 0U);
  EXPECT_EQ(event.previous_phase, trading::SessionPhase::kPreOpen);
  EXPECT_EQ(event.next_phase, trading::SessionPhase::kPreOpen);
  for (const std::uint8_t byte : event.reserved) {
    EXPECT_EQ(byte, 0U);
  }
  EXPECT_EQ(event.meta.session_phase, 0U);
}

TEST(LayoutTest, CarriesMetaInEveryMatchEventAlternative) {
  trading::OrderAckEvent ack{};
  ack.meta.seq_no = 21;
  trading::TradeEvent trade{};
  trade.meta.seq_no = 22;
  trading::OrderCanceledEvent canceled{};
  canceled.meta.seq_no = 23;
  trading::OrderRejectedEvent rejected{};
  rejected.meta.seq_no = 24;

  const trading::MatchEvent event = trading::TradeEvent{
      .meta = trading::TraceAndOrderMeta{.seq_no = 25},
  };
  const auto& stored = std::get<trading::TradeEvent>(event);

  EXPECT_EQ(ack.meta.seq_no, 21U);
  EXPECT_EQ(trade.meta.seq_no, 22U);
  EXPECT_EQ(canceled.meta.seq_no, 23U);
  EXPECT_EQ(rejected.meta.seq_no, 24U);
  EXPECT_EQ(stored.meta.seq_no, 25U);
}

}  // namespace
