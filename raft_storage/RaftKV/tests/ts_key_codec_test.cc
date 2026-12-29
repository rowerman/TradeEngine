#include "raftkv/storage/ts_key_codec.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <random>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace raftkv {
namespace {

// 将两个 Key 转为可比较的三元组，供字典序对照使用。
std::tuple<uint32_t, uint64_t, uint64_t> ToTuple(const TsKey& key) {
  return std::make_tuple(key.symbol_id, key.bucket_ts_ns, key.seq);
}

TEST(TsKeyCodecTest, FixedLayoutAndAppend) {
  const TsKey key{0x01020304U, 0x1122334455667788ULL,
                  0x99AABBCCDDEEFF00ULL};
  const std::string encoded = EncodeTsKey(Slice("ts:"), key);
  ASSERT_EQ(encoded.size(), kDefaultTsKeyPrefix.size() + kTsKeyFixedBodySize);
  EXPECT_EQ(encoded.substr(0, 3), "ts:");
  // 逐字节确认全部 20 字节大端字段布局。
  const unsigned char expected_body[kTsKeyFixedBodySize] = {
      0x01, 0x02, 0x03, 0x04, 0x11, 0x22, 0x33, 0x44,
      0x55, 0x66, 0x77, 0x88, 0x99, 0xAA, 0xBB, 0xCC,
      0xDD, 0xEE, 0xFF, 0x00};
  const std::string body = encoded.substr(3);
  ASSERT_EQ(body.size(), kTsKeyFixedBodySize);
  for (size_t i = 0; i < kTsKeyFixedBodySize; ++i) {
    EXPECT_EQ(static_cast<unsigned char>(body[i]), expected_body[i])
        << "byte index=" << i;
  }

  // 追加模式不应覆盖既有内容。
  std::string dst = "head:";
  EncodeTsKey(Slice("ts:"), key, &dst);
  EXPECT_EQ(dst, "head:" + encoded);

  // 空指针安全返回。
  EncodeTsKey(Slice("ts:"), key, nullptr);
}

TEST(TsKeyCodecTest, SelfAliasedPrefix) {
  const TsKey key{0x01020304U, 0x1122334455667788ULL,
                  0x99AABBCCDDEEFF00ULL};
  std::string body;
  EncodeTsKey(Slice(""), key, &body);
  ASSERT_EQ(body.size(), kTsKeyFixedBodySize);

  // EncodeTsKey：prefix 指向 dst 整个缓冲区。
  std::string dst = "ts:";
  EncodeTsKey(Slice(dst), key, &dst);
  EXPECT_EQ(dst, "ts:ts:" + body);

  // EncodeTsKey：prefix 指向 dst 内部子区间。
  std::string nested = "xx:ts:";
  EncodeTsKey(Slice(nested.data() + 3, 3), key, &nested);
  EXPECT_EQ(nested, "xx:ts:ts:" + body);

  // EncodeTsSymbolPrefix：prefix 指向 dst 整个缓冲区。
  std::string symbol_dst = "ts:";
  EncodeTsSymbolPrefix(Slice(symbol_dst), 0x01020304U, &symbol_dst);
  EXPECT_EQ(symbol_dst, std::string("ts:ts:\x01\x02\x03\x04", 10));

  // EncodeTsSymbolPrefix：prefix 指向 dst 内部子区间。
  std::string sub_dst = "abts:";
  EncodeTsSymbolPrefix(Slice(sub_dst.data() + 2, 3), 0x01020304U, &sub_dst);
  EXPECT_EQ(sub_dst, std::string("abts:ts:\x01\x02\x03\x04", 12));
}

TEST(TsKeyCodecTest, DefaultAndCustomPrefixRoundTrip) {
  const TsKey key{42, 1234567890123ULL, 7};

  const std::string default_encoded = EncodeTsKey(key);
  TsKey decoded;
  ASSERT_TRUE(DecodeTsKey(Slice(default_encoded), &decoded).ok());
  EXPECT_EQ(decoded.symbol_id, key.symbol_id);
  EXPECT_EQ(decoded.bucket_ts_ns, key.bucket_ts_ns);
  EXPECT_EQ(decoded.seq, key.seq);

  // 默认与显式默认前缀编码一致。
  EXPECT_EQ(default_encoded, EncodeTsKey(Slice(kDefaultTsKeyPrefix), key));

  // 空前缀与自定义前缀。
  const std::string empty_encoded = EncodeTsKey(Slice(""), key);
  ASSERT_EQ(empty_encoded.size(), kTsKeyFixedBodySize);
  ASSERT_TRUE(DecodeTsKey(Slice(empty_encoded), Slice(""), &decoded).ok());
  EXPECT_EQ(ToTuple(decoded), ToTuple(key));

  const std::string custom_encoded = EncodeTsKey(Slice("custom/"), key);
  ASSERT_TRUE(
      DecodeTsKey(Slice(custom_encoded), Slice("custom/"), &decoded).ok());
  EXPECT_EQ(ToTuple(decoded), ToTuple(key));
}

TEST(TsKeyCodecTest, BoundaryValues) {
  const uint64_t max64 = std::numeric_limits<uint64_t>::max();
  const uint32_t max32 = std::numeric_limits<uint32_t>::max();
  const std::vector<TsKey> keys = {
      {0, 0, 0},
      {max32, max64, max64},
      {0, max64, 0},
      {max32, 0, max64},
      {1, 1, 1},
  };
  for (const TsKey& key : keys) {
    const std::string encoded = EncodeTsKey(key);
    TsKey decoded;
    ASSERT_TRUE(DecodeTsKey(Slice(encoded), &decoded).ok());
    EXPECT_EQ(decoded.symbol_id, key.symbol_id);
    EXPECT_EQ(decoded.bucket_ts_ns, key.bucket_ts_ns);
    EXPECT_EQ(decoded.seq, key.seq);
    EXPECT_TRUE(IsValidTsKey(Slice(encoded), Slice(kDefaultTsKeyPrefix)));
  }

  // 最大值的字节应为全 0xFF。
  const std::string encoded_max = EncodeTsKey(TsKey{max32, max64, max64});
  for (size_t i = kDefaultTsKeyPrefix.size(); i < encoded_max.size(); ++i) {
    EXPECT_EQ(static_cast<unsigned char>(encoded_max[i]), 0xFFU);
  }
}

TEST(TsKeyCodecTest, ByteOrderMatchesNumericOrder) {
  std::mt19937_64 random(20261229ULL);
  std::vector<std::pair<std::string, TsKey>> entries;
  entries.reserve(1000);
  // 混合随机值与小范围值，增加并列字段的情况。
  for (int i = 0; i < 1000; ++i) {
    TsKey key;
    key.symbol_id = (i % 5 == 0)
                        ? static_cast<uint32_t>(random() % 4)
                        : static_cast<uint32_t>(random());
    key.bucket_ts_ns = (i % 7 == 0) ? random() % 3 : random();
    key.seq = (i % 11 == 0) ? random() % 3 : random();
    entries.emplace_back(EncodeTsKey(key), key);
  }

  std::sort(entries.begin(), entries.end(),
            [](const auto& lhs, const auto& rhs) {
              return Slice(lhs.first).compare(Slice(rhs.first)) < 0;
            });

  // 相邻比较：字节序符号必须等于三元组数值序符号。
  for (size_t i = 1; i < entries.size(); ++i) {
    const int raw_order =
        Slice(entries[i - 1].first).compare(Slice(entries[i].first));
    const int byte_order = (raw_order < 0) ? -1 : (raw_order > 0 ? 1 : 0);
    const auto lhs_tuple = ToTuple(entries[i - 1].second);
    const auto rhs_tuple = ToTuple(entries[i].second);
    int numeric_order = 0;
    if (lhs_tuple < rhs_tuple) {
      numeric_order = -1;
    } else if (lhs_tuple > rhs_tuple) {
      numeric_order = 1;
    }
    EXPECT_EQ(byte_order, numeric_order);
  }
}

TEST(TsKeyCodecTest, CompareTieBreaking) {
  auto compare_sign = [](const std::string& lhs, const std::string& rhs) {
    const int raw = Slice(lhs).compare(Slice(rhs));
    return (raw < 0) ? -1 : (raw > 0 ? 1 : 0);
  };
  const TsKey base{5, 100, 7};
  const std::string base_encoded = EncodeTsKey(base);

  // 同 symbol_id 不同 bucket_ts_ns。
  const std::string earlier_ts = EncodeTsKey(TsKey{5, 99, 7});
  const std::string later_ts = EncodeTsKey(TsKey{5, 101, 7});
  EXPECT_EQ(compare_sign(earlier_ts, base_encoded), -1);
  EXPECT_EQ(compare_sign(later_ts, base_encoded), 1);

  // 同 symbol_id + bucket_ts_ns 不同 seq。
  const std::string lower_seq = EncodeTsKey(TsKey{5, 100, 6});
  const std::string higher_seq = EncodeTsKey(TsKey{5, 100, 8});
  EXPECT_EQ(compare_sign(lower_seq, base_encoded), -1);
  EXPECT_EQ(compare_sign(higher_seq, base_encoded), 1);

  // 完全相等 Key 比较结果为 0。
  const std::string same = EncodeTsKey(TsKey{5, 100, 7});
  EXPECT_EQ(compare_sign(base_encoded, same), 0);

  // 反向比较结果符号相反。
  EXPECT_EQ(compare_sign(later_ts, earlier_ts), 1);
  EXPECT_EQ(compare_sign(earlier_ts, later_ts), -1);
  EXPECT_EQ(compare_sign(higher_seq, lower_seq), 1);
  EXPECT_EQ(compare_sign(lower_seq, higher_seq), -1);
}

TEST(TsKeyCodecTest, DecodeFailureCasesDoNotModifyOutput) {
  const std::string valid = EncodeTsKey(TsKey{7, 100, 1});

  auto expect_failure = [](const Status& status) {
    EXPECT_FALSE(status.ok());
    EXPECT_EQ(status.code(), Code::kCorruption);
  };

  // nullptr 输出参数。
  EXPECT_EQ(DecodeTsKey(Slice(valid), Slice(kDefaultTsKeyPrefix), nullptr)
                .code(),
            Code::kInvalidArgument);
  EXPECT_EQ(DecodeTsKey(Slice(valid), nullptr).code(),
            Code::kInvalidArgument);

  TsKey sentinel{11, 22, 33};
  const TsKey expected_sentinel = sentinel;

  // 截断、空、超长。
  expect_failure(DecodeTsKey(
      Slice(valid.data(), valid.size() - 1), &sentinel));
  expect_failure(DecodeTsKey(Slice(""), &sentinel));
  expect_failure(DecodeTsKey(Slice("ts:"), &sentinel));
  std::string too_long = valid;
  too_long.push_back('\0');
  expect_failure(DecodeTsKey(Slice(too_long), &sentinel));
  EXPECT_EQ(ToTuple(sentinel), ToTuple(expected_sentinel));

  // 前缀不匹配（同长度与不同长度）。
  std::string wrong_prefix = valid;
  wrong_prefix[0] = 'x';
  expect_failure(DecodeTsKey(Slice(wrong_prefix), &sentinel));
  expect_failure(DecodeTsKey(Slice(valid), Slice("other:"), &sentinel));
  EXPECT_EQ(ToTuple(sentinel), ToTuple(expected_sentinel));
}

TEST(TsKeyCodecTest, IsValidTsKey) {
  const std::string valid = EncodeTsKey(TsKey{1, 2, 3});
  EXPECT_TRUE(IsValidTsKey(Slice(valid), Slice(kDefaultTsKeyPrefix)));
  EXPECT_FALSE(IsValidTsKey(Slice(""), Slice(kDefaultTsKeyPrefix)));
  EXPECT_FALSE(IsValidTsKey(
      Slice(valid.data(), valid.size() - 1), Slice(kDefaultTsKeyPrefix)));
  EXPECT_FALSE(IsValidTsKey(Slice(valid), Slice("bad:")));
  std::string too_long = valid + "x";
  EXPECT_FALSE(IsValidTsKey(Slice(too_long), Slice(kDefaultTsKeyPrefix)));
}

TEST(TsKeyCodecTest, SymbolPrefixEncodingAndDecoding) {
  std::string dst = "pre:";
  EncodeTsSymbolPrefix(Slice("ts:"), 0x01020304U, &dst);
  EXPECT_EQ(dst, "pre:ts:\x01\x02\x03\x04");
  EncodeTsSymbolPrefix(Slice("ts:"), 5, nullptr);

  uint32_t symbol_id = 0;
  ASSERT_TRUE(
      DecodeTsSymbolPrefix(Slice(dst.data() + 4, dst.size() - 4),
                           Slice("ts:"), &symbol_id));
  EXPECT_EQ(symbol_id, 0x01020304U);

  // 允许完整 Key 或更长的前缀。
  const std::string full = EncodeTsKey(TsKey{9, 0, 0});
  symbol_id = 0;
  ASSERT_TRUE(DecodeTsSymbolPrefix(Slice(full), Slice("ts:"), &symbol_id));
  EXPECT_EQ(symbol_id, 9U);

  // 长度不足、前缀不匹配、空输出参数。
  symbol_id = 123;
  EXPECT_FALSE(
      DecodeTsSymbolPrefix(Slice("ts:\x01\x02\x03"), Slice("ts:"), &symbol_id));
  EXPECT_FALSE(DecodeTsSymbolPrefix(Slice("xx:\x01\x02\x03\x04"),
                                    Slice("ts:"), &symbol_id));
  EXPECT_FALSE(DecodeTsSymbolPrefix(Slice(full), Slice("ts:"), nullptr));
  EXPECT_EQ(symbol_id, 123U);
}

TEST(TsKeyCodecTest, SameTsSymbol) {
  const Slice prefix("ts:");
  const std::string lhs = EncodeTsKey(prefix, TsKey{5, 100, 1});
  const std::string rhs = EncodeTsKey(prefix, TsKey{5, 999, 7});
  const std::string other = EncodeTsKey(prefix, TsKey{6, 100, 1});

  uint32_t symbol_id = 999;
  EXPECT_TRUE(SameTsSymbol(Slice(lhs), Slice(rhs), prefix, &symbol_id));
  EXPECT_EQ(symbol_id, 5U);

  symbol_id = 999;
  EXPECT_FALSE(SameTsSymbol(Slice(lhs), Slice(other), prefix, &symbol_id));
  EXPECT_EQ(symbol_id, 999U);

  // 仅 symbol 前缀或非法/非 TS Key 均视为不合法。
  std::string symbol_only;
  EncodeTsSymbolPrefix(prefix, 5, &symbol_only);
  EXPECT_FALSE(SameTsSymbol(Slice(symbol_only), Slice(rhs), prefix));
  EXPECT_FALSE(SameTsSymbol(Slice("plain-key"), Slice(rhs), prefix));
  EXPECT_FALSE(SameTsSymbol(Slice(lhs), Slice(""), prefix));
  // 前缀不匹配。
  EXPECT_FALSE(SameTsSymbol(Slice(lhs), Slice(rhs), Slice("bad:")));
  // 空前缀场景同样有效。
  const std::string empty_lhs = EncodeTsKey(Slice(""), TsKey{8, 0, 0});
  const std::string empty_rhs = EncodeTsKey(Slice(""), TsKey{8, 1, 1});
  EXPECT_TRUE(
      SameTsSymbol(Slice(empty_lhs), Slice(empty_rhs), Slice("")));
}

TEST(TsKeyCodecTest, SameTsSymbolRange) {
  const Slice prefix("ts:");
  const size_t prefix_size = prefix.size();
  const std::string start_full = EncodeTsKey(prefix, TsKey{3, 10, 0});
  const std::string end_full = EncodeTsKey(prefix, TsKey{3, 20, 0});
  const std::string other_full = EncodeTsKey(prefix, TsKey{4, 10, 0});

  uint32_t symbol_id = 0;
  EXPECT_TRUE(SameTsSymbolRange(Slice(start_full), Slice(end_full), prefix,
                                &symbol_id));
  EXPECT_EQ(symbol_id, 3U);

  // symbol 前缀（prefix+4）与 symbol/time 前缀（prefix+12）均可。
  std::string start_symbol;
  EncodeTsSymbolPrefix(prefix, 3, &start_symbol);
  ASSERT_EQ(start_symbol.size(), prefix_size + 4);
  const std::string end_time = end_full.substr(0, prefix_size + 12);
  symbol_id = 0;
  EXPECT_TRUE(SameTsSymbolRange(Slice(start_symbol), Slice(end_time), prefix,
                                &symbol_id));
  EXPECT_EQ(symbol_id, 3U);

  // 边界长度 prefix+4 与 prefix+20 均合法；超出区间非法。
  EXPECT_TRUE(SameTsSymbolRange(Slice(start_symbol), Slice(end_full), prefix));
  EXPECT_FALSE(SameTsSymbolRange(
      Slice(start_symbol.data(), start_symbol.size() - 1), Slice(end_full),
      prefix));
  const std::string too_long = end_full + "x";
  EXPECT_FALSE(
      SameTsSymbolRange(Slice(start_full), Slice(too_long), prefix));

  // 跨 symbol 或前缀不匹配。
  symbol_id = 77;
  EXPECT_FALSE(SameTsSymbolRange(Slice(start_full), Slice(other_full), prefix,
                                 &symbol_id));
  EXPECT_EQ(symbol_id, 77U);
  EXPECT_FALSE(SameTsSymbolRange(Slice(start_full), Slice(end_full),
                                 Slice("bad:")));
  EXPECT_FALSE(SameTsSymbolRange(Slice(""), Slice(end_full), prefix));
}

TEST(TsKeyCodecTest, ExtractTsSymbolAndTime) {
  const Slice prefix("ts:");
  const std::string encoded = EncodeTsKey(prefix, TsKey{77, 123456789ULL, 9});
  uint32_t symbol_id = 0;
  uint64_t bucket_ts_ns = 0;
  ASSERT_TRUE(ExtractTsSymbolAndTime(Slice(encoded), prefix, &symbol_id,
                                     &bucket_ts_ns)
                  .ok());
  EXPECT_EQ(symbol_id, 77U);
  EXPECT_EQ(bucket_ts_ns, 123456789ULL);

  // 非法输入返回 Corruption，且不修改输出。
  symbol_id = 1;
  bucket_ts_ns = 2;
  auto expect_corruption = [&](Slice encoded_input, Slice expected_prefix) {
    const Status status = ExtractTsSymbolAndTime(
        encoded_input, expected_prefix, &symbol_id, &bucket_ts_ns);
    EXPECT_EQ(status.code(), Code::kCorruption);
    EXPECT_EQ(symbol_id, 1U);
    EXPECT_EQ(bucket_ts_ns, 2U);
  };
  expect_corruption(Slice(encoded.data(), encoded.size() - 1), prefix);
  expect_corruption(Slice("ts:"), prefix);
  expect_corruption(Slice(encoded), Slice("bad:"));
  const std::string too_long = encoded + "x";
  expect_corruption(Slice(too_long), prefix);

  EXPECT_EQ(ExtractTsSymbolAndTime(Slice(encoded), prefix, nullptr,
                                   &bucket_ts_ns)
                .code(),
            Code::kInvalidArgument);
  EXPECT_EQ(ExtractTsSymbolAndTime(Slice(encoded), prefix, &symbol_id, nullptr)
                .code(),
            Code::kInvalidArgument);
}

TEST(TsKeyCodecTest, EncodeTsSymbolUpperBound) {
  std::string dst = "pre:";
  ASSERT_TRUE(EncodeTsSymbolUpperBound(Slice("ts:"), 7, &dst));
  std::string expected = "pre:";
  EncodeTsSymbolPrefix(Slice("ts:"), 8, &expected);
  EXPECT_EQ(dst, expected);

  uint32_t symbol_id = 0;
  ASSERT_TRUE(DecodeTsSymbolPrefix(Slice(dst.data() + 4, dst.size() - 4),
                                   Slice("ts:"), &symbol_id));
  EXPECT_EQ(symbol_id, 8U);

  // 空前缀。
  std::string empty_dst;
  ASSERT_TRUE(EncodeTsSymbolUpperBound(Slice(""), 0, &empty_dst));
  EXPECT_EQ(empty_dst, std::string("\x00\x00\x00\x01", 4));

  // 溢出保护与空指针保护：失败时不修改 dst。
  std::string untouched = "keep";
  EXPECT_FALSE(EncodeTsSymbolUpperBound(
      Slice("ts:"), std::numeric_limits<uint32_t>::max(), &untouched));
  EXPECT_EQ(untouched, "keep");
  EXPECT_FALSE(
      EncodeTsSymbolUpperBound(Slice("ts:"), 1, nullptr));
}

}  // namespace
}  // namespace raftkv
