#include "raftkv/storage/ts_block.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "raftkv/common/coding.h"

namespace raftkv {
namespace {

// 通过位拷贝将 double 转为 uint64_t，避免浮点比较干扰位模式测试。
uint64_t BitsOfDouble(double value) {
  uint64_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  return bits;
}

// 通过位拷贝将 uint64_t 写入 double，构造 -0.0/NaN 等特殊位模式。
void SetDoubleBits(double* out, uint64_t bits) {
  std::memcpy(out, &bits, sizeof(bits));
}

// 追加 4 字节小端整数，供手工构造损坏块头部使用。
void AppendFixed32(std::string* dst, uint32_t value) {
  char buf[4];
  EncodeFixed32(buf, value);
  dst->append(buf, sizeof(buf));
}

// 构造一条合法的列式块条目。
TsBlockEntry MakeEntry(Slice prefix, uint32_t symbol, uint64_t bucket,
                       uint64_t ts_seq, uint64_t sequence,
                       const TickValue& tick) {
  TsBlockEntry entry;
  entry.key.user_key = EncodeTsKey(prefix, TsKey{symbol, bucket, ts_seq});
  entry.key.sequence = sequence;
  entry.key.type = ValueType::kValue;
  entry.value = EncodeTickValue(tick);
  return entry;
}

// 读取一列在 payload 中的偏移与长度，供损坏输入测试定位。
void LocateColumn(Slice payload, size_t index, size_t* data_offset,
                  size_t* data_len) {
  size_t offset = 12 + DecodeFixed32(payload.data() + 8);
  for (size_t i = 0; i <= index; ++i) {
    const uint32_t len = DecodeFixed32(payload.data() + offset);
    offset += 4;
    if (i == index) {
      *data_offset = offset;
      *data_len = len;
      return;
    }
    offset += len;
  }
}

// 生成指定条数的样例块，供多组往返与损坏输入测试复用。
void BuildSampleBlock(Slice prefix, size_t count, std::string* payload,
                      std::vector<TsBlockEntry>* entries) {
  TsBlockBuilder builder(prefix);
  entries->clear();
  const uint64_t base_ts = 1700000000000000000ULL;
  for (size_t i = 0; i < count; ++i) {
    TickValue tick;
    tick.price = 10.0 + static_cast<double>(i) * 0.25;
    tick.bid = tick.price - 0.125;
    tick.ask = tick.price + 0.125;
    tick.volume = 100 + static_cast<int64_t>(i) * 3;
    TsBlockEntry entry = MakeEntry(
        prefix, 1, base_ts + static_cast<uint64_t>(i) * 1000000ULL, i,
        9000 + static_cast<uint64_t>(i), tick);
    const bool added = builder.TryAdd(entry.key, Slice(entry.value));
    ASSERT_TRUE(added);
    entries->push_back(entry);
  }
  ASSERT_TRUE(builder.Finish(payload).ok());
}

TEST(TsBlockTest, TickValueEncodingAndValidation) {
  TickValue tick;
  tick.price = 1.5;
  tick.bid = -2.25;
  tick.ask = 3.75;
  tick.volume = -123456789;

  // 追加编码保持原有内容，且固定为 32 字节小端位模式。
  std::string encoded = "head:";
  EncodeTickValue(tick, &encoded);
  ASSERT_EQ(encoded.size(), 5 + kTickValueSize);
  const char* body = encoded.data() + 5;
  EXPECT_EQ(DecodeFixed64(body), BitsOfDouble(tick.price));
  EXPECT_EQ(DecodeFixed64(body + 8), BitsOfDouble(tick.bid));
  EXPECT_EQ(DecodeFixed64(body + 16), BitsOfDouble(tick.ask));
  uint64_t volume_bits = 0;
  std::memcpy(&volume_bits, &tick.volume, sizeof(volume_bits));
  EXPECT_EQ(DecodeFixed64(body + 24), volume_bits);
  EXPECT_EQ(encoded, "head:" + EncodeTickValue(tick));

  // 空指针输出安全返回。
  EncodeTickValue(tick, nullptr);

  TickValue decoded;
  ASSERT_TRUE(DecodeTickValue(Slice(body, kTickValueSize), &decoded).ok());
  EXPECT_EQ(BitsOfDouble(decoded.price), BitsOfDouble(tick.price));
  EXPECT_EQ(BitsOfDouble(decoded.bid), BitsOfDouble(tick.bid));
  EXPECT_EQ(BitsOfDouble(decoded.ask), BitsOfDouble(tick.ask));
  EXPECT_EQ(decoded.volume, tick.volume);

  // 失败时返回错误且不修改 *out。
  TickValue sentinel;
  sentinel.price = 42.5;
  sentinel.bid = 43.5;
  sentinel.ask = 44.5;
  sentinel.volume = 7;
  EXPECT_EQ(DecodeTickValue(Slice("short"), &sentinel).code(),
            Code::kCorruption);
  EXPECT_EQ(DecodeTickValue(Slice(body, kTickValueSize - 1), &sentinel).code(),
            Code::kCorruption);
  const std::string too_long = std::string(body, kTickValueSize) + "x";
  EXPECT_EQ(DecodeTickValue(Slice(too_long), &sentinel).code(),
            Code::kCorruption);
  EXPECT_EQ(DecodeTickValue(Slice(body, kTickValueSize), nullptr).code(),
            Code::kInvalidArgument);
  EXPECT_EQ(sentinel.price, 42.5);
  EXPECT_EQ(sentinel.bid, 43.5);
  EXPECT_EQ(sentinel.ask, 44.5);
  EXPECT_EQ(sentinel.volume, 7);
}

TEST(TsBlockTest, RoundTripThousandTicksAndCompression) {
  constexpr size_t kCount = 1000;
  const Slice prefix(kDefaultTsKeyPrefix);
  TsBlockBuilder builder(prefix);
  std::vector<TsBlockEntry> original;
  original.reserve(kCount);
  size_t raw_total = 0;
  const uint64_t base_ts = 1700000000000000000ULL;

  for (size_t i = 0; i < kCount; ++i) {
    const uint32_t symbol = 1U + static_cast<uint32_t>(i % 4);
    const uint64_t bucket =
        base_ts + static_cast<uint64_t>(i) * 1000000ULL;
    const uint64_t ts_seq = static_cast<uint64_t>(i / 4);
    const uint64_t internal_seq = 5000ULL + static_cast<uint64_t>(i) * 17ULL;
    TickValue tick;
    const double base_price = 100.0 + static_cast<double>(i % 50) * 0.5;
    tick.price = base_price;
    tick.bid = base_price - 0.25;
    tick.ask = base_price + 0.25;
    tick.volume = 100 + static_cast<int64_t>(i % 10) * 5;
    TsBlockEntry entry =
        MakeEntry(prefix, symbol, bucket, ts_seq, internal_seq, tick);
    ASSERT_TRUE(builder.TryAdd(entry.key, Slice(entry.value)));
    raw_total += entry.key.user_key.size() + sizeof(uint64_t) +
                 entry.value.size();
    original.push_back(entry);
  }
  ASSERT_EQ(builder.entry_count(), kCount);
  ASSERT_TRUE(builder.eligible());

  std::string payload;
  ASSERT_TRUE(builder.Finish(&payload).ok());
  // 列式编码体积应显著小于原始逐条字节总和。
  EXPECT_LT(payload.size(), raw_total / 2) << "raw_total=" << raw_total;

  std::vector<TsBlockEntry> decoded;
  ASSERT_TRUE(TsBlockReader::Decode(Slice(payload), &decoded).ok());
  ASSERT_EQ(decoded.size(), original.size());
  for (size_t i = 0; i < original.size(); ++i) {
    EXPECT_EQ(decoded[i].key.user_key, original[i].key.user_key) << i;
    EXPECT_EQ(decoded[i].key.sequence, original[i].key.sequence) << i;
    EXPECT_EQ(decoded[i].key.type, original[i].key.type) << i;
    EXPECT_EQ(decoded[i].value, original[i].value) << i;
  }
}

TEST(TsBlockTest, BitExactSpecialDoubleRoundTrip) {
  const Slice prefix(kDefaultTsKeyPrefix);
  std::vector<TickValue> ticks(3);
  // 第 1 条：-0.0 / +0.0 / qNaN payload。
  SetDoubleBits(&ticks[0].price, 0x8000000000000000ULL);
  SetDoubleBits(&ticks[0].bid, 0x0000000000000000ULL);
  SetDoubleBits(&ticks[0].ask, 0x7FF8000000000001ULL);
  ticks[0].volume = std::numeric_limits<int64_t>::min();
  // 第 2 条：sNaN payload / 负 NaN payload / -0.0。
  SetDoubleBits(&ticks[1].price, 0x7FF0000000000001ULL);
  SetDoubleBits(&ticks[1].bid, 0xFFF800000000ABCDULL);
  SetDoubleBits(&ticks[1].ask, 0x8000000000000000ULL);
  ticks[1].volume = -1;
  // 第 3 条：-inf / +inf / 默认 qNaN。
  SetDoubleBits(&ticks[2].price, 0xFFF0000000000000ULL);
  SetDoubleBits(&ticks[2].bid, 0x7FF0000000000000ULL);
  SetDoubleBits(&ticks[2].ask, 0x7FF8000000000000ULL);
  ticks[2].volume = 0;

  TsBlockBuilder builder(prefix);
  std::vector<TsBlockEntry> original;
  for (size_t i = 0; i < ticks.size(); ++i) {
    TsBlockEntry entry =
        MakeEntry(prefix, 7, 1000ULL + static_cast<uint64_t>(i), i, i + 1,
                  ticks[i]);
    ASSERT_TRUE(builder.TryAdd(entry.key, Slice(entry.value)));
    original.push_back(entry);
  }
  std::string payload;
  ASSERT_TRUE(builder.Finish(&payload).ok());

  std::vector<TsBlockEntry> decoded;
  ASSERT_TRUE(TsBlockReader::Decode(Slice(payload), &decoded).ok());
  ASSERT_EQ(decoded.size(), original.size());
  for (size_t i = 0; i < decoded.size(); ++i) {
    // 逐字节比较规范编码，确保 -0.0 与 NaN payload 完全一致。
    EXPECT_EQ(decoded[i].value, original[i].value) << i;
    TickValue tick;
    ASSERT_TRUE(DecodeTickValue(Slice(decoded[i].value), &tick).ok());
    TickValue expected;
    ASSERT_TRUE(DecodeTickValue(Slice(original[i].value), &expected).ok());
    EXPECT_EQ(BitsOfDouble(tick.price), BitsOfDouble(expected.price)) << i;
    EXPECT_EQ(BitsOfDouble(tick.bid), BitsOfDouble(expected.bid)) << i;
    EXPECT_EQ(BitsOfDouble(tick.ask), BitsOfDouble(expected.ask)) << i;
    EXPECT_EQ(tick.volume, expected.volume) << i;
  }
  TickValue first_decoded;
  ASSERT_TRUE(
      DecodeTickValue(Slice(decoded[0].value), &first_decoded).ok());
  EXPECT_EQ(BitsOfDouble(first_decoded.price), 0x8000000000000000ULL);
}

TEST(TsBlockTest, DeletionTombstoneInvalidatesBlock) {
  const Slice prefix(kDefaultTsKeyPrefix);
  TickValue tick;
  tick.price = 1.0;
  tick.bid = 0.5;
  tick.ask = 1.5;
  tick.volume = 10;
  TsBlockEntry entry = MakeEntry(prefix, 1, 123456ULL, 1, 10, tick);

  TsBlockBuilder builder(prefix);
  ASSERT_TRUE(builder.TryAdd(entry.key, Slice(entry.value)));
  EXPECT_TRUE(builder.eligible());

  InternalKey tombstone = entry.key;
  tombstone.type = ValueType::kDeletion;
  EXPECT_FALSE(builder.TryAdd(tombstone, Slice(entry.value)));
  EXPECT_FALSE(builder.eligible());
  EXPECT_EQ(builder.entry_count(), 1U);
  // 失效后继续提交合法条目仍被拒绝。
  EXPECT_FALSE(builder.TryAdd(entry.key, Slice(entry.value)));

  std::string output = "keep";
  EXPECT_EQ(builder.Finish(&output).code(), Code::kInvalidArgument);
  EXPECT_EQ(output, "keep");
}

TEST(TsBlockTest, InvalidKeyOrValueInvalidatesBlock) {
  TickValue tick;
  tick.price = 2.0;
  tick.bid = 1.5;
  tick.ask = 2.5;
  tick.volume = 20;
  const std::string valid_value = EncodeTickValue(tick);

  // 非 TsKey 前缀。
  {
    TsBlockBuilder builder;
    InternalKey key;
    key.user_key = "bad:" + std::string(kTsKeyFixedBodySize, 'x');
    key.sequence = 1;
    key.type = ValueType::kValue;
    EXPECT_FALSE(builder.TryAdd(key, Slice(valid_value)));
    EXPECT_FALSE(builder.eligible());
    EXPECT_EQ(builder.Finish(nullptr).code(), Code::kInvalidArgument);
    std::string output;
    EXPECT_EQ(builder.Finish(&output).code(), Code::kInvalidArgument);
  }

  // 前缀不匹配。
  {
    TsBlockBuilder builder(Slice("custom/"));
    TsBlockEntry entry =
        MakeEntry(Slice(kDefaultTsKeyPrefix), 1, 100ULL, 1, 1, tick);
    EXPECT_FALSE(builder.TryAdd(entry.key, Slice(entry.value)));
    EXPECT_FALSE(builder.eligible());
    std::string output;
    EXPECT_EQ(builder.Finish(&output).code(), Code::kInvalidArgument);
  }

  // value 非 32 字节（过短与过长）。
  {
    TsBlockBuilder builder;
    TsBlockEntry entry =
        MakeEntry(Slice(kDefaultTsKeyPrefix), 1, 100ULL, 1, 1, tick);
    const std::string short_value(kTickValueSize - 1, '\0');
    const std::string long_value(kTickValueSize + 1, '\0');
    EXPECT_FALSE(builder.TryAdd(entry.key, Slice(short_value)));
    EXPECT_FALSE(builder.eligible());
    EXPECT_EQ(builder.entry_count(), 0U);
    std::string output;
    EXPECT_EQ(builder.Finish(&output).code(), Code::kInvalidArgument);

    builder.Reset();
    EXPECT_FALSE(builder.TryAdd(entry.key, Slice(long_value)));
    EXPECT_FALSE(builder.eligible());
    EXPECT_EQ(builder.Finish(&output).code(), Code::kInvalidArgument);
  }

  // 前缀长度超过上限时构建器直接失效，Reset 后仍不可用。
  {
    const std::string long_prefix(kMaxTsBlockPrefixSize + 1, 'p');
    TsBlockBuilder builder{Slice(long_prefix)};
    EXPECT_FALSE(builder.eligible());
    TsBlockEntry entry =
        MakeEntry(Slice(long_prefix), 1, 100ULL, 1, 1, tick);
    EXPECT_FALSE(builder.TryAdd(entry.key, Slice(entry.value)));
    EXPECT_FALSE(builder.eligible());
    builder.Reset();
    EXPECT_FALSE(builder.eligible());
    EXPECT_FALSE(builder.TryAdd(entry.key, Slice(entry.value)));
    std::string output;
    EXPECT_EQ(builder.Finish(&output).code(), Code::kInvalidArgument);
  }
}

TEST(TsBlockTest, EmptyBuilderAndResetReuse) {
  const Slice prefix(kDefaultTsKeyPrefix);
  TickValue tick;
  tick.price = 3.0;
  tick.bid = 2.5;
  tick.ask = 3.5;
  tick.volume = 30;
  TsBlockEntry entry = MakeEntry(prefix, 2, 200ULL, 5, 50, tick);

  TsBlockBuilder builder;
  EXPECT_FALSE(builder.eligible());
  EXPECT_EQ(builder.entry_count(), 0U);
  std::string output = "unchanged";
  EXPECT_EQ(builder.Finish(&output).code(), Code::kInvalidArgument);
  EXPECT_EQ(output, "unchanged");
  EXPECT_EQ(builder.Finish(nullptr).code(), Code::kInvalidArgument);

  ASSERT_TRUE(builder.TryAdd(entry.key, Slice(entry.value)));
  ASSERT_TRUE(builder.eligible());
  ASSERT_TRUE(builder.Finish(&output).ok());
  EXPECT_FALSE(output.empty());

  // Reset 后清空并恢复可用状态。
  builder.Reset();
  EXPECT_FALSE(builder.eligible());
  EXPECT_EQ(builder.entry_count(), 0U);
  ASSERT_TRUE(builder.TryAdd(entry.key, Slice(entry.value)));
  EXPECT_EQ(builder.entry_count(), 1U);
  std::string payload;
  ASSERT_TRUE(builder.Finish(&payload).ok());

  std::vector<TsBlockEntry> decoded;
  ASSERT_TRUE(TsBlockReader::Decode(Slice(payload), &decoded).ok());
  ASSERT_EQ(decoded.size(), 1U);
  EXPECT_EQ(decoded[0].key.user_key, entry.key.user_key);
  EXPECT_EQ(decoded[0].key.sequence, entry.key.sequence);
  EXPECT_EQ(decoded[0].key.type, ValueType::kValue);
  EXPECT_EQ(decoded[0].value, entry.value);
}

TEST(TsBlockTest, CustomAndEmptyPrefixRoundTrip) {
  const std::string custom_prefix = "custom/";
  const std::vector<Slice> prefixes = {Slice(custom_prefix), Slice("")};
  for (const Slice prefix : prefixes) {
    std::string payload;
    std::vector<TsBlockEntry> original;
    BuildSampleBlock(prefix, 5, &payload, &original);

    std::vector<TsBlockEntry> decoded;
    ASSERT_TRUE(TsBlockReader::Decode(Slice(payload), &decoded).ok());
    ASSERT_EQ(decoded.size(), original.size());
    for (size_t i = 0; i < original.size(); ++i) {
      EXPECT_EQ(decoded[i].key.user_key, original[i].key.user_key);
      EXPECT_EQ(decoded[i].key.sequence, original[i].key.sequence);
      EXPECT_EQ(decoded[i].key.type, original[i].key.type);
      EXPECT_EQ(decoded[i].value, original[i].value);
      if (!prefix.empty()) {
        EXPECT_TRUE(Slice(decoded[i].key.user_key).starts_with(prefix));
      }
    }
  }
}

TEST(TsBlockTest, SingleAndTwoEntryBlocks) {
  const Slice prefix(kDefaultTsKeyPrefix);
  const size_t counts[] = {1, 2};
  for (size_t count : counts) {
    std::string payload;
    std::vector<TsBlockEntry> original;
    BuildSampleBlock(prefix, count, &payload, &original);
    std::vector<TsBlockEntry> decoded;
    ASSERT_TRUE(TsBlockReader::Decode(Slice(payload), &decoded).ok());
    ASSERT_EQ(decoded.size(), count);
    for (size_t i = 0; i < count; ++i) {
      EXPECT_EQ(decoded[i].key.user_key, original[i].key.user_key);
      EXPECT_EQ(decoded[i].key.sequence, original[i].key.sequence);
      EXPECT_EQ(decoded[i].key.type, original[i].key.type);
      EXPECT_EQ(decoded[i].value, original[i].value);
    }
  }
}

TEST(TsBlockTest, CorruptedInputsRejectedAndOutputPreserved) {
  const Slice prefix(kDefaultTsKeyPrefix);
  std::string payload;
  std::vector<TsBlockEntry> sample;
  BuildSampleBlock(prefix, 3, &payload, &sample);

  // 用于验证失败时 *entries 不被修改的哨兵内容。
  std::vector<TsBlockEntry> sentinel(1);
  sentinel[0].key.user_key = "sentinel-key";
  sentinel[0].key.sequence = 99;
  sentinel[0].key.type = ValueType::kValue;
  sentinel[0].value = "sentinel-value";

  auto expect_corruption = [&](const std::string& corrupted,
                               const char* label) {
    SCOPED_TRACE(label);
    std::vector<TsBlockEntry> entries = sentinel;
    const Status status = TsBlockReader::Decode(Slice(corrupted), &entries);
    EXPECT_EQ(status.code(), Code::kCorruption) << status.ToString();
    ASSERT_EQ(entries.size(), sentinel.size());
    EXPECT_EQ(entries[0].key.user_key, sentinel[0].key.user_key);
    EXPECT_EQ(entries[0].key.sequence, sentinel[0].key.sequence);
    EXPECT_EQ(entries[0].key.type, sentinel[0].key.type);
    EXPECT_EQ(entries[0].value, sentinel[0].value);
  };

  // nullptr 输出参数返回 InvalidArgument。
  EXPECT_EQ(TsBlockReader::Decode(Slice(payload), nullptr).code(),
            Code::kInvalidArgument);

  // 魔数错误。
  {
    std::string corrupted = payload;
    corrupted[0] = static_cast<char>(corrupted[0] ^ 0x01);
    expect_corruption(corrupted, "wrong magic");
  }
  // entry_count == 0。
  {
    std::string corrupted = payload;
    EncodeFixed32(corrupted.data() + 4, 0);
    expect_corruption(corrupted, "zero entry count");
  }
  // entry_count 超过上限。
  {
    std::string corrupted = payload;
    EncodeFixed32(corrupted.data() + 4, kMaxTsBlockEntries + 1U);
    expect_corruption(corrupted, "entry count too large");
    EncodeFixed32(corrupted.data() + 4, 0xFFFFFFFFU);
    expect_corruption(corrupted, "entry count max uint32");
  }
  // 头部截断。
  expect_corruption(payload.substr(0, 11), "truncated header 11");
  expect_corruption(payload.substr(0, 3), "truncated header 3");
  expect_corruption(std::string(), "empty input");
  // prefix_len 越界与 prefix 截断。
  {
    std::string corrupted = payload;
    EncodeFixed32(corrupted.data() + 8, 0xFFFFFFFFU);
    expect_corruption(corrupted, "prefix length overflow");
  }
  {
    // 默认前缀长度为 3；截断到仅剩 2 字节前缀。
    expect_corruption(payload.substr(0, 12 + 2), "truncated prefix");
  }
  // 列截断：列长度字段不完整、列数据不足、末尾缺字节。
  {
    const size_t first_column_length_offset = 12 + prefix.size();
    expect_corruption(payload.substr(0, first_column_length_offset + 2),
                      "truncated column length field");
    size_t data_offset = 0;
    size_t data_len = 0;
    LocateColumn(Slice(payload), 0, &data_offset, &data_len);
    ASSERT_GT(data_len, 1U);
    expect_corruption(payload.substr(0, data_offset + 1),
                      "truncated column data");
    expect_corruption(payload.substr(0, payload.size() - 1),
                      "missing trailing byte");
  }
  // 尾随多余字节。
  {
    std::string corrupted = payload;
    corrupted.push_back('\0');
    expect_corruption(corrupted, "trailing zero byte");
    corrupted.push_back('X');
    expect_corruption(corrupted, "trailing extra bytes");
  }
  // 篡改列长度与列数据。
  {
    size_t data_offset = 0;
    size_t data_len = 0;
    LocateColumn(Slice(payload), 0, &data_offset, &data_len);
    ASSERT_GT(data_len, 0U);
    std::string corrupted = payload;
    EncodeFixed32(corrupted.data() + data_offset - 4,
                  static_cast<uint32_t>(data_len + 100));
    expect_corruption(corrupted, "tampered column length");
  }
  {
    size_t data_offset = 0;
    size_t data_len = 0;
    LocateColumn(Slice(payload), 0, &data_offset, &data_len);
    std::string corrupted = payload;
    for (size_t i = 0; i < data_len; ++i) {
      corrupted[data_offset + i] = static_cast<char>(0xFF);
    }
    expect_corruption(corrupted, "tampered column bytes");
  }
}

TEST(TsBlockTest, SameUserKeyDescendingSequenceRoundTrip) {
  const Slice prefix(kDefaultTsKeyPrefix);
  TickValue ticks[3];
  for (int i = 0; i < 3; ++i) {
    ticks[i].price = 20.0 + static_cast<double>(i);
    ticks[i].bid = 19.5 + static_cast<double>(i);
    ticks[i].ask = 20.5 + static_cast<double>(i);
    ticks[i].volume = 100 + i;
  }
  const uint64_t sequences[] = {300, 200, 100};
  TsBlockBuilder builder(prefix);
  std::vector<TsBlockEntry> original;
  // 模拟 LSM 块内同一 user_key 的多版本，sequence 降序排列。
  for (size_t i = 0; i < 3; ++i) {
    TsBlockEntry entry =
        MakeEntry(prefix, 1, 123456789ULL, 42, sequences[i], ticks[i]);
    ASSERT_TRUE(builder.TryAdd(entry.key, Slice(entry.value)));
    original.push_back(entry);
  }
  std::string payload;
  ASSERT_TRUE(builder.Finish(&payload).ok());

  std::vector<TsBlockEntry> decoded;
  ASSERT_TRUE(TsBlockReader::Decode(Slice(payload), &decoded).ok());
  ASSERT_EQ(decoded.size(), original.size());
  for (size_t i = 0; i < original.size(); ++i) {
    EXPECT_EQ(decoded[i].key.user_key, original[i].key.user_key) << i;
    EXPECT_EQ(decoded[i].key.sequence, original[i].key.sequence) << i;
    EXPECT_EQ(decoded[i].key.type, ValueType::kValue) << i;
    EXPECT_EQ(decoded[i].value, original[i].value) << i;
  }
  EXPECT_GT(decoded[0].key.sequence, decoded[1].key.sequence);
  EXPECT_GT(decoded[1].key.sequence, decoded[2].key.sequence);
}

TEST(TsBlockTest, DecodeRejectsMemoryAmplification) {
  const Slice prefix(kDefaultTsKeyPrefix);
  std::string payload;
  std::vector<TsBlockEntry> sample;
  BuildSampleBlock(prefix, 3, &payload, &sample);

  std::vector<TsBlockEntry> sentinel(1);
  sentinel[0].key.user_key = "sentinel-key";
  sentinel[0].key.sequence = 77;
  sentinel[0].key.type = ValueType::kValue;
  sentinel[0].value = "sentinel-value";

  // 保留原始 8 列字节，仅替换头部与 prefix 以构造放大炸弹。
  const size_t columns_offset = 12 + prefix.size();
  ASSERT_GT(payload.size(), columns_offset);
  const std::string column_bytes = payload.substr(columns_offset);

  auto expect_corruption = [&](const std::string& crafted,
                               const char* label) {
    SCOPED_TRACE(label);
    std::vector<TsBlockEntry> entries = sentinel;
    const Status status = TsBlockReader::Decode(Slice(crafted), &entries);
    EXPECT_EQ(status.code(), Code::kCorruption) << status.ToString();
    ASSERT_EQ(entries.size(), sentinel.size());
    EXPECT_EQ(entries[0].key.user_key, sentinel[0].key.user_key);
    EXPECT_EQ(entries[0].key.sequence, sentinel[0].key.sequence);
    EXPECT_EQ(entries[0].key.type, sentinel[0].key.type);
    EXPECT_EQ(entries[0].value, sentinel[0].value);
  };

  // prefix_len 超过 kMaxTsBlockPrefixSize。
  {
    const uint32_t oversized_prefix = kMaxTsBlockPrefixSize + 1U;
    std::string crafted;
    AppendFixed32(&crafted, kTsBlockMagic);
    AppendFixed32(&crafted, 3);
    AppendFixed32(&crafted, oversized_prefix);
    crafted.append(oversized_prefix, 'p');
    crafted.append(column_bytes);
    expect_corruption(crafted, "prefix length exceeds limit");
  }
  // prefix_len 未超限但 prefix_len * entry_count 超出总解码预算。
  {
    const uint32_t entry_count = kMaxTsBlockEntries;
    const uint32_t prefix_len = static_cast<uint32_t>(kMaxTsBlockPrefixSize);
    std::string crafted;
    AppendFixed32(&crafted, kTsBlockMagic);
    AppendFixed32(&crafted, entry_count);
    AppendFixed32(&crafted, prefix_len);
    crafted.append(prefix_len, 'q');
    crafted.append(column_bytes);
    expect_corruption(crafted, "amplified decoded size");
  }
}

}  // namespace
}  // namespace raftkv
