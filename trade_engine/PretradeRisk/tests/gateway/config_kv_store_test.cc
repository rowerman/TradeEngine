#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <string_view>

#include "riskgate/common/risk_config.h"
#include "riskgate/gateway/config_kv_store.h"

namespace {

using RiskConfig = riskgate::RiskConfig;
using SymbolLimitConfig = riskgate::SymbolLimitConfig;

RiskConfig MakeConfig(std::uint64_t version = 7) {
  RiskConfig config;
  config.version = version;
  config.max_order_qty = 50'000;
  config.max_order_notional = 2'000'000;
  config.max_orders_per_sec = 1200;
  config.max_cancels_per_sec = 900;
  config.max_cancel_ratio_bps = 8000;
  config.min_cancel_ratio_samples = 10;
  config.price_cage_ratio_bps = 350;
  config.symbol_limits.emplace(
      2, SymbolLimitConfig{
             .prev_close_price = 100'000,
             .upper_limit_price = 110'000,
             .lower_limit_price = 90'000,
             .tick_size = 100,
         });
  config.symbol_limits.emplace(
      1, SymbolLimitConfig{
             .prev_close_price = 200'000,
             .upper_limit_price = 220'000,
             .lower_limit_price = 180'000,
             .tick_size = 100,
         });
  return config;
}

class FakeRiskConfigKvClient final : public riskgate::RiskConfigKvClient {
 public:
  riskgate::ConfigKvGetStatus Get(std::string_view key,
                                  std::string* value) override {
    last_get_key = std::string(key);
    if (get_status != riskgate::ConfigKvGetStatus::kOk) {
      return get_status;
    }
    *value = stored_value;
    return riskgate::ConfigKvGetStatus::kOk;
  }

  bool Put(std::string_view key, std::string_view value) override {
    ++put_count;
    last_put_key = std::string(key);
    if (!put_succeeds) {
      return false;
    }
    stored_value = std::string(value);
    return true;
  }

