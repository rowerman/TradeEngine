#include "raftkv/storage/ts_codecs.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <random>
#include <string>
#include <vector>

namespace raftkv {
namespace {

// INT64_MAX 的无符号位模式。
constexpr uint64_t kInt64MaxBits = 0x7FFFFFFFFFFFFFFFULL;
// INT64_MIN 的无符号位模式。
constexpr uint64_t kInt64MinBits = 0x8000000000000000ULL;
// UINT64_MAX 位模式。
constexpr uint64_t kUint64MaxBits = 0xFFFFFFFFFFFFFFFFULL;

// 使用 DeltaOfDeltaEncoder 编码整段序列。
std::string EncodeValues(const std::vector<uint64_t>& values) {
  DeltaOfDeltaEncoder encoder;
  for (uint64_t value : values) {
    encoder.Add(value);
  }
  std::string encoded;
  encoder.Finish(&encoded);
  return encoded;
}

// 编码后再解码，校验完整无损往返。
void ExpectRoundTrip(const std::vector<uint64_t>& values) {
  const std::string encoded = EncodeValues(values);
  std::vector<uint64_t> decoded;
  const Status status =
      DeltaOfDeltaDecoder::Decode(Slice(encoded), values.size(), &decoded);
  ASSERT_TRUE(status.ok()) << status.ToString();
  EXPECT_EQ(decoded, values);
}

TEST(TsCodecsTest, ZigZagBitTransformRoundTrip) {
  const std::vector<uint64_t> patterns = {
      0, 1, 0x7F, 0x80, kInt64MaxBits, kInt64MinBits, kUint64MaxBits,
      0x0123456789ABCDEFULL, 0xFEDCBA9876543210ULL};
  for (uint64_t bits : patterns) {
    const uint64_t encoded = ZigZagEncodeBits(bits);
    EXPECT_EQ(ZigZagDecodeBits(encoded), bits) << "bits=" << bits;
  }

  EXPECT_EQ(ZigZagEncodeBits(0), 0U);
  EXPECT_EQ(ZigZagEncodeBits(1), 2U);
  EXPECT_EQ(ZigZagEncodeBits(0x7F), 0xFEU);
  EXPECT_EQ(ZigZagEncodeBits(0x80), 0x100U);
  EXPECT_EQ(ZigZagEncodeBits(kInt64MaxBits), 0xFFFFFFFFFFFFFFFEULL);
  EXPECT_EQ(ZigZagEncodeBits(kInt64MinBits), kUint64MaxBits);
  EXPECT_EQ(ZigZagEncodeBits(kUint64MaxBits), 1U);
}

TEST(TsCodecsTest, BitWriterReaderMixedWidths) {
  struct Case {
    uint64_t value;
    int bits;
  };
  const std::vector<Case> cases = {
      {0, 0},
      {1, 1},
      {0, 1},
      {0x7F, 7},
      {0xAB, 8},
      {0x12345678ULL, 31},
      {0xFFFFFFFFULL, 32},
      {0x0123456789ABCDEFULL, 63},
      {0xFEDCBA9876543210ULL, 64},
      {0x5A, 7},
      {0x3C, 8},
  };

  BitWriter writer;
  size_t expected_bits = 0;
  for (const Case& item : cases) {
    ASSERT_TRUE(writer.WriteBits(item.value, item.bits));
    expected_bits += static_cast<size_t>(item.bits);
  }
  EXPECT_EQ(writer.bit_size(), expected_bits);
  writer.Flush();
  ASSERT_EQ(writer.buffer().size(), (expected_bits + 7) / 8);

  BitReader reader(Slice(writer.buffer()));
  EXPECT_EQ(reader.bits_remaining(), writer.buffer().size() * 8);
  for (const Case& item : cases) {
    uint64_t decoded = 0xDEADBEEFULL;
    ASSERT_TRUE(reader.ReadBits(item.bits, &decoded))
        << "bits=" << item.bits;
    uint64_t mask = 0;
    if (item.bits == 64) {
      mask = kUint64MaxBits;
    } else if (item.bits > 0) {
      mask = (uint64_t{1} << item.bits) - 1ULL;
    }
    EXPECT_EQ(decoded, item.value & mask) << "bits=" << item.bits;
  }
  EXPECT_EQ(reader.bits_remaining(), writer.buffer().size() * 8 - expected_bits);
  EXPECT_TRUE(reader.RemainingBitsAreZero());
}

TEST(TsCodecsTest, BitWriterReaderSingleBits) {
  const std::vector<bool> pattern = {true, false, true, true, false,
                                     false, true, false, true};
  BitWriter writer;
  for (bool bit : pattern) {
    writer.WriteBit(bit);
  }
  EXPECT_EQ(writer.bit_size(), pattern.size());
  writer.Flush();

  BitReader reader(Slice(writer.buffer()));
  for (bool expected : pattern) {
    bool actual = !expected;
    ASSERT_TRUE(reader.ReadBit(&actual));
    EXPECT_EQ(actual, expected);
  }
  // 最后一个字节剩余 7 个填充位。
  EXPECT_EQ(reader.bits_remaining(), 7U);
  EXPECT_TRUE(reader.RemainingBitsAreZero());
}

TEST(TsCodecsTest, BitWriterInvalidAndReaderTruncation) {
  BitWriter writer;
  EXPECT_FALSE(writer.WriteBits(0, -1));
  EXPECT_FALSE(writer.WriteBits(0, 65));
  EXPECT_EQ(writer.bit_size(), 0U);
  EXPECT_TRUE(writer.WriteBits(kUint64MaxBits, 0));
  EXPECT_EQ(writer.bit_size(), 0U);
  ASSERT_TRUE(writer.WriteBits(0xF0, 8));
  writer.Flush();
  ASSERT_EQ(writer.buffer().size(), 1U);
  EXPECT_EQ(writer.bit_size(), 8U);

  writer.Reset();
  EXPECT_EQ(writer.bit_size(), 0U);
  EXPECT_TRUE(writer.buffer().empty());

  BitWriter full;
  ASSERT_TRUE(full.WriteBits(0x123456789ABCDEF0ULL, 64));
  full.Flush();
  ASSERT_EQ(full.buffer().size(), 8U);

  BitReader reader(Slice(full.buffer()));
  uint64_t prefix = 0;
  ASSERT_TRUE(reader.ReadBits(60, &prefix));
  EXPECT_EQ(reader.bits_remaining(), 4U);

  // 位不足：返回 false 且不修改输出、不消耗位流。
  uint64_t sentinel = 0xCAFEBABEULL;
  EXPECT_FALSE(reader.ReadBits(5, &sentinel));
  EXPECT_EQ(sentinel, 0xCAFEBABEULL);
  EXPECT_EQ(reader.bits_remaining(), 4U);

  uint64_t tail = 0;
  ASSERT_TRUE(reader.ReadBits(4, &tail));
  EXPECT_EQ(reader.bits_remaining(), 0U);

  // 耗尽后读取失败且不修改输出。
  bool bit = true;
  EXPECT_FALSE(reader.ReadBit(&bit));
  EXPECT_TRUE(bit);
  EXPECT_FALSE(reader.ReadBit(nullptr));
  EXPECT_FALSE(reader.ReadBits(1, nullptr));

  uint64_t untouched = 77;
  EXPECT_FALSE(reader.ReadBits(-1, &untouched));
  EXPECT_FALSE(reader.ReadBits(65, &untouched));
  EXPECT_EQ(untouched, 77U);

  // 0 位读取成功且不消耗位流。
  BitReader zero_reader(Slice(full.buffer()));
  uint64_t zero = 99;
  EXPECT_TRUE(zero_reader.ReadBits(0, &zero));
  EXPECT_EQ(zero, 0U);
  EXPECT_EQ(zero_reader.bits_remaining(), 64U);
}

TEST(TsCodecsTest, BitReaderPaddingChecks) {
  BitWriter writer;
  writer.WriteBit(true);
  writer.WriteBit(false);
  writer.WriteBit(true);
  writer.Flush();
  ASSERT_EQ(writer.buffer().size(), 1U);
  EXPECT_EQ(static_cast<unsigned char>(writer.buffer()[0]), 0xA0U);

  BitReader reader(Slice(writer.buffer()));
  uint64_t bits = 0;
  ASSERT_TRUE(reader.ReadBits(3, &bits));
  EXPECT_EQ(bits, 5U);
  EXPECT_EQ(reader.bits_remaining(), 5U);
  EXPECT_TRUE(reader.RemainingBitsAreZero());

  // 填充位非零。
  const std::string corrupted(1, '\xA1');
  BitReader bad_reader{Slice(corrupted)};
  ASSERT_TRUE(bad_reader.ReadBits(3, &bits));
  EXPECT_FALSE(bad_reader.RemainingBitsAreZero());

  // 后续字节非零。
  BitWriter aligned;
  ASSERT_TRUE(aligned.WriteBits(0xAB, 8));
  aligned.Flush();
  std::string extra = aligned.buffer();
  extra.push_back(static_cast<char>(0x01));
  BitReader extra_reader{Slice(extra)};
  ASSERT_TRUE(extra_reader.ReadBits(8, &bits));
  EXPECT_FALSE(extra_reader.RemainingBitsAreZero());
  EXPECT_TRUE(reader.RemainingBitsAreZero());
  EXPECT_EQ(extra_reader.bits_remaining(), 8U);
}

TEST(TsCodecsTest, BitReaderExactEofAnd64BitTruncation) {
  BitWriter writer;
  ASSERT_TRUE(writer.WriteBits(0x7FULL, 7));
  writer.Flush();
  ASSERT_EQ(writer.buffer().size(), 1U);

  BitReader reader{Slice(writer.buffer())};
  // 仅剩 7 位时读取 64 位失败，且不修改输出、不消耗位流。
  uint64_t sentinel = 0x1122334455667788ULL;
  EXPECT_FALSE(reader.ReadBits(64, &sentinel));
  EXPECT_EQ(sentinel, 0x1122334455667788ULL);
  EXPECT_EQ(reader.bits_remaining(), 8U);

  // 恰好读完最后一个字节后位于 exact EOF，剩余位应为全零。
  uint64_t full = 0;
  ASSERT_TRUE(reader.ReadBits(8, &full));
  EXPECT_EQ(reader.bits_remaining(), 0U);
  EXPECT_TRUE(reader.RemainingBitsAreZero());
  uint64_t untouched = 0;
  EXPECT_FALSE(reader.ReadBits(1, &untouched));
  EXPECT_EQ(untouched, 0U);
  EXPECT_TRUE(reader.RemainingBitsAreZero());
}

TEST(TsCodecsTest, DeltaOfDeltaEmptyAndSmallSequences) {
  DeltaOfDeltaEncoder encoder;
  EXPECT_EQ(encoder.count(), 0U);
  encoder.Finish(nullptr);

  std::string encoded = "junk";
  encoder.Finish(&encoded);
  EXPECT_TRUE(encoded.empty());

  // expected_count == 0 搭配空流：清空 out 并成功。
  std::vector<uint64_t> out = {1, 2, 3};
  Status status = DeltaOfDeltaDecoder::Decode(Slice(""), 0, &out);
  ASSERT_TRUE(status.ok()) << status.ToString();
  EXPECT_TRUE(out.empty());

  // 单元素与双元素。
  ExpectRoundTrip({42});
  ExpectRoundTrip({kUint64MaxBits});
  ExpectRoundTrip({100, 250});
  ExpectRoundTrip({kUint64MaxBits, 0});
  ExpectRoundTrip({0, kUint64MaxBits});

  // count 与 Reset。
  DeltaOfDeltaEncoder counter;
  counter.Add(1);
  counter.Add(2);
  counter.Add(3);
  EXPECT_EQ(counter.count(), 3U);
  counter.Reset();
  EXPECT_EQ(counter.count(), 0U);
  std::string after_reset;
  counter.Finish(&after_reset);
  EXPECT_TRUE(after_reset.empty());
}

TEST(TsCodecsTest, DeltaOfDeltaFinishIdempotent) {
  const std::vector<uint64_t> values = {100, 120, 145, 170, 169};
  DeltaOfDeltaEncoder encoder;
  for (uint64_t value : values) {
    encoder.Add(value);
  }
  std::string first;
  encoder.Finish(&first);
  const size_t count_before = encoder.count();
  std::string second;
  encoder.Finish(&second);
  std::string third = "junk";
  encoder.Finish(&third);
  EXPECT_EQ(first, second);
  EXPECT_EQ(first, third);
  EXPECT_EQ(encoder.count(), count_before);

  std::vector<uint64_t> decoded;
  ASSERT_TRUE(DeltaOfDeltaDecoder::Decode(Slice(first), values.size(), &decoded)
                  .ok());
  EXPECT_EQ(decoded, values);
}

TEST(TsCodecsTest, DeltaOfDeltaRegularAndJitter) {
  // 等间隔时间戳：压缩率应显著优于 8 字节/条。
  std::vector<uint64_t> regular;
  const uint64_t start = 1700000000000000000ULL;
  for (uint64_t i = 0; i < 1000; ++i) {
    regular.push_back(start + i * 1000ULL);
  }
  const std::string encoded_regular = EncodeValues(regular);
  EXPECT_LT(encoded_regular.size() * 4U, regular.size() * sizeof(uint64_t));
  ExpectRoundTrip(regular);

  // 毫秒抖动序列。
  std::mt19937_64 random(20261229ULL);
  std::vector<uint64_t> jitter;
  uint64_t ts = 1000;
  for (size_t i = 0; i < 500; ++i) {
    ts += 990 + (random() % 21);
    jitter.push_back(ts);
  }
  ExpectRoundTrip(jitter);
}

TEST(TsCodecsTest, DeltaOfDeltaNonMonotonicAndExtreme) {
  ExpectRoundTrip({1000, 900, 800, 900, 1000, 0, kUint64MaxBits, 5, 1, 1, 1,
                   0});

  std::vector<uint64_t> alternating;
  for (int i = 0; i < 50; ++i) {
    alternating.push_back((i % 2 == 0) ? 0 : kUint64MaxBits);
  }
  ExpectRoundTrip(alternating);

  std::vector<uint64_t> sign_alternating;
  for (int i = 0; i < 50; ++i) {
    sign_alternating.push_back((i % 2 == 0) ? kInt64MaxBits : kInt64MinBits);
  }
  ExpectRoundTrip(sign_alternating);

  ExpectRoundTrip({0, kUint64MaxBits, kUint64MaxBits, 0, 0, kUint64MaxBits, 1,
                   1});
}

TEST(TsCodecsTest, DeltaOfDeltaBucketBoundaries) {
  struct Case {
    uint64_t zz;
    size_t expected_bytes;
  };
  const std::vector<Case> cases = {
      {0x0ULL, 17},     {0x1ULL, 18},     {0x7FULL, 18},
      {0x80ULL, 18},    {0x1FFFULL, 18},  {0x2000ULL, 19},
      {0x1FFFFULL, 19}, {0x20000ULL, 25},
  };
  for (const Case& item : cases) {
    // 构造前两个值为 0，使第三个值的 dod 恰好等于指定 zz 的逆变换。
    const uint64_t dod = ZigZagDecodeBits(item.zz);
    EXPECT_EQ(ZigZagEncodeBits(dod), item.zz);
    const std::vector<uint64_t> values = {0, 0, dod};
    const std::string encoded = EncodeValues(values);
    EXPECT_EQ(encoded.size(), item.expected_bytes) << "zz=" << item.zz;

    std::vector<uint64_t> decoded;
    const Status status =
        DeltaOfDeltaDecoder::Decode(Slice(encoded), values.size(), &decoded);
    ASSERT_TRUE(status.ok()) << status.ToString();
    EXPECT_EQ(decoded, values);
  }

  // 64 位桶上界：zz == UINT64_MAX 对应 dod == INT64_MIN 位模式。
  const std::vector<uint64_t> extreme = {0, 0, kInt64MinBits};
  const std::string encoded = EncodeValues(extreme);
  EXPECT_EQ(encoded.size(), 25U);
  std::vector<uint64_t> decoded;
  const Status status =
      DeltaOfDeltaDecoder::Decode(Slice(encoded), extreme.size(), &decoded);
  ASSERT_TRUE(status.ok()) << status.ToString();
  EXPECT_EQ(decoded, extreme);
}

TEST(TsCodecsTest, DeltaOfDeltaCorruptionHandling) {
  const std::vector<uint64_t> values = {10, 20, 30, 40, 50};
  const std::string valid = EncodeValues(values);
  ASSERT_EQ(valid.size(), 17U);

  auto expect_corruption = [](Slice input, size_t expected_count) {
    const std::vector<uint64_t> sentinel = {111, 222, 333};
    std::vector<uint64_t> out = sentinel;
    const Status status =
        DeltaOfDeltaDecoder::Decode(input, expected_count, &out);
    EXPECT_FALSE(status.ok());
    EXPECT_EQ(status.code(), Code::kCorruption);
    EXPECT_EQ(out, sentinel);
  };

  // nullptr 输出参数。
  EXPECT_EQ(DeltaOfDeltaDecoder::Decode(Slice(valid), values.size(), nullptr)
                .code(),
            Code::kInvalidArgument);

  // 空流搭配 expected_count > 0。
  expect_corruption(Slice(""), values.size());

  // 截断流（尾部截断、明显长度不足）。
  expect_corruption(Slice(valid.data(), valid.size() - 1), values.size());
  expect_corruption(Slice(valid.data(), 8), 2);
  expect_corruption(Slice(valid.data(), 15), 2);

  // expected_count == 0 搭配非空流。
  expect_corruption(Slice(valid), 0);

  // 非零填充位：有效流共 131 位，最后字节有 5 个填充位。
  {
    std::string corrupted = valid;
    corrupted.back() = static_cast<char>(
        static_cast<unsigned char>(corrupted.back()) | 0x01U);
    expect_corruption(Slice(corrupted), values.size());
  }

  // 多余尾字节（零字节与非零字节）。
  {
    std::string trailing = valid;
    trailing.push_back('\0');
    expect_corruption(Slice(trailing), values.size());
  }
  {
    std::string single = EncodeValues({7});
    ASSERT_EQ(single.size(), 8U);
    single.push_back(static_cast<char>(0x00));
    expect_corruption(Slice(single), 1);
  }

  // 前缀 1111 但缺少后续 64 位。
  {
    std::string truncated_bucket(17, '\0');
    truncated_bucket[16] = static_cast<char>(0xF0);
    expect_corruption(Slice(truncated_bucket), 3);
  }

  // expected_count == 3 但只有恰好 16 字节（缺少第 3 个元素所需比特）。
  {
    std::string exact16(16, '\0');
    expect_corruption(Slice(exact16), 3);
  }

  // 恶意超大 expected_count 搭配小缓冲区，应快速判定截断而非分配内存。
  {
    const std::string small(16, '\0');
    expect_corruption(Slice(small), std::numeric_limits<size_t>::max());
    expect_corruption(Slice(small), size_t{1} << 60);
  }
}

// 通过 memcpy 获取 double 的精确位模式，避免浮点比较与 UB。
uint64_t DoubleBits(double value) {
  uint64_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  return bits;
}

// 使用 GorillaDoubleEncoder 编码任意位模式序列。
std::string EncodeGorillaBits(const std::vector<uint64_t>& values) {
  GorillaDoubleEncoder encoder;
  for (uint64_t bits : values) {
    encoder.AddBits(bits);
  }
  std::string encoded;
  encoder.Finish(&encoded);
  return encoded;
}

// 编码 double 序列并逐比特校验解码结果。
void ExpectGorillaRoundTrip(const std::vector<double>& values) {
  GorillaDoubleEncoder encoder;
  for (double value : values) {
    encoder.Add(value);
  }
  std::string encoded;
  encoder.Finish(&encoded);

  std::vector<double> decoded;
  const Status status = GorillaDoubleDecoder::Decode(
      Slice(encoded), values.size(), &decoded);
  ASSERT_TRUE(status.ok()) << status.ToString();
  ASSERT_EQ(decoded.size(), values.size());
  for (size_t i = 0; i < values.size(); ++i) {
    EXPECT_EQ(DoubleBits(decoded[i]), DoubleBits(values[i])) << "i=" << i;
  }

  std::vector<uint64_t> decoded_bits;
  const Status bits_status = GorillaDoubleDecoder::DecodeBits(
      Slice(encoded), values.size(), &decoded_bits);
  ASSERT_TRUE(bits_status.ok()) << bits_status.ToString();
  ASSERT_EQ(decoded_bits.size(), values.size());
  for (size_t i = 0; i < values.size(); ++i) {
    EXPECT_EQ(decoded_bits[i], DoubleBits(values[i])) << "i=" << i;
  }
}

TEST(TsCodecsTest, GorillaDoubleEmptyAndSmall) {
  GorillaDoubleEncoder encoder;
  EXPECT_EQ(encoder.count(), 0U);
  encoder.Finish(nullptr);

  std::string encoded = "junk";
  encoder.Finish(&encoded);
  EXPECT_TRUE(encoded.empty());

  // expected_count == 0 且空流：清空 out 并成功。
  std::vector<double> out = {1.0, 2.0};
  Status status = GorillaDoubleDecoder::Decode(Slice(""), 0, &out);
  ASSERT_TRUE(status.ok()) << status.ToString();
  EXPECT_TRUE(out.empty());

  std::vector<uint64_t> out_bits = {7, 8};
  status = GorillaDoubleDecoder::DecodeBits(Slice(""), 0, &out_bits);
  ASSERT_TRUE(status.ok()) << status.ToString();
  EXPECT_TRUE(out_bits.empty());

  // 单元素与双元素往返。
  ExpectGorillaRoundTrip({});
  ExpectGorillaRoundTrip({0.0});
  ExpectGorillaRoundTrip({42.75});
  ExpectGorillaRoundTrip({1.5, -2.25});
  ExpectGorillaRoundTrip({-2.25, 1.5});

  // Finish 幂等与 Reset。
  GorillaDoubleEncoder counter;
  counter.Add(1.0);
  counter.Add(2.0);
  counter.Add(3.0);
  EXPECT_EQ(counter.count(), 3U);
  std::string first;
  counter.Finish(&first);
  std::string second;
  counter.Finish(&second);
  EXPECT_EQ(first, second);
  EXPECT_EQ(counter.count(), 3U);
  counter.Reset();
  EXPECT_EQ(counter.count(), 0U);
  std::string after_reset = "junk";
  counter.Finish(&after_reset);
  EXPECT_TRUE(after_reset.empty());
}

TEST(TsCodecsTest, GorillaDoubleZeroSignAlternation) {
  // +0.0 与 -0.0 交替：必须逐比特保留符号位。
  std::vector<uint64_t> patterns;
  std::vector<double> values;
  const double positive_zero = 0.0;
  const double negative_zero = -0.0;
  ASSERT_NE(DoubleBits(positive_zero), DoubleBits(negative_zero));
  for (int i = 0; i < 200; ++i) {
    const bool negative = (i % 2) != 0;
    patterns.push_back(negative ? 0x8000000000000000ULL : 0x0000000000000000ULL);
    values.push_back(negative ? negative_zero : positive_zero);
  }
  ExpectGorillaRoundTrip(values);

  const std::string encoded = EncodeGorillaBits(patterns);
  std::vector<uint64_t> decoded;
  ASSERT_TRUE(GorillaDoubleDecoder::DecodeBits(Slice(encoded), patterns.size(),
                                               &decoded)
                  .ok());
  EXPECT_EQ(decoded, patterns);
  for (size_t i = 0; i < decoded.size(); ++i) {
    const uint64_t sign = decoded[i] >> 63;
    EXPECT_EQ(sign, static_cast<uint64_t>(i % 2)) << "i=" << i;
  }
  // 交替符号流压缩比应显著优于 8B/条。
  EXPECT_LT(encoded.size() * 4U, patterns.size() * sizeof(uint64_t));
}

TEST(TsCodecsTest, GorillaDoubleNaNAndSpecialBitPatterns) {
  const std::vector<uint64_t> patterns = {
      0x7FF8000000000000ULL,  // quiet NaN
      0x7FF0000000000001ULL,  // signaling NaN
      0x7FF8DEADBEEF1234ULL,  // 自定义 payload NaN
      0xFFF8000000000000ULL,  // 负 quiet NaN
      0xFFF0000000000001ULL,  // 负 signaling NaN
      0x7FF0000000000000ULL,  // +Inf
      0xFFF0000000000000ULL,  // -Inf
      0x0000000000000001ULL,  // 最小 subnormal
      0x000FFFFFFFFFFFFFULL,  // 最大 subnormal
      0x800FFFFFFFFFFFFFULL,  // 负最大 subnormal
      0x0000000000000000ULL,  // +0.0
      0x8000000000000000ULL,  // -0.0
      0x7FEFFFFFFFFFFFFFULL,  // DBL_MAX
      0xFFEFFFFFFFFFFFFFULL,  // -DBL_MAX
      0x3FF0000000000000ULL,  // 1.0
  };
  std::vector<double> values;
  for (uint64_t bits : patterns) {
    double value = 0.0;
    std::memcpy(&value, &bits, sizeof(value));
    values.push_back(value);
  }
  ExpectGorillaRoundTrip(values);

  // 逐位模式单独往返，确保任意 NaN payload 无损。
  for (uint64_t bits : patterns) {
    const std::string encoded = EncodeGorillaBits({bits});
    std::vector<uint64_t> decoded;
    ASSERT_TRUE(GorillaDoubleDecoder::DecodeBits(Slice(encoded), 1, &decoded)
                    .ok());
    ASSERT_EQ(decoded.size(), 1U);
    EXPECT_EQ(decoded[0], bits);
  }
}

TEST(TsCodecsTest, GorillaDoubleCompressionRepeatedAndJitter) {
  // 大量重复价格：编码体积应远小于原始 8B/条。
  std::vector<double> repeated(4000, 100.25);
  GorillaDoubleEncoder encoder;
  for (double value : repeated) {
    encoder.Add(value);
  }
  std::string encoded;
  encoder.Finish(&encoded);
  EXPECT_LT(encoded.size() * 8U, repeated.size() * sizeof(uint64_t));
  ExpectGorillaRoundTrip(repeated);

  // 微幅波动价格序列：十进制 0.0001 在二进制下尾数几乎全翻转，
  // 压缩后仅略小于原始大小，这里只断言严格变小。
  std::vector<double> jitter;
  jitter.reserve(2000);
  for (int i = 0; i < 2000; ++i) {
    const int offset = (i % 7) - 3;
    jitter.push_back(100.0 + static_cast<double>(offset) * 0.0001);
  }
  GorillaDoubleEncoder jitter_encoder;
  for (double value : jitter) {
    jitter_encoder.Add(value);
  }
  std::string jitter_encoded;
  jitter_encoder.Finish(&jitter_encoded);
  EXPECT_LT(jitter_encoded.size(), jitter.size() * sizeof(uint64_t));
  ExpectGorillaRoundTrip(jitter);

  // 二进精确步长抖动序列：0.25 可精确表示，XOR 有效位很少，压缩率应优于 2x。
  std::vector<double> dyadic;
  dyadic.reserve(2000);
  for (int i = 0; i < 2000; ++i) {
    const int offset = (i % 7) - 3;
    dyadic.push_back(100.0 + static_cast<double>(offset) * 0.25);
  }
  GorillaDoubleEncoder dyadic_encoder;
  for (double value : dyadic) {
    dyadic_encoder.Add(value);
  }
  std::string dyadic_encoded;
  dyadic_encoder.Finish(&dyadic_encoded);
  EXPECT_LT(dyadic_encoded.size() * 2U, dyadic.size() * sizeof(uint64_t));
  ExpectGorillaRoundTrip(dyadic);
}

TEST(TsCodecsTest, GorillaDoubleWindowReuseAndClampPaths) {
  // 窗口复用路径：第二个值建立窗口，第三个值完全落在同一窗口内。
  {
    const std::vector<uint64_t> values = {
        0x0000000000000000ULL,
        0x0F000000000000F0ULL,  // leading=4, trailing=4
        0x0E000000000000E0ULL,  // 与上一值异或仍落在 [4, 60] 窗口内
    };
    const std::string encoded = EncodeGorillaBits(values);
    std::vector<uint64_t> decoded;
    ASSERT_TRUE(GorillaDoubleDecoder::DecodeBits(Slice(encoded), values.size(),
                                                 &decoded)
                    .ok());
    EXPECT_EQ(decoded, values);
  }

  // leading > 31 钳制路径：xor == 1，raw_leading=63 -> clamped_leading=31。
  {
    const std::vector<uint64_t> values = {0x0000000000000000ULL,
                                          0x0000000000000001ULL,
                                          0x0000000000000000ULL,
                                          0x0000000000000001ULL};
    const std::string encoded = EncodeGorillaBits(values);
    std::vector<uint64_t> decoded;
    ASSERT_TRUE(GorillaDoubleDecoder::DecodeBits(Slice(encoded), values.size(),
                                                 &decoded)
                    .ok());
    EXPECT_EQ(decoded, values);
  }

  // meaningful_len == 64 路径：异或值最高位与最低位均非零。
  {
    const std::vector<uint64_t> values = {
        0x0000000000000000ULL,
        0x8000000000000001ULL,
        0x0000000000000000ULL,
        0x8000000000000001ULL,
    };
    const std::string encoded = EncodeGorillaBits(values);
    std::vector<uint64_t> decoded;
    ASSERT_TRUE(GorillaDoubleDecoder::DecodeBits(Slice(encoded), values.size(),
                                                 &decoded)
                    .ok());
    EXPECT_EQ(decoded, values);
  }

  // 同窗口内复用后再切换到新窗口。
  {
    const std::vector<uint64_t> values = {
        0x123456789ABCDEF0ULL,
        0x123456789ABCDEF1ULL,
        0x123456789ABCDEF3ULL,
        0x0000000000000000ULL,
        0xFFFFFFFFFFFFFFFFULL,
        0x0000000000000001ULL,
    };
    const std::string encoded = EncodeGorillaBits(values);
    std::vector<uint64_t> decoded;
    ASSERT_TRUE(GorillaDoubleDecoder::DecodeBits(Slice(encoded), values.size(),
                                                 &decoded)
                    .ok());
    EXPECT_EQ(decoded, values);
  }
}

TEST(TsCodecsTest, GorillaDoubleDecodeCorruption) {
  auto expect_corruption_bits = [](Slice input, size_t expected_count) {
    const std::vector<uint64_t> sentinel = {0x1111111111111111ULL,
                                            0x2222222222222222ULL};
    std::vector<uint64_t> out = sentinel;
    const Status status =
        GorillaDoubleDecoder::DecodeBits(input, expected_count, &out);
    EXPECT_FALSE(status.ok());
    EXPECT_EQ(status.code(), Code::kCorruption);
    EXPECT_EQ(out, sentinel);
  };
  auto expect_corruption_double = [](Slice input, size_t expected_count) {
    const std::vector<uint64_t> sentinel_bits = {0x1111111111111111ULL,
                                                 0x2222222222222222ULL};
    std::vector<double> out;
    for (uint64_t bits : sentinel_bits) {
      double value = 0.0;
      std::memcpy(&value, &bits, sizeof(value));
      out.push_back(value);
    }
    const Status status =
        GorillaDoubleDecoder::Decode(input, expected_count, &out);
    EXPECT_FALSE(status.ok());
    EXPECT_EQ(status.code(), Code::kCorruption);
    ASSERT_EQ(out.size(), sentinel_bits.size());
    for (size_t i = 0; i < out.size(); ++i) {
      EXPECT_EQ(DoubleBits(out[i]), sentinel_bits[i]);
    }
  };

  // nullptr 输出参数。
  EXPECT_EQ(GorillaDoubleDecoder::DecodeBits(Slice(""), 0, nullptr).code(),
            Code::kInvalidArgument);
  EXPECT_EQ(GorillaDoubleDecoder::Decode(Slice(""), 0, nullptr).code(),
            Code::kInvalidArgument);

  // expected_count == 0 搭配非空流。
  {
    const std::string non_empty(8, '\0');
    expect_corruption_bits(Slice(non_empty), 0);
  }

  // 空流搭配 expected_count > 0。
  expect_corruption_bits(Slice(""), 1);
  expect_corruption_bits(Slice(""), 2);

  // 字节下界截断：count==1 需 8B；count>=2 需 8B + ceil((count-1)/8)。
  {
    const std::string seven(7, '\0');
    expect_corruption_bits(Slice(seven), 1);
    const std::string eight(8, '\0');
    expect_corruption_bits(Slice(eight), 2);
  }

  // 损坏流 1：控制位 10 但没有前序窗口（首个值后紧跟 "10"）。
  {
    std::string corrupted(9, '\0');
    corrupted[8] = static_cast<char>(0x80);
    expect_corruption_bits(Slice(corrupted), 2);
    expect_corruption_double(Slice(corrupted), 2);
  }

  // 损坏流 2：leading=31 且 meaningful_len=64，leading+meaningful > 64。
  {
    std::string corrupted(10, '\0');
    corrupted[8] = static_cast<char>(0xFF);
    corrupted[9] = static_cast<char>(0xF8);
    expect_corruption_bits(Slice(corrupted), 2);
    expect_corruption_double(Slice(corrupted), 2);
  }

  // 损坏流 2b：leading=1 且 meaningful_len=64（1 + 64 = 65 > 64）。
  {
    std::string corrupted(10, '\0');
    corrupted[8] = static_cast<char>(0xC3);
    corrupted[9] = static_cast<char>(0xF8);
    expect_corruption_bits(Slice(corrupted), 2);
    expect_corruption_double(Slice(corrupted), 2);
  }

  // 损坏流 3：新窗口头部不完整（控制位 11 后位数不足）。
  {
    std::string corrupted(9, '\0');
    corrupted[8] = static_cast<char>(0xC0);
    expect_corruption_bits(Slice(corrupted), 2);
  }

  // 损坏流 4：合法流尾部被截断一个字节。
  {
    const std::vector<uint64_t> values = {
        0x3FF8000000000000ULL,  // 1.5
        0x4004000000000000ULL,  // 2.5
    };
    std::string valid = EncodeGorillaBits(values);
    ASSERT_GT(valid.size(), 1U);
    std::string truncated = valid.substr(0, valid.size() - 1);
    expect_corruption_bits(Slice(truncated), values.size());
    expect_corruption_double(Slice(truncated), values.size());
  }

  // 损坏流 5：非零填充位。
  {
    std::string corrupted = EncodeGorillaBits(
        {0x3FF0000000000000ULL, 0x3FF0000000000000ULL});
    ASSERT_EQ(corrupted.size(), 9U);
    corrupted[8] = static_cast<char>(0x01);
    expect_corruption_bits(Slice(corrupted), 2);
    expect_corruption_double(Slice(corrupted), 2);
  }

  // 损坏流 6：多余尾字节（即使全为零也不允许）。
  {
    std::string valid = EncodeGorillaBits(
        {0x3FF8000000000000ULL, 0x4004000000000000ULL});
    valid.push_back('\0');
    expect_corruption_bits(Slice(valid), 2);
  }

  // 恶意超大 expected_count 搭配小缓冲区，应快速判定截断而非分配内存。
  {
    const std::string small(9, '\0');
    expect_corruption_bits(Slice(small), std::numeric_limits<size_t>::max());
    expect_corruption_bits(Slice(small), size_t{1} << 60);
  }
}

TEST(TsCodecsTest, GorillaInt64RoundTrip) {
  auto encode = [](const std::vector<int64_t>& values) {
    GorillaInt64Encoder encoder;
    for (int64_t value : values) {
      encoder.Add(value);
    }
    std::string encoded;
    encoder.Finish(&encoded);
    return encoded;
  };
  auto expect_round_trip = [](const std::vector<int64_t>& values) {
    GorillaInt64Encoder encoder;
    for (int64_t value : values) {
      encoder.Add(value);
    }
    std::string encoded;
    encoder.Finish(&encoded);
    std::vector<int64_t> decoded;
    const Status status =
        GorillaInt64Decoder::Decode(Slice(encoded), values.size(), &decoded);
    ASSERT_TRUE(status.ok()) << status.ToString();
    EXPECT_EQ(decoded, values);
  };

  // 空与单元素。
  {
    GorillaInt64Encoder encoder;
    EXPECT_EQ(encoder.count(), 0U);
    encoder.Finish(nullptr);
    std::string encoded = "junk";
    encoder.Finish(&encoded);
    EXPECT_TRUE(encoded.empty());

    std::vector<int64_t> out = {1, 2, 3};
    Status status = GorillaInt64Decoder::Decode(Slice(""), 0, &out);
    ASSERT_TRUE(status.ok()) << status.ToString();
    EXPECT_TRUE(out.empty());
  }
  expect_round_trip({});
  expect_round_trip({0});
  expect_round_trip({-1});
  expect_round_trip({std::numeric_limits<int64_t>::min()});
  expect_round_trip({std::numeric_limits<int64_t>::max()});
  expect_round_trip({123456789});
  expect_round_trip({-123456789, 987654321});

  // INT64_MIN 与 INT64_MAX 交替。
  {
    std::vector<int64_t> alternating;
    for (int i = 0; i < 100; ++i) {
      alternating.push_back(
          (i % 2 == 0) ? std::numeric_limits<int64_t>::min()
                       : std::numeric_limits<int64_t>::max());
    }
    expect_round_trip(alternating);
  }

  // 重复定点成交量：应显著压缩。
  {
    std::vector<int64_t> volumes(1000, 500);
    const std::string encoded = encode(volumes);
    EXPECT_LT(encoded.size() * 4U, volumes.size() * sizeof(int64_t));
    expect_round_trip(volumes);
  }

  // 微幅抖动价格。
  {
    std::vector<int64_t> prices;
    std::mt19937_64 random(20261229ULL);
    int64_t price = 1000000;
    for (size_t i = 0; i < 1000; ++i) {
      price += static_cast<int64_t>(random() % 21) - 10;
      prices.push_back(price);
    }
    const std::string encoded = encode(prices);
    EXPECT_LT(encoded.size() * 2U, prices.size() * sizeof(int64_t));
    expect_round_trip(prices);
  }

  // count / Reset / 幂等 Finish 与错误处理。
  {
    GorillaInt64Encoder encoder;
    encoder.Add(10);
    encoder.Add(20);
    EXPECT_EQ(encoder.count(), 2U);
    std::string first;
    encoder.Finish(&first);
    std::string second;
    encoder.Finish(&second);
    EXPECT_EQ(first, second);
    encoder.Reset();
    EXPECT_EQ(encoder.count(), 0U);

    EXPECT_EQ(GorillaInt64Decoder::Decode(Slice(""), 0, nullptr).code(),
              Code::kInvalidArgument);

    const std::vector<int64_t> sentinel = {11, 22};
    std::vector<int64_t> out = sentinel;
    const Status status = GorillaInt64Decoder::Decode(Slice("junk"), 3, &out);
    EXPECT_FALSE(status.ok());
    EXPECT_EQ(status.code(), Code::kCorruption);
    EXPECT_EQ(out, sentinel);
  }
}

}  // namespace
}  // namespace raftkv
