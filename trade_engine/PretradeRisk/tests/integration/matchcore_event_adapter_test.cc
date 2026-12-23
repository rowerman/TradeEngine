#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

#include "riskgate/gateway/matchcore_event_adapter.h"
#include "riskgate/gateway/risk_gateway.h"

namespace {

struct Delivery {
  enum class Kind {
    kTrade,
    kOrder,
  };

  Kind kind{Kind::kOrder};
  trading::MatchEvent event;
  trading::Side account_side{trading::Side::kBuy};
  trading::AccountId account_id{0};
};

class RecordingRouter : public riskgate::MatchEventRouter {
 public:
  bool EnqueueTrade(const trading::TradeEvent& event,
                    trading::Side account_side) override {
    const trading::AccountId account_id =
        account_side == trading::Side::kBuy
            ? event.BuyerAccountId()
            : event.SellerAccountId();
    std::lock_guard lock(mutex_);
    deliveries.push_back({
        .kind = Delivery::Kind::kTrade,
        .event = event,
        .account_side = account_side,
        .account_id = account_id,
    });
    return true;
  }

  bool EnqueueOrderEvent(
      const trading::MatchEvent& event) override {
    const trading::AccountId account_id = std::visit(
        [](const auto& value) {
          using Event = std::decay_t<decltype(value)>;
          if constexpr (std::is_same_v<Event,
                                      trading::TradeEvent>) {
            return trading::AccountId{0};
          } else {
            return value.account_id;
          }
        },
        event);
    std::lock_guard lock(mutex_);
    deliveries.push_back({
        .kind = Delivery::Kind::kOrder,
        .event = event,
        .account_id = account_id,
    });
    return true;
  }

  std::vector<Delivery> Snapshot() const {
    std::lock_guard lock(mutex_);
    return deliveries;
  }

  std::vector<Delivery> deliveries;

 private:
  mutable std::mutex mutex_;
};

class BlockingRouter : public riskgate::MatchEventRouter {
 public:
  bool EnqueueTrade(const trading::TradeEvent&,
                    trading::Side) override {
    entered.store(true, std::memory_order_release);
    while (!release.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    return true;
  }

  bool EnqueueOrderEvent(const trading::MatchEvent&) override {
    return true;
  }

  std::atomic<bool> entered{false};
  std::atomic<bool> release{false};
};

class MemoryConfigClient : public riskgate::RiskConfigKvClient {
 public:
  riskgate::ConfigKvGetStatus Get(std::string_view,
                                  std::string* value) override {
    if (!value_.has_value()) {
      return riskgate::ConfigKvGetStatus::kNotFound;
    }
    *value = *value_;
    return riskgate::ConfigKvGetStatus::kOk;
  }

  bool Put(std::string_view, std::string_view value) override {
    value_ = std::string(value);
    return true;
  }

