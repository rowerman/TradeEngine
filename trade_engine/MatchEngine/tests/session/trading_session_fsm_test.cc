#include "matchcore/session/trading_session_fsm.h"

#include <array>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <vector>

#include <gtest/gtest.h>

namespace {

using trading::SessionPhase;

constexpr std::array<SessionPhase, 6> kPhases{
    SessionPhase::kPreOpen,
    SessionPhase::kOpeningAuction,
    SessionPhase::kContinuous,
    SessionPhase::kBreak,
    SessionPhase::kClosingAuction,
    SessionPhase::kClosed,
};

TEST(TradingSessionFSMTest, AcceptsOnlyAdjacentForwardTransitions) {
  for (std::size_t from_index = 0; from_index < kPhases.size();
       ++from_index) {
    for (std::size_t to_index = 0; to_index < kPhases.size();
         ++to_index) {
      matchcore::TradingSessionFSM fsm(kPhases[from_index]);
      std::vector<trading::SessionTransitionEvent> events;
      fsm.AddTransitionListener(
          [&events](const trading::SessionTransitionEvent& event) {
            events.push_back(event);
          });

      const bool expected = from_index + 1 == to_index;
      const bool transitioned = fsm.TransitionTo(
          kPhases[to_index], 41, 9'876'543);

      EXPECT_EQ(transitioned, expected)
          << "from=" << from_index << " to=" << to_index;
      EXPECT_EQ(fsm.phase(), expected ? kPhases[to_index]
                                      : kPhases[from_index]);
      EXPECT_EQ(events.size(), expected ? 1U : 0U);
      if (expected) {
        EXPECT_EQ(events.front().previous_phase, kPhases[from_index]);
        EXPECT_EQ(events.front().next_phase, kPhases[to_index]);
      }
    }
  }
}

TEST(TradingSessionFSMTest, RecordsTransitionMetadata) {
  matchcore::TradingSessionFSM fsm;
  trading::SessionTransitionEvent recorded{};
  fsm.AddTransitionListener(
      [&recorded](const trading::SessionTransitionEvent& event) {
        recorded = event;
      });

  ASSERT_TRUE(fsm.TransitionTo(SessionPhase::kOpeningAuction, 17, 1234));

  EXPECT_EQ(fsm.phase(), SessionPhase::kOpeningAuction);
  EXPECT_EQ(recorded.timestamp_ns, 1234U);
  EXPECT_EQ(recorded.previous_phase, SessionPhase::kPreOpen);
  EXPECT_EQ(recorded.next_phase, SessionPhase::kOpeningAuction);
  EXPECT_EQ(recorded.meta.seq_no, 17U);
  EXPECT_EQ(recorded.meta.session_phase,
            static_cast<std::uint8_t>(SessionPhase::kOpeningAuction));
  for (const std::uint8_t byte : recorded.reserved) {
    EXPECT_EQ(byte, 0U);
  }
}

TEST(TradingSessionFSMTest, RejectsInvalidInitialAndTransitionPhases) {
  const auto invalid =
      static_cast<SessionPhase>(std::numeric_limits<std::uint8_t>::max());
  EXPECT_THROW(static_cast<void>(matchcore::TradingSessionFSM(invalid)),
               std::invalid_argument);

  matchcore::TradingSessionFSM fsm;
  EXPECT_FALSE(fsm.TransitionTo(invalid));
  EXPECT_EQ(fsm.phase(), SessionPhase::kPreOpen);
}

TEST(TradingSessionFSMTest, EnforcesOrderPermissionsByPhase) {
  constexpr std::array<std::array<bool, 4>, 6> expected{{
      {true, false, false, false},
      {true, false, false, false},
      {true, true, true, true},
      {false, false, false, false},
      {true, false, false, false},
      {false, false, false, false},
  }};
  constexpr std::array<trading::OrderType, 4> order_types{
      trading::OrderType::kLimit,
      trading::OrderType::kMarket,
      trading::OrderType::kIOC,
      trading::OrderType::kFOK,
  };

  for (std::size_t phase_index = 0; phase_index < kPhases.size();
       ++phase_index) {
    matchcore::TradingSessionFSM fsm(kPhases[phase_index]);
    for (std::size_t type_index = 0; type_index < order_types.size();
         ++type_index) {
      EXPECT_EQ(fsm.CanAcceptOrder(order_types[type_index]),
                expected[phase_index][type_index])
          << "phase=" << phase_index << " type=" << type_index;
    }
  }

  matchcore::TradingSessionFSM continuous(SessionPhase::kContinuous);
  EXPECT_FALSE(continuous.CanAcceptOrder(
      static_cast<trading::OrderType>(255)));
}

TEST(TradingSessionFSMTest, RejectsCancelsInAuctionAndClosedPeriods) {
  constexpr std::array<bool, 6> expected{
      true, false, true, false, false, false};

  for (std::size_t index = 0; index < kPhases.size(); ++index) {
    matchcore::TradingSessionFSM fsm(kPhases[index]);
    EXPECT_EQ(fsm.CanCancelOrder(), expected[index])
        << "phase=" << index;
  }
}

TEST(TradingSessionFSMTest, BroadcastsToStableListenerSnapshot) {
  matchcore::TradingSessionFSM fsm;
  std::vector<std::uint64_t> first_timestamps;
  std::vector<std::uint64_t> second_timestamps;
  matchcore::TradingSessionFSM::ListenerId first_id = 0;

  first_id = fsm.AddTransitionListener(
      [&](const trading::SessionTransitionEvent& event) {
        first_timestamps.push_back(event.timestamp_ns);
        EXPECT_TRUE(fsm.RemoveTransitionListener(first_id));
      });
  const auto second_id = fsm.AddTransitionListener(
      [&second_timestamps](
          const trading::SessionTransitionEvent& event) {
        second_timestamps.push_back(event.timestamp_ns);
      });

  ASSERT_TRUE(fsm.TransitionTo(
      SessionPhase::kOpeningAuction, 1, 100));
  ASSERT_TRUE(fsm.TransitionTo(SessionPhase::kContinuous, 2, 200));

  EXPECT_EQ(first_timestamps,
            (std::vector<std::uint64_t>{100}));
  EXPECT_EQ(second_timestamps,
            (std::vector<std::uint64_t>{100, 200}));
  EXPECT_TRUE(fsm.RemoveTransitionListener(second_id));
  EXPECT_FALSE(fsm.RemoveTransitionListener(second_id));
  EXPECT_THROW(
      fsm.AddTransitionListener(
          matchcore::TradingSessionFSM::TransitionListener{}),
      std::invalid_argument);
}

}  // namespace