  riskgate::ConfigKvGetStatus get_status{
      riskgate::ConfigKvGetStatus::kNotFound};
  bool put_succeeds{true};
  int put_count{0};
  std::string last_get_key;
  std::string last_put_key;
  std::string stored_value;
};

void RewriteChecksum(std::string* payload) {
  const std::size_t checksum_offset = payload->size() - 4;
  const std::uint32_t checksum = riskgate::detail::Crc32(
      std::string_view(payload->data(), checksum_offset));
  for (std::uint32_t index = 0; index < 4; ++index) {
    (*payload)[checksum_offset + index] =
        static_cast<char>((checksum >> (index * 8U)) & 0xFFU);
  }
}

TEST(ConfigKvStoreTest, UpdatePersistsThenPublishesWithNextVersion) {
  FakeRiskConfigKvClient client;
  const RiskConfig initial = MakeConfig(7);
  riskgate::ConfigKvStore store(client, initial);

  RiskConfig proposed = MakeConfig(99);
  proposed.max_orders_per_sec = 1500;
  ASSERT_TRUE(store.Update(proposed));

  EXPECT_EQ(client.put_count, 1);
  EXPECT_EQ(client.last_put_key, riskgate::kRiskConfigKvKey);
  const auto guard = store.AcquireRead();
  EXPECT_EQ(guard->version, 8U);
  EXPECT_EQ(guard->max_orders_per_sec, 1500U);

  client.get_status = riskgate::ConfigKvGetStatus::kOk;
  riskgate::ConfigKvStore reloaded(client);
  EXPECT_EQ(reloaded.Load(), riskgate::ConfigLoadStatus::kOk);
  EXPECT_EQ(client.last_get_key, riskgate::kRiskConfigKvKey);
  EXPECT_EQ(*reloaded.AcquireRead(), *guard);
}

TEST(ConfigKvStoreTest, PutFailureKeepsPublishedConfig) {
  FakeRiskConfigKvClient client;
  client.put_succeeds = false;
  const RiskConfig initial = MakeConfig(3);
  riskgate::ConfigKvStore store(client, initial);

  RiskConfig proposed = MakeConfig(4);
  proposed.max_order_qty = 1;
  EXPECT_FALSE(store.Update(proposed));
  EXPECT_EQ(client.put_count, 1);
  EXPECT_EQ(*store.AcquireRead(), initial);
}

TEST(ConfigKvStoreTest, LoadFailureStatusesKeepCurrentConfig) {
  FakeRiskConfigKvClient client;
  const RiskConfig initial = MakeConfig(5);
  riskgate::ConfigKvStore store(client, initial);

  EXPECT_EQ(store.Load(), riskgate::ConfigLoadStatus::kNotFound);
  EXPECT_EQ(*store.AcquireRead(), initial);

  client.get_status = riskgate::ConfigKvGetStatus::kError;
  EXPECT_EQ(store.Load(), riskgate::ConfigLoadStatus::kError);
  EXPECT_EQ(*store.AcquireRead(), initial);
}

TEST(ConfigKvStoreTest, CorruptPayloadIsRejectedWithoutPublishing) {
  FakeRiskConfigKvClient client;
  const RiskConfig initial = MakeConfig(5);
  riskgate::ConfigKvStore store(client, initial);

  const auto payload = riskgate::ConfigKvStore::Serialize(MakeConfig(8));
  ASSERT_TRUE(payload.has_value());
  client.get_status = riskgate::ConfigKvGetStatus::kOk;
  client.stored_value = *payload;
  client.stored_value.back() = static_cast<char>(
      static_cast<unsigned char>(client.stored_value.back()) ^ 0x01U);

  EXPECT_EQ(store.Load(), riskgate::ConfigLoadStatus::kInvalidData);
  EXPECT_EQ(*store.AcquireRead(), initial);
}

TEST(ConfigKvStoreTest, InvalidConfigIsRejectedBeforeKvWrite) {
  FakeRiskConfigKvClient client;
  riskgate::ConfigKvStore store(client, MakeConfig());

  RiskConfig invalid = MakeConfig();
  invalid.symbol_limits.at(2).upper_limit_price = 99'999;

  EXPECT_FALSE(store.Update(invalid));
  EXPECT_EQ(client.put_count, 0);
}

TEST(ConfigKvStoreTest, InvalidPriceCageRatioIsRejected) {
  FakeRiskConfigKvClient client;
  riskgate::ConfigKvStore store(client, MakeConfig());

  RiskConfig invalid = MakeConfig();
  invalid.price_cage_ratio_bps = 10'001;

  EXPECT_FALSE(invalid.IsValid());
  EXPECT_FALSE(store.Update(invalid));
  EXPECT_EQ(client.put_count, 0);
}

TEST(ConfigKvStoreTest, SerializationIsDeterministicAndRoundTrips) {
  RiskConfig first;
  first.version = 11;
  first.symbol_limits.emplace(
      9, SymbolLimitConfig{
             .prev_close_price = 10'000,
             .upper_limit_price = 11'000,
             .lower_limit_price = 9'000,
             .tick_size = 100,
         });
  first.symbol_limits.emplace(
      4, SymbolLimitConfig{
             .prev_close_price = 20'000,
             .upper_limit_price = 22'000,
             .lower_limit_price = 18'000,
             .tick_size = 100,
         });
  RiskConfig second;
  second.version = 11;
  second.symbol_limits.emplace(
      4, SymbolLimitConfig{
             .prev_close_price = 20'000,
             .upper_limit_price = 22'000,
             .lower_limit_price = 18'000,
             .tick_size = 100,
         });
  second.symbol_limits.emplace(
      9, SymbolLimitConfig{
             .prev_close_price = 10'000,
             .upper_limit_price = 11'000,
             .lower_limit_price = 9'000,
             .tick_size = 100,
         });

  const auto first_payload = riskgate::ConfigKvStore::Serialize(first);
  const auto second_payload = riskgate::ConfigKvStore::Serialize(second);
  ASSERT_TRUE(first_payload.has_value());
  ASSERT_TRUE(second_payload.has_value());
  EXPECT_EQ(*first_payload, *second_payload);

  RiskConfig decoded;
  EXPECT_TRUE(
      riskgate::ConfigKvStore::Deserialize(*first_payload, &decoded));
  EXPECT_EQ(decoded, first);
}

TEST(ConfigKvStoreTest, DeserializeRejectsMalformedEnvelope) {
  const auto payload = riskgate::ConfigKvStore::Serialize(MakeConfig(12));
  ASSERT_TRUE(payload.has_value());

  RiskConfig decoded;
  EXPECT_FALSE(riskgate::ConfigKvStore::Deserialize(
      std::string_view(payload->data(), payload->size() - 1), &decoded));

  std::string wrong_magic = *payload;
  wrong_magic[0] ^= 0x01;
  RewriteChecksum(&wrong_magic);
  EXPECT_FALSE(
      riskgate::ConfigKvStore::Deserialize(wrong_magic, &decoded));

  std::string wrong_version = *payload;
  wrong_version[4] ^= 0x01;
  RewriteChecksum(&wrong_version);
  EXPECT_FALSE(
      riskgate::ConfigKvStore::Deserialize(wrong_version, &decoded));
}

TEST(ConfigKvStoreTest, EmptySymbolLimitsRoundTrip) {
  const RiskConfig config;
  const auto payload = riskgate::ConfigKvStore::Serialize(config);
  ASSERT_TRUE(payload.has_value());
  EXPECT_EQ(payload->size(), 60U);

  RiskConfig decoded = MakeConfig();
  EXPECT_TRUE(riskgate::ConfigKvStore::Deserialize(*payload, &decoded));
  EXPECT_EQ(decoded, config);
}

}  // namespace
