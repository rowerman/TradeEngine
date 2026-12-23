#include <coroutine>
#include <type_traits>

#include <gtest/gtest.h>

#include "raftproxy/txn/mvcc_codec.h"
#include "trading_common/events.h"

namespace {

TEST(SmokeTest, TradingCommonContractsAreAvailable) {
  const trading::OrderCommand command{
      .req_id = 1,
      .side = trading::Side::kBuy,
      .symbol_id = 7,
      .account_id = 11,
      .price = 10'000,
      .qty = 100,
  };

  EXPECT_EQ(command.symbol_id, 7U);
  EXPECT_EQ(command.account_id, 11U);
  EXPECT_EQ(command.price, 10'000);
  EXPECT_EQ(command.qty, 100);
}

TEST(SmokeTest, RaftProxyClientCodeIsLinked) {
  const raftproxy::StatusOr<std::string> encoded =
      raftproxy::EncodeDataKey("oms/ord/42", 9);
  ASSERT_TRUE(encoded.ok());

  const raftproxy::StatusOr<raftproxy::MvccKey> decoded =
      raftproxy::DecodeMvccKey(encoded.value());
  ASSERT_TRUE(decoded.ok());
  EXPECT_EQ(decoded.value().type, raftproxy::MvccRecordType::kData);
  EXPECT_EQ(decoded.value().user_key, "oms/ord/42");
  EXPECT_EQ(decoded.value().timestamp, 9U);
}

TEST(SmokeTest, Cxx20CoroutineRuntimeIsAvailable) {
  std::coroutine_handle<> handle;
  EXPECT_FALSE(handle);
  static_assert(std::is_class_v<std::coroutine_handle<>>);
}

}  // namespace
