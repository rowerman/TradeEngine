#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "riskgate/account/risk_shard.h"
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

riskgate::RiskConfig MakeConfig() {
  riskgate::RiskConfig config;
  config.max_orders_per_sec = 100;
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
              .req_id = order_id + 1000,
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

TEST(RiskShardTest, ProcessesApprovedRequestAndPublishesDecision) {
  MemoryConfigClient client;
  riskgate::ConfigKvStore config(client, MakeConfig());
  auto input = std::make_unique<
      riskgate::RiskShard<matchcore::MpscQueue<
          trading::RiskDecision, 16>>::InputQueue>();
  matchcore::MpscQueue<trading::RiskDecision, 16> decisions;
  riskgate::RiskShard shard(config, *input, decisions);

  ASSERT_TRUE(shard.RegisterAccount(9, 10'000'000));
  ASSERT_TRUE(input->Push(MakeRequest(1, 9)));
  EXPECT_EQ(shard.ProcessAvailable(1), 1U);

  std::vector<trading::RiskDecision> output;
  ASSERT_EQ(decisions.PopBatch(output, 1), 1U);
  ASSERT_EQ(output.size(), 1U);
  EXPECT_TRUE(output.front().approved);
  EXPECT_EQ(output.front().req_id, 1001U);
  EXPECT_EQ(output.front().frozen_amount, 1'000'000);

  const riskgate::AccountContext* account = shard.FindAccount(9);
  ASSERT_NE(account, nullptr);
  EXPECT_EQ(account->balance.AvailableCash(), 9'000'000);
  EXPECT_EQ(account->balance.FrozenCash(), 1'000'000);
}

TEST(RiskShardTest, RejectsUnknownAccountAndInvalidEnvelope) {
  MemoryConfigClient client;
  riskgate::ConfigKvStore config(client, MakeConfig());
  auto input = std::make_unique<
      riskgate::RiskShard<matchcore::MpscQueue<
          trading::RiskDecision, 16>>::InputQueue>();
  matchcore::MpscQueue<trading::RiskDecision, 16> decisions;
  riskgate::RiskShard shard(config, *input, decisions);

  ASSERT_TRUE(input->Push(MakeRequest(1, 99)));
  trading::RiskOrderRequest invalid = MakeRequest(2, 99);
  invalid.command.req_id = 0;
  ASSERT_TRUE(input->Push(invalid));
  EXPECT_EQ(shard.ProcessAvailable(2), 2U);

  std::vector<trading::RiskDecision> output;
  ASSERT_EQ(decisions.PopBatch(output, 2), 2U);
  EXPECT_FALSE(output[0].approved);
  EXPECT_EQ(output[0].reject_reason,
            trading::RejectReason::kSystemUnavailable);
  EXPECT_FALSE(output[1].approved);
  EXPECT_EQ(output[1].reject_reason,
            trading::RejectReason::kInvalidOrder);
}

TEST(RiskShardTest, RejectedBalanceDoesNotFreezeOrChangeIdentity) {
  MemoryConfigClient client;
  riskgate::ConfigKvStore config(client, MakeConfig());
  auto input = std::make_unique<
      riskgate::RiskShard<matchcore::MpscQueue<
          trading::RiskDecision, 16>>::InputQueue>();
  matchcore::MpscQueue<trading::RiskDecision, 16> decisions;
  riskgate::RiskShard shard(config, *input, decisions);

  ASSERT_TRUE(shard.RegisterAccount(9, 50'000));
  ASSERT_TRUE(input->Push(MakeRequest(3, 9)));
  EXPECT_EQ(shard.ProcessAvailable(1), 1U);

  std::vector<trading::RiskDecision> output;
  ASSERT_EQ(decisions.PopBatch(output, 1), 1U);
  EXPECT_FALSE(output.front().approved);
  EXPECT_EQ(output.front().reject_reason,
            trading::RejectReason::kInsufficientFunds);
  EXPECT_EQ(output.front().req_id, 1003U);
  EXPECT_EQ(output.front().order_id, 3U);

  const riskgate::AccountContext* account = shard.FindAccount(9);
  ASSERT_NE(account, nullptr);
  EXPECT_EQ(account->balance.AvailableCash(), 50'000);
  EXPECT_EQ(account->balance.FrozenCash(), 0);
  EXPECT_EQ(account->balance.ActiveOrderCount(), 0U);
}

TEST(RiskShardTest, RejectsOutsidePriceCageWithoutChangingAccount) {
  MemoryConfigClient client;
  riskgate::ConfigKvStore config(client, MakeConfig());
  auto input = std::make_unique<
      riskgate::RiskShard<matchcore::MpscQueue<
          trading::RiskDecision, 16>>::InputQueue>();
  matchcore::MpscQueue<trading::RiskDecision, 16> decisions;
  riskgate::RiskShard shard(config, *input, decisions);

  ASSERT_TRUE(shard.RegisterAccount(9, 10'000'000));
  trading::RiskOrderRequest request = MakeRequest(5, 9);
  request.command.price = trading::ToFixedPrice(10.3);
  ASSERT_TRUE(input->Push(request));
  EXPECT_EQ(shard.ProcessAvailable(1), 1U);

  std::vector<trading::RiskDecision> output;
  ASSERT_EQ(decisions.PopBatch(output, 1), 1U);
  EXPECT_FALSE(output.front().approved);
  EXPECT_EQ(output.front().reject_reason,
            trading::RejectReason::kPriceOutsideLimit);
  const riskgate::AccountContext* account = shard.FindAccount(9);
  ASSERT_NE(account, nullptr);
  EXPECT_EQ(account->balance.AvailableCash(), 10'000'000);
  EXPECT_EQ(account->balance.FrozenCash(), 0);
  EXPECT_EQ(account->balance.ActiveOrderCount(), 0U);
}

TEST(RiskShardTest, RunDrainsQueuedRequestsAfterStop) {
  MemoryConfigClient client;
  riskgate::ConfigKvStore config(client, MakeConfig());
  auto input = std::make_unique<
      riskgate::RiskShard<matchcore::MpscQueue<
          trading::RiskDecision, 16>>::InputQueue>();
  matchcore::MpscQueue<trading::RiskDecision, 16> decisions;
  riskgate::RiskShard shard(config, *input, decisions);
  ASSERT_TRUE(shard.RegisterAccount(9, 10'000'000));

  std::jthread worker(
      [&shard](std::stop_token stop_token) { shard.Run(stop_token); });
  ASSERT_TRUE(input->Push(MakeRequest(4, 9)));
  worker.request_stop();
  worker.join();

  std::vector<trading::RiskDecision> output;
  ASSERT_EQ(decisions.PopBatch(output, 1), 1U);
  EXPECT_TRUE(output.front().approved);
}

TEST(RiskShardTest, AppliesPinnedBackpressureWhenDecisionQueueIsFull) {
  MemoryConfigClient client;
  riskgate::ConfigKvStore config(client, MakeConfig());
  using DecisionQueue = matchcore::MpscQueue<trading::RiskDecision, 2>;
  auto input = std::make_unique<
      riskgate::RiskShard<DecisionQueue>::InputQueue>();
  DecisionQueue decisions;
  riskgate::RiskShard shard(
      config, *input, decisions,
      trading::SpinWaitPolicy::kPinnedBusyWait);
  ASSERT_TRUE(shard.RegisterAccount(9, 10'000'000));
  for (trading::OrderId order_id = 1; order_id <= 3; ++order_id) {
    ASSERT_TRUE(input->Push(MakeRequest(order_id, 9)));
  }

  std::atomic<bool> finished{false};
  std::jthread processor([&] {
    EXPECT_EQ(shard.ProcessAvailable(3), 3U);
    finished.store(true, std::memory_order_release);
  });

  std::vector<trading::RiskDecision> batch;
  std::size_t decision_count = 0;
  while (!finished.load(std::memory_order_acquire)) {
    decision_count += decisions.PopBatch(batch, 2);
  }
  decision_count += decisions.PopBatch(batch, 2);
  processor.join();

  EXPECT_EQ(decision_count, 3U);
}

}  // namespace
