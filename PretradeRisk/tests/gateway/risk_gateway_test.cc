#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "matchcore/common/mpsc_queue.h"
#include "riskgate/gateway/risk_gateway.h"
#include "trading_common/events.h"

namespace {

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

riskgate::RiskConfig MakeConfig(
    std::uint32_t max_orders_per_sec = 100) {
  riskgate::RiskConfig config;
  config.max_orders_per_sec = max_orders_per_sec;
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

trading::RiskOrderRequest MakeRequest(
    trading::OrderId order_id, trading::AccountId account_id,
    trading::Side side = trading::Side::kBuy,
    trading::Qty qty = 10) {
  return {
      .command =
          trading::OrderCommand{
              .req_id = order_id,
              .cmd_type = trading::CmdType::kNewOrder,
              .side = side,
              .order_type = trading::OrderType::kLimit,
              .symbol_id = 7,
              .order_id = order_id,
              .account_id = account_id,
              .price = trading::ToFixedPrice(10.0),
              .qty = qty,
              .timestamp_ns = order_id,
          },
      .fee_terms = {},
  };
}

template <typename Gateway>
std::vector<trading::RiskDecision> WaitForDecisions(
    Gateway& gateway, std::size_t expected_count) {
  std::vector<trading::RiskDecision> result;
  result.reserve(expected_count);
  std::vector<trading::RiskDecision> batch;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (result.size() < expected_count) {
    const std::size_t received =
        gateway.PopDecisions(batch, expected_count - result.size());
    result.insert(result.end(), batch.begin(), batch.end());
    if (received == 0 &&
        std::chrono::steady_clock::now() >= deadline) {
      ADD_FAILURE() << "等待风控决策超时";
      break;
    }
    if (received == 0) {
      std::this_thread::yield();
    }
  }
  return result;
}

using MatchCoreInput =
    matchcore::MpscQueue<trading::OrderCommand, 64>;
using Gateway = riskgate::RiskGateway<4, MatchCoreInput>;

TEST(RiskGatewayTest, RoutesAccountsAndPublishesDecision) {
  MemoryConfigClient client;
  riskgate::ConfigKvStore config(client, MakeConfig());
  MatchCoreInput matchcore_input;
  auto gateway =
      std::make_unique<Gateway>(config, matchcore_input);

  EXPECT_EQ(Gateway::ShardIndexForAccount(1), 1U);
  EXPECT_EQ(Gateway::ShardIndexForAccount(5), 1U);
  EXPECT_FALSE(gateway->Submit(MakeRequest(1, 9)));
  ASSERT_TRUE(gateway->RegisterAccount(9, 10'000'000));
  ASSERT_TRUE(gateway->Start());
  ASSERT_TRUE(gateway->Submit(MakeRequest(1, 9)));

  const std::vector<trading::RiskDecision> decisions =
      WaitForDecisions(*gateway, 1);
  ASSERT_EQ(decisions.size(), 1U);
  EXPECT_TRUE(decisions.front().approved);
  EXPECT_EQ(decisions.front().req_id, 1U);
  EXPECT_EQ(decisions.front().account_id, 9U);

  EXPECT_TRUE(gateway->PublishToMatchCore(
      MakeRequest(1, 9).command));
  std::vector<trading::OrderCommand> commands;
  ASSERT_EQ(matchcore_input.PopBatch(commands, 1), 1U);
  EXPECT_EQ(commands.front().order_id, 1U);
  EXPECT_EQ(commands.front().account_id, 9U);

  gateway->Stop();
  const riskgate::AccountContext* account =
      gateway->FindAccount(9);
  ASSERT_NE(account, nullptr);
  EXPECT_EQ(account->balance.FrozenCash(), 1'000'000);
}

TEST(RiskGatewayTest, RejectsUnknownAccountAndCannotWriteAfterStop) {
  MemoryConfigClient client;
  riskgate::ConfigKvStore config(client, MakeConfig());
  MatchCoreInput matchcore_input;
  auto gateway =
      std::make_unique<Gateway>(config, matchcore_input);
  ASSERT_TRUE(gateway->Start());
  ASSERT_TRUE(gateway->Submit(MakeRequest(2, 99)));

  const std::vector<trading::RiskDecision> decisions =
      WaitForDecisions(*gateway, 1);
  ASSERT_EQ(decisions.size(), 1U);
  EXPECT_FALSE(decisions.front().approved);
  EXPECT_EQ(decisions.front().reject_reason,
            trading::RejectReason::kSystemUnavailable);

  gateway->Stop();
  EXPECT_FALSE(gateway->Submit(MakeRequest(3, 99)));
  EXPECT_FALSE(gateway->PublishToMatchCore(
      MakeRequest(3, 99).command));
}

TEST(RiskGatewayTest, PreservesPerAccountRequestOrder) {
  constexpr trading::OrderId kOrderCount = 64;
  MemoryConfigClient client;
  riskgate::ConfigKvStore config(client, MakeConfig());
  MatchCoreInput matchcore_input;
  auto gateway =
      std::make_unique<Gateway>(config, matchcore_input);
  ASSERT_TRUE(gateway->RegisterAccount(9, 100'000'000));
  ASSERT_TRUE(gateway->Start());

  for (trading::OrderId order_id = 1; order_id <= kOrderCount;
       ++order_id) {
    ASSERT_TRUE(gateway->Submit(MakeRequest(order_id, 9,
                                            trading::Side::kBuy, 1)));
  }
  const std::vector<trading::RiskDecision> decisions =
      WaitForDecisions(*gateway, kOrderCount);
  ASSERT_EQ(decisions.size(), kOrderCount);
  for (trading::OrderId index = 0; index < kOrderCount; ++index) {
    EXPECT_EQ(decisions[index].req_id, index + 1);
    EXPECT_TRUE(decisions[index].approved);
  }
  gateway->Stop();
}

TEST(RiskGatewayTest, HandlesCancelBranchWithoutSecondFreeze) {
  MemoryConfigClient client;
  riskgate::ConfigKvStore config(client, MakeConfig());
  MatchCoreInput matchcore_input;
  auto gateway =
      std::make_unique<Gateway>(config, matchcore_input);
  ASSERT_TRUE(gateway->RegisterAccount(9, 10'000'000));
  ASSERT_TRUE(gateway->Start());

  ASSERT_TRUE(gateway->Submit(MakeRequest(1, 9)));
  trading::RiskOrderRequest cancel = MakeRequest(2, 9);
  cancel.command.cmd_type = trading::CmdType::kCancelOrder;
  cancel.command.order_id = 1;
  ASSERT_TRUE(gateway->Submit(cancel));

  const std::vector<trading::RiskDecision> decisions =
      WaitForDecisions(*gateway, 2);
  ASSERT_EQ(decisions.size(), 2U);
  EXPECT_TRUE(decisions[0].approved);
  EXPECT_TRUE(decisions[1].approved);
  EXPECT_EQ(decisions[1].cmd_type,
            trading::CmdType::kCancelOrder);

  gateway->Stop();
  const riskgate::AccountContext* account =
      gateway->FindAccount(9);
  ASSERT_NE(account, nullptr);
  EXPECT_EQ(account->balance.FrozenCash(), 1'000'000);
  EXPECT_EQ(account->rate_limit.CancelCount(), 1U);
}

TEST(RiskGatewayTest, HandlesOneHundredThousandConcurrentOrders) {
  constexpr std::size_t kProducerCount = 4;
  constexpr std::size_t kOrdersPerProducer = 25'000;
  constexpr std::size_t kOrderCount =
      kProducerCount * kOrdersPerProducer;
  using LargeMatchCoreInput =
      matchcore::MpscQueue<trading::OrderCommand, 8192>;
  using LargeGateway =
      riskgate::RiskGateway<4, LargeMatchCoreInput>;

  MemoryConfigClient client;
  riskgate::ConfigKvStore config(
      client, MakeConfig(kOrderCount + 1));
  LargeMatchCoreInput matchcore_input;
  auto gateway =
      std::make_unique<LargeGateway>(config, matchcore_input);
  for (trading::AccountId account_id = 1; account_id <= 4;
       ++account_id) {
    ASSERT_TRUE(gateway->RegisterAccount(account_id, 1'000'000'000'000));
  }
  for (trading::AccountId account_id = 5; account_id <= 6;
       ++account_id) {
    ASSERT_TRUE(gateway->RegisterAccount(account_id, 0));
    ASSERT_TRUE(gateway->SetAvailablePosition(
        account_id, 7, kOrdersPerProducer));
  }
  ASSERT_TRUE(gateway->Start());

  std::vector<trading::OrderCommand> submitted(kOrderCount + 1);
  std::atomic<trading::OrderId> next_order_id{1};
  std::atomic<bool> producer_failed{false};
  std::vector<std::jthread> producers;
  producers.reserve(kProducerCount);
  for (std::size_t producer_id = 0; producer_id < kProducerCount;
       ++producer_id) {
    producers.emplace_back(
        [&, producer_id](std::stop_token stop_token) {
          const bool buy = producer_id < 2;
          const trading::AccountId account_id =
              buy ? static_cast<trading::AccountId>(producer_id + 1)
                  : static_cast<trading::AccountId>(producer_id + 3);
          for (std::size_t index = 0;
               index < kOrdersPerProducer &&
               !stop_token.stop_requested();
               ++index) {
            const trading::OrderId order_id =
                next_order_id.fetch_add(1, std::memory_order_relaxed);
            const trading::RiskOrderRequest request = MakeRequest(
                order_id, account_id,
                buy ? trading::Side::kBuy : trading::Side::kSell, 1);
            submitted[order_id] = request.command;
            if (!gateway->Submit(request)) {
              producer_failed.store(true, std::memory_order_relaxed);
              return;
            }
          }
        });
  }

  std::vector<bool> received_ids(kOrderCount + 1, false);
  std::size_t received_count = 0;
  std::size_t matchcore_count = 0;
  std::size_t approved_count = 0;
  bool downstream_valid = true;
  std::optional<trading::RejectReason> first_rejection;
  std::vector<trading::RiskDecision> decisions;
  std::vector<trading::OrderCommand> commands;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (received_count < kOrderCount) {
    const std::size_t count =
        gateway->PopDecisions(decisions, 256);
    for (const trading::RiskDecision& decision : decisions) {
      if (decision.req_id <= kOrderCount) {
        EXPECT_FALSE(received_ids[decision.req_id]);
        received_ids[decision.req_id] = true;
      }
      if (decision.approved) {
        ++approved_count;
        ASSERT_TRUE(gateway->PublishToMatchCore(
            submitted[decision.req_id]));
      } else if (!first_rejection.has_value()) {
        first_rejection = decision.reject_reason;
      }
    }
    received_count += count;

    std::size_t popped = 0;
    do {
      popped = matchcore_input.PopBatch(commands, 256);
      matchcore_count += popped;
      for (const trading::OrderCommand& command : commands) {
        const trading::OrderCommand& expected =
            submitted[command.req_id];
        downstream_valid =
            downstream_valid &&
            command.req_id == expected.req_id &&
            command.cmd_type == expected.cmd_type &&
            command.side == expected.side &&
            command.order_type == expected.order_type &&
            command.symbol_id == expected.symbol_id &&
            command.order_id == expected.order_id &&
            command.account_id == expected.account_id &&
            command.price == expected.price &&
            command.qty == expected.qty &&
            command.timestamp_ns == expected.timestamp_ns;
      }
    } while (popped != 0);

    if (count == 0 &&
        std::chrono::steady_clock::now() >= deadline) {
      ADD_FAILURE() << "10 万笔并发请求处理超时";
      break;
    }
    if (count == 0) {
      std::this_thread::yield();
    }
  }

  for (std::jthread& producer : producers) {
    producer.join();
  }
  gateway->Stop();

  EXPECT_FALSE(producer_failed.load(std::memory_order_relaxed));
  EXPECT_EQ(received_count, kOrderCount);
  ASSERT_FALSE(first_rejection.has_value())
      << "首个拒绝原因: " << static_cast<int>(*first_rejection);
  EXPECT_EQ(approved_count, kOrderCount);
  EXPECT_EQ(matchcore_count, kOrderCount);
  EXPECT_TRUE(downstream_valid);
  for (std::size_t req_id = 1; req_id <= kOrderCount; ++req_id) {
    EXPECT_TRUE(received_ids[req_id]);
  }

  for (trading::AccountId account_id = 1; account_id <= 2;
       ++account_id) {
    const riskgate::AccountContext* account =
        gateway->FindAccount(account_id);
    ASSERT_NE(account, nullptr);
    EXPECT_EQ(account->balance.AvailableCash() +
                  account->balance.FrozenCash(),
              1'000'000'000'000);
  }
  for (trading::AccountId account_id = 5; account_id <= 6;
       ++account_id) {
    const riskgate::AccountContext* account =
        gateway->FindAccount(account_id);
    ASSERT_NE(account, nullptr);
    EXPECT_EQ(account->balance.AvailablePosition(7) +
                  account->balance.FrozenPosition(7),
              static_cast<trading::Qty>(kOrdersPerProducer));
  }
}

}  // namespace
