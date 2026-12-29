#include "raftkv/common/crc32.h"
#include "raftkv/storage/block_codec.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <random>
#include <string>

namespace raftkv {
namespace {

// kNone 测试替身：直接拷贝字节，模拟无压缩编解码器。
class NoneCodec final : public BlockCodec {
 public:
  BlockCompressionType type() const override {
    return BlockCompressionType::kNone;
  }

  Status Compress(Slice input, std::string* output) const override {
    if (output == nullptr) {
      return Status::InvalidArgument("output is null");
    }
    output->assign(input.data(), input.size());
    return Status::OK();
  }

  Status Decompress(Slice input,
                    size_t expected_uncompressed_size,
                    std::string* output) const override {
    if (output == nullptr) {
      return Status::InvalidArgument("output is null");
    }
    if (input.size() != expected_uncompressed_size) {
      return Status::Corruption("unexpected uncompressed size");
    }
    output->assign(input.data(), input.size());
    return Status::OK();
  }
};

TEST(Crc32cTest, LegacyCrc32Vectors) {
  EXPECT_EQ(Crc32("123456789", 9), 0xCBF43926U);
  EXPECT_EQ(Crc32("", 0), 0U);
  EXPECT_EQ(Crc32(Slice("123456789")), 0xCBF43926U);
  EXPECT_EQ(Crc32(Slice()), 0U);
}

TEST(Crc32cTest, StandardVectors) {
  EXPECT_EQ(Crc32c("123456789", 9), 0xE3069283U);
  EXPECT_EQ(Crc32c("", 0), 0U);
  EXPECT_EQ(Crc32c(nullptr, 0), 0U);
  EXPECT_EQ(Crc32c(Slice("123456789")), 0xE3069283U);
  EXPECT_EQ(Crc32c(Slice()), 0U);
}

TEST(Crc32cTest, ExtendStreamingMatchesWhole) {
  const std::string payload =
      "The quick brown fox jumps over the lazy dog, CRC-32C streaming check.";
  const uint32_t expected = Crc32c(payload.data(), payload.size());

  // 固定分段大小：1、3、7、8 字节。
  for (size_t chunk : {size_t{1}, size_t{3}, size_t{7}, size_t{8}}) {
    uint32_t crc = 0;
    for (size_t offset = 0; offset < payload.size(); offset += chunk) {
      const size_t len = std::min(chunk, payload.size() - offset);
      crc = Crc32cExtend(crc, payload.data() + offset, len);
    }
    EXPECT_EQ(crc, expected) << "chunk=" << chunk;
  }

  // 非对齐起始指针：在缓冲区偏移 3 字节处开始计算。
  const std::string padded = std::string(3, '\0') + payload;
  uint32_t unaligned = 0;
  unaligned = Crc32cExtend(unaligned, padded.data() + 3, payload.size());
  EXPECT_EQ(unaligned, expected);

  // 随机分段。
  std::mt19937 rng(20261229U);
  std::uniform_int_distribution<size_t> dist(1, 17);
  uint32_t random_crc = 0;
  size_t offset = 0;
  while (offset < payload.size()) {
    const size_t len = std::min(dist(rng), payload.size() - offset);
    random_crc =
        Crc32cExtend(random_crc, Slice(payload.data() + offset, len));
    offset += len;
  }
  EXPECT_EQ(random_crc, expected);
}

TEST(Crc32cTest, HighBitBytesMatchReference) {
  // 逐位参考实现，验证高位字节（0x80..0xFF）不会因 char 符号扩展而算错。
  auto reference_crc32c = [](const std::string& data) {
    uint32_t crc = 0xFFFFFFFFU;
    for (unsigned char byte : data) {
      crc ^= byte;
      for (int bit = 0; bit < 8; ++bit) {
        crc = (crc & 1U) != 0 ? (crc >> 1U) ^ 0x82F63B78U : (crc >> 1U);
      }
    }
    return crc ^ 0xFFFFFFFFU;
  };

  std::string payload;
  for (int value = 0x80; value <= 0xFF; ++value) {
    payload.push_back(static_cast<char>(value));
  }

  const uint32_t expected = reference_crc32c(payload);
  EXPECT_EQ(Crc32c(payload.data(), payload.size()), expected);

  for (size_t chunk : {size_t{1}, size_t{5}, size_t{9}}) {
    uint32_t crc = 0;
    for (size_t offset = 0; offset < payload.size(); offset += chunk) {
      const size_t len = std::min(chunk, payload.size() - offset);
      crc = Crc32cExtend(crc, payload.data() + offset, len);
    }
    EXPECT_EQ(crc, expected) << "chunk=" << chunk;
  }
}

TEST(Crc32cTest, ExtendEmptyKeepsInitCrc) {
  const uint32_t init = Crc32c("seed", 4);
  EXPECT_EQ(Crc32cExtend(init, nullptr, 0), init);
  EXPECT_EQ(Crc32cExtend(init, Slice()), init);
}

TEST(Crc32cTest, DiffersFromLegacyCrc32) {
  const std::string payload = "123456789";
  EXPECT_NE(Crc32c(payload.data(), payload.size()),
            Crc32(payload.data(), payload.size()));
}

TEST(BlockCodecTest, CompressionTypeHelpers) {
  EXPECT_TRUE(IsValidBlockCompressionType(0));
  EXPECT_TRUE(IsValidBlockCompressionType(1));
  EXPECT_TRUE(IsValidBlockCompressionType(2));
  EXPECT_FALSE(IsValidBlockCompressionType(3));
  EXPECT_FALSE(IsValidBlockCompressionType(255));

  EXPECT_STREQ(BlockCompressionTypeName(BlockCompressionType::kNone), "None");
  EXPECT_STREQ(BlockCompressionTypeName(BlockCompressionType::kMiniLz4),
               "MiniLz4");
  EXPECT_STREQ(BlockCompressionTypeName(BlockCompressionType::kTsColumnar),
               "TsColumnar");
}

TEST(BlockCodecTest, NoneCodecRoundTrip) {
  NoneCodec codec;
  EXPECT_EQ(codec.type(), BlockCompressionType::kNone);

  const std::string input = "hello block codec";
  std::string compressed;
  ASSERT_TRUE(codec.Compress(Slice(input), &compressed).ok());
  EXPECT_EQ(compressed, input);

  std::string decompressed;
  ASSERT_TRUE(
      codec.Decompress(Slice(compressed), input.size(), &decompressed).ok());
  EXPECT_EQ(decompressed, input);

  EXPECT_FALSE(codec.Decompress(Slice(compressed), input.size() + 1,
                                &decompressed).ok());
}

}  // namespace
}  // namespace raftkv