 private:
  std::optional<std::string> value_;
};

trading::TradeEvent MakeTrade(trading::AccountId maker_account_id,
                              trading::AccountId taker_account_id,
                              trading::Side aggressor_side =
                                  trading::Side::kBuy) {
  return {
      .trade_id = 42,
      .symbol_id = 7,
      .aggressor_side = aggressor_side,
      .exec_price = trading::ToFixedPrice(10.0),
      .exec_qty = 10,
      .maker_order_id = 2,
      .maker_account_id = maker_account_id,
      .maker_leaves_qty = 0,
      .taker_order_id = 1,
      .taker_account_id = taker_account_id,
      .taker_leaves_qty = 0,
      .timestamp_ns = 100,
  };
}

trading::OrderAckEvent MakeAck(trading::AccountId account_id) {
  return {
      .req_id = 1,
      .order_id = 1,
      .account_id = account_id,
      .symbol_id = 7,
      .side = trading::Side::kBuy,
      .order_type = trading::OrderType::kLimit,
      .price = trading::ToFixedPrice(10.0),
      .qty = 10,
      .timestamp_ns = 101,
  };
}

trading::OrderCanceledEvent MakeCanceled(
    trading::AccountId account_id) {
  return {
      .req_id = 2,
      .order_id = 2,
      .account_id = account_id,
      .symbol_id = 7,
      .side = trading::Side::kSell,
      .canceled_qty = 10,
      .timestamp_ns = 102,
  };
}

trading::OrderRejectedEvent MakeRejected(
    trading::AccountId account_id) {
  return {
      .req_id = 3,
      .order_id = 3,
      .account_id = account_id,
      .symbol_id = 7,
      .side = trading::Side::kBuy,
      .reason = trading::RejectReason::kInvalidOrder,
      .cmd_type = trading::CmdType::kNewOrder,
      .price = trading::ToFixedPrice(10.0),
      .qty = 10,
      .timestamp_ns = 103,
  };
}

riskgate::RiskConfig MakeConfig() {
  riskgate::RiskConfig config;
  config.symbol_limits.emplace(
      trading::SymbolId{7},
      riskgate::SymbolLimitConfig{
          .prev_close_price = trading::ToFixedPrice(10.0),
          .upper_limit_price = trading::ToFixedPrice(11.0),
          .lower_limit_price = trading::ToFixedPrice(9.0),
          .tick_size = trading::kPriceTick,
      });
  return config;
}

TEST(MatchCoreEventAdapterTest, RoutesTradeToMakerThenTaker) {
  RecordingRouter router;
  riskgate::MatchCoreEventAdapter adapter(router);
  matchcore::MatchEventSink& sink = adapter;

  trading::TradeEvent trade = MakeTrade(20, 10);
  sink.PublishMatchEvent(trade);
  trade.exec_price = 1;
  trade.trade_id = 99;

  const std::vector<Delivery> deliveries = router.Snapshot();
  ASSERT_EQ(deliveries.size(), 2U);
  EXPECT_EQ(deliveries[0].kind, Delivery::Kind::kTrade);
  EXPECT_EQ(deliveries[0].account_id, 20U);
  EXPECT_EQ(deliveries[0].account_side, trading::Side::kSell);
  EXPECT_EQ(deliveries[1].account_id, 10U);
  EXPECT_EQ(deliveries[1].account_side, trading::Side::kBuy);

  const auto* maker =
      std::get_if<trading::TradeEvent>(&deliveries[0].event);
  const auto* taker =
      std::get_if<trading::TradeEvent>(&deliveries[1].event);
  ASSERT_NE(maker, nullptr);
  ASSERT_NE(taker, nullptr);
  EXPECT_EQ(maker->trade_id, 42U);
  EXPECT_EQ(taker->exec_price, trading::ToFixedPrice(10.0));

  const riskgate::MatchCoreAdapterSession session = adapter.Session();
  EXPECT_EQ(session.published_events, 1U);
  EXPECT_EQ(session.routed_deliveries, 2U);
  EXPECT_EQ(session.failed_deliveries, 0U);
}

TEST(MatchCoreEventAdapterTest, KeepsBothRolesForSameAccount) {
  RecordingRouter router;
  riskgate::MatchCoreEventAdapter adapter(router);
  matchcore::MatchEventSink& sink = adapter;

  sink.PublishMatchEvent(MakeTrade(9, 9, trading::Side::kSell));

  const std::vector<Delivery> deliveries = router.Snapshot();
  ASSERT_EQ(deliveries.size(), 2U);
  EXPECT_EQ(deliveries[0].account_id, 9U);
  EXPECT_EQ(deliveries[0].account_side, trading::Side::kBuy);
  EXPECT_EQ(deliveries[1].account_id, 9U);
  EXPECT_EQ(deliveries[1].account_side, trading::Side::kSell);
}

TEST(MatchCoreEventAdapterTest, RoutesSingleEventsInFifoOrder) {
  RecordingRouter router;
  riskgate::MatchCoreEventAdapter adapter(router);
  matchcore::MatchEventSink& sink = adapter;

  sink.PublishMatchEvent(MakeAck(1));
  sink.PublishMatchEvent(MakeCanceled(2));
  sink.PublishMatchEvent(MakeRejected(3));

  const std::vector<Delivery> deliveries = router.Snapshot();
  ASSERT_EQ(deliveries.size(), 3U);
  EXPECT_EQ(deliveries[0].account_id, 1U);
  EXPECT_TRUE(std::holds_alternative<trading::OrderAckEvent>(
      deliveries[0].event));
  EXPECT_EQ(deliveries[1].account_id, 2U);
  EXPECT_TRUE(std::holds_alternative<trading::OrderCanceledEvent>(
      deliveries[1].event));
  EXPECT_EQ(deliveries[2].account_id, 3U);
  EXPECT_TRUE(std::holds_alternative<trading::OrderRejectedEvent>(
      deliveries[2].event));

  const riskgate::MatchCoreAdapterSession session = adapter.Session();
  EXPECT_EQ(session.published_events, 3U);
  EXPECT_EQ(session.routed_deliveries, 3U);
  EXPECT_EQ(session.failed_deliveries, 0U);
}

TEST(MatchCoreEventAdapterTest, RejectsInvalidTradeAggressor) {
  RecordingRouter router;
  riskgate::MatchCoreEventAdapter adapter(router);
  matchcore::MatchEventSink& sink = adapter;
  trading::TradeEvent trade = MakeTrade(1, 2);
  trade.aggressor_side = static_cast<trading::Side>(9);

  sink.PublishMatchEvent(trade);

  EXPECT_TRUE(router.Snapshot().empty());
  const riskgate::MatchCoreAdapterSession session = adapter.Session();
  EXPECT_EQ(session.published_events, 1U);
  EXPECT_EQ(session.routed_deliveries, 0U);
  EXPECT_EQ(session.failed_deliveries, 2U);
}

TEST(MatchCoreEventAdapterTest, PublishWaitsForRouterDelivery) {
  BlockingRouter router;
  riskgate::MatchCoreEventAdapter adapter(router);
  std::atomic<bool> returned{false};
  std::jthread publisher([&] {
    adapter.PublishMatchEvent(MakeTrade(1, 2));
    returned.store(true, std::memory_order_release);
  });

  while (!router.entered.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  EXPECT_FALSE(returned.load(std::memory_order_acquire));
  router.release.store(true, std::memory_order_release);
  publisher.join();
  EXPECT_TRUE(returned.load(std::memory_order_acquire));
}

TEST(MatchCoreEventAdapterTest, CountsConcurrentPublishes) {
  constexpr std::size_t kThreadCount = 4;
  constexpr std::size_t kEventsPerThread = 2500;
  RecordingRouter router;
  riskgate::MatchCoreEventAdapter adapter(router);
  std::vector<std::jthread> publishers;
  publishers.reserve(kThreadCount);

  for (std::size_t thread_id = 0; thread_id < kThreadCount;
       ++thread_id) {
    publishers.emplace_back([&, thread_id] {
      for (std::size_t index = 0; index < kEventsPerThread; ++index) {
        if ((thread_id + index) % 2 == 0) {
          adapter.PublishMatchEvent(
              MakeTrade(20 + thread_id, 30 + thread_id));
        } else {
          adapter.PublishMatchEvent(
              MakeAck(static_cast<trading::AccountId>(thread_id + 1)));
        }
      }
    });
  }
  for (std::jthread& publisher : publishers) {
    publisher.join();
  }

  constexpr std::uint64_t kPublished =
      kThreadCount * kEventsPerThread;
  constexpr std::uint64_t kTrades = kPublished / 2;
  constexpr std::uint64_t kDeliveries =
      kTrades * 2 + (kPublished - kTrades);
  const riskgate::MatchCoreAdapterSession session = adapter.Session();
  EXPECT_EQ(session.published_events, kPublished);
  EXPECT_EQ(session.routed_deliveries, kDeliveries);
  EXPECT_EQ(session.failed_deliveries, 0U);
  EXPECT_EQ(router.Snapshot().size(), kDeliveries);
}

TEST(MatchCoreEventAdapterTest, RoutesTradeThroughGatewayToBothAccounts) {
  using MatchCoreInput =
      matchcore::MpscQueue<trading::OrderCommand, 16>;
  using Gateway = riskgate::RiskGateway<4, MatchCoreInput>;

  MemoryConfigClient client;
  riskgate::ConfigKvStore config(client, MakeConfig());
  MatchCoreInput matchcore_input;
  Gateway gateway(config, matchcore_input);
  ASSERT_TRUE(gateway.RegisterAccount(1, 1'000'000));
  ASSERT_TRUE(gateway.RegisterAccount(2, 0));
  ASSERT_TRUE(gateway.SetAvailablePosition(2, 7, 10));

  riskgate::AccountContext* buyer = gateway.FindAccount(1);
  riskgate::AccountContext* seller = gateway.FindAccount(2);
  ASSERT_NE(buyer, nullptr);
  ASSERT_NE(seller, nullptr);
  std::int64_t frozen_amount = 0;
  ASSERT_EQ(buyer->balance.FreezeBuy(
                1, 7, trading::ToFixedPrice(10.0), 10, {},
                &frozen_amount),
            riskgate::BalanceFreezeStatus::kOk);
  ASSERT_EQ(seller->balance.FreezeSell(2, 7, 10),
            riskgate::BalanceFreezeStatus::kOk);

  ASSERT_TRUE(gateway.Start());
  riskgate::MatchCoreEventAdapter adapter(gateway);
  adapter.PublishMatchEvent(MakeTrade(2, 1));
  gateway.Stop();

  EXPECT_EQ(buyer->balance.AvailableCash(), 0);
  EXPECT_EQ(buyer->balance.FrozenCash(), 0);
  EXPECT_EQ(buyer->balance.AvailablePosition(7), 10);
  EXPECT_EQ(seller->balance.AvailableCash(), 1'000'000);
  EXPECT_EQ(seller->balance.FrozenPosition(7), 0);
  EXPECT_EQ(adapter.Session().routed_deliveries, 2U);
}

TEST(MatchCoreEventAdapterTest, SettlesBothRolesForSameAccount) {
  using MatchCoreInput =
      matchcore::MpscQueue<trading::OrderCommand, 16>;
  using Gateway = riskgate::RiskGateway<4, MatchCoreInput>;

  MemoryConfigClient client;
  riskgate::ConfigKvStore config(client, MakeConfig());
  MatchCoreInput matchcore_input;
  Gateway gateway(config, matchcore_input);
  ASSERT_TRUE(gateway.RegisterAccount(9, 1'000'000));
  ASSERT_TRUE(gateway.SetAvailablePosition(9, 7, 10));

  riskgate::AccountContext* account = gateway.FindAccount(9);
  ASSERT_NE(account, nullptr);
  std::int64_t frozen_amount = 0;
  ASSERT_EQ(account->balance.FreezeBuy(
                1, 7, trading::ToFixedPrice(10.0), 10, {},
                &frozen_amount),
            riskgate::BalanceFreezeStatus::kOk);
  ASSERT_EQ(account->balance.FreezeSell(2, 7, 10),
            riskgate::BalanceFreezeStatus::kOk);
  ASSERT_TRUE(account->self_trade_prevention.AddOrder({
      .req_id = 1,
      .cmd_type = trading::CmdType::kNewOrder,
      .side = trading::Side::kBuy,
      .order_type = trading::OrderType::kLimit,
      .symbol_id = 7,
      .order_id = 1,
      .account_id = 9,
      .price = trading::ToFixedPrice(10.0),
      .qty = 10,
      .timestamp_ns = 1,
  }));
  ASSERT_TRUE(account->self_trade_prevention.AddOrder({
      .req_id = 2,
      .cmd_type = trading::CmdType::kNewOrder,
      .side = trading::Side::kSell,
      .order_type = trading::OrderType::kLimit,
      .symbol_id = 7,
      .order_id = 2,
      .account_id = 9,
      .price = trading::ToFixedPrice(10.0),
      .qty = 10,
      .timestamp_ns = 2,
  }));

  ASSERT_TRUE(gateway.Start());
  riskgate::MatchCoreEventAdapter adapter(gateway);
  adapter.PublishMatchEvent(MakeTrade(9, 9));
  gateway.Stop();

  EXPECT_EQ(account->balance.AvailableCash(), 1'000'000);
  EXPECT_EQ(account->balance.FrozenCash(), 0);
  EXPECT_EQ(account->balance.AvailablePosition(7), 10);
  EXPECT_EQ(account->balance.FrozenPosition(7), 0);
  EXPECT_EQ(account->self_trade_prevention.ActiveOrderCount(), 0U);
  EXPECT_EQ(adapter.Session().routed_deliveries, 2U);
}

TEST(MatchCoreEventAdapterTest, RoutesCanceledEventAndReleasesFreeze) {
  using MatchCoreInput =
      matchcore::MpscQueue<trading::OrderCommand, 16>;
  using Gateway = riskgate::RiskGateway<4, MatchCoreInput>;

  MemoryConfigClient client;
  riskgate::ConfigKvStore config(client, MakeConfig());
  MatchCoreInput matchcore_input;
  Gateway gateway(config, matchcore_input);
  ASSERT_TRUE(gateway.RegisterAccount(1, 1'000'000));

  riskgate::AccountContext* account = gateway.FindAccount(1);
  ASSERT_NE(account, nullptr);
  std::int64_t frozen_amount = 0;
  ASSERT_EQ(account->balance.FreezeBuy(
                1, 7, trading::ToFixedPrice(10.0), 10, {},
                &frozen_amount),
            riskgate::BalanceFreezeStatus::kOk);
  ASSERT_TRUE(account->self_trade_prevention.AddOrder({
      .req_id = 1,
      .cmd_type = trading::CmdType::kNewOrder,
      .side = trading::Side::kBuy,
      .order_type = trading::OrderType::kLimit,
      .symbol_id = 7,
      .order_id = 1,
      .account_id = 1,
      .price = trading::ToFixedPrice(10.0),
      .qty = 10,
      .timestamp_ns = 1,
  }));

  ASSERT_TRUE(gateway.Start());
  riskgate::MatchCoreEventAdapter adapter(gateway);
  adapter.PublishMatchEvent(trading::MatchEvent{
      trading::OrderCanceledEvent{
          .req_id = 2,
          .order_id = 1,
          .account_id = 1,
          .symbol_id = 7,
          .side = trading::Side::kBuy,
          .canceled_qty = 10,
          .timestamp_ns = 104,
      }});
  gateway.Stop();

  EXPECT_EQ(account->balance.AvailableCash(), 1'000'000);
  EXPECT_EQ(account->balance.FrozenCash(), 0);
  EXPECT_EQ(account->balance.ActiveOrderCount(), 0U);
  EXPECT_EQ(account->self_trade_prevention.ActiveOrderCount(), 0U);
  EXPECT_EQ(adapter.Session().routed_deliveries, 1U);
}

}  // namespace
