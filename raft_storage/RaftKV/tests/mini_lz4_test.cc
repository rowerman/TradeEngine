#include "raftkv/common/mini_lz4.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <random>
#include <string>

namespace raftkv {
namespace {

// 用给定字节序列构造二进制字符串。
std::string Bytes(std::initializer_list<unsigned int> bytes) {
  std::string out;
  for (unsigned int byte : bytes) {
    out.push_back(static_cast<char>(byte & 0xFFU));
  }
  return out;
}

// 将 pattern 循环扩展到 total 字节。
std::string RepeatPattern(const std::string& pattern, size_t total) {
  std::string out;
  out.reserve(total);
  for (size_t i = 0; i < total; ++i) {
    out.push_back(pattern[i % pattern.size()]);
  }
  return out;
}

// 构造在 0 与 gap 位置出现相同 4 字节标记块的随机数据。
std::string BuildGapData(size_t gap) {
  std::mt19937 rng(static_cast<unsigned int>(gap));
  std::string data(gap + 64, '\0');
  for (char& c : data) {
    c = static_cast<char>(rng() & 0xFFU);
  }
  const char marker[4] = {'A', 'B', 'C', 'D'};
  std::memcpy(&data[0], marker, sizeof(marker));
  std::memcpy(&data[gap], marker, sizeof(marker));
  return data;
}

// 压缩并断言成功。
std::string CompressOk(Slice input) {
  std::string out;
  Status status = MiniLz4Compress(input, &out);
  EXPECT_TRUE(status.ok()) << status.ToString();
  return out;
}

// 校验压缩/解压往返无损，以及 CompressOrNone 的回退语义。
void ExpectRoundTrip(const std::string& data) {
  const std::string compressed = CompressOk(Slice(data));
  std::string restored;
  Status status =
      MiniLz4Decompress(Slice(compressed), data.size(), &restored);
  ASSERT_TRUE(status.ok()) << status.ToString() << " size=" << data.size();
  EXPECT_EQ(restored, data);
  for (size_t i = 0; i < data.size(); ++i) {
    ASSERT_EQ(restored[i], data[i]) << "index=" << i;
  }

  std::string out = "sentinel";
  bool is_compressed = true;
  status = MiniLz4CompressOrNone(Slice(data), &out, &is_compressed);
  ASSERT_TRUE(status.ok()) << status.ToString();
  if (is_compressed) {
    EXPECT_LT(out.size(), data.size());
    std::string decompressed;
    status = MiniLz4Decompress(Slice(out), data.size(), &decompressed);
    ASSERT_TRUE(status.ok()) << status.ToString();
    EXPECT_EQ(decompressed, data);
  } else {
    EXPECT_EQ(out, data);
  }
}

// 断言解压返回 Corruption 且不修改 output 原值。
void ExpectCorruption(Slice input, size_t expected_uncompressed_size) {
  std::string output = "sentinel";
  Status status =
      MiniLz4Decompress(input, expected_uncompressed_size, &output);
  EXPECT_EQ(status.code(), Code::kCorruption) << status.ToString();
  EXPECT_EQ(output, "sentinel");
}

TEST(MiniLz4Test, RoundTripBoundarySizes) {
  ExpectRoundTrip(std::string());
  ExpectRoundTrip(std::string("a"));
  ExpectRoundTrip(std::string("abc"));
  ExpectRoundTrip(std::string("abcd"));
  ExpectRoundTrip(std::string(12, 'q'));
  ExpectRoundTrip(std::string(13, 'q'));
  ExpectRoundTrip(std::string(14, 'q'));
  ExpectRoundTrip(std::string(15, 'q'));
  ExpectRoundTrip(std::string(16, 'q'));

  std::mt19937 rng(42);
  std::string random_270(270, '\0');
  for (char& c : random_270) {
    c = static_cast<char>(rng() & 0xFFU);
  }
  ExpectRoundTrip(random_270);

  ExpectRoundTrip(std::string(64 * 1024, 'z'));
  ExpectRoundTrip(RepeatPattern("abc", 64 * 1024));
  ExpectRoundTrip(RepeatPattern("0123456789abcdef", 64 * 1024));

  // 空视图（data 为空指针）往返。
  const Slice null_empty(nullptr, 0);
  const std::string empty_compressed = CompressOk(null_empty);
  EXPECT_TRUE(empty_compressed.empty());
  std::string restored = "sentinel";
  ASSERT_TRUE(MiniLz4Decompress(null_empty, 0, &restored).ok());
  EXPECT_TRUE(restored.empty());
}

TEST(MiniLz4Test, LargeOffsetMatchBoundary) {
  // 间距恰好 65535：LZ4 允许的最大 offset，可匹配并往返无损。
  ExpectRoundTrip(BuildGapData(65535));
  // 间距 65536：超出最大 offset，不得越界引用，仍应无损往返。
  ExpectRoundTrip(BuildGapData(65536));
}

TEST(MiniLz4Test, HighRepetitionCompressesWell) {
  std::string text;
  for (int i = 0; i < 2048; ++i) {
    text += "raftkv mini lz4 block compression repeated line\n";
  }
  const std::string compressed = CompressOk(Slice(text));
  ASSERT_LT(compressed.size(), text.size() / 4);

  std::string decompressed;
  ASSERT_TRUE(
      MiniLz4Decompress(Slice(compressed), text.size(), &decompressed).ok());
  ASSERT_EQ(decompressed.size(), text.size());
  for (size_t i = 0; i < text.size(); ++i) {
    ASSERT_EQ(decompressed[i], text[i]) << "index=" << i;
  }
}

TEST(MiniLz4Test, RandomDataFallsBackToNone) {
  std::mt19937 rng(2026);
  std::string raw(8192, '\0');
  for (char& c : raw) {
    c = static_cast<char>(rng() & 0xFFU);
  }
  std::string output = "sentinel";
  bool compressed = true;
  Status status = MiniLz4CompressOrNone(Slice(raw), &output, &compressed);
  ASSERT_TRUE(status.ok()) << status.ToString();
  EXPECT_FALSE(compressed);
  EXPECT_EQ(output, raw);
}

TEST(MiniLz4Test, HandcraftedStreamsDecodeCorrectly) {
  // 单字面量 + 4 字节重叠匹配 + 末尾字面量。
  std::string out;
  ASSERT_TRUE(MiniLz4Decompress(
                  Slice(Bytes({0x10, 'a', 0x01, 0x00, 0x10, 'b'})), 6, &out)
                  .ok());
  EXPECT_EQ(out, "aaaaab");

  // 300 字节字面量触发 15 + 255 + 30 的扩展长度。
  std::string payload(300, '\0');
  for (size_t i = 0; i < payload.size(); ++i) {
    payload[i] = static_cast<char>('A' + (i % 26));
  }
  std::string literal_stream = Bytes({0xF0, 255, 30});
  literal_stream += payload;
  ASSERT_TRUE(MiniLz4Decompress(Slice(literal_stream), payload.size(), &out)
                  .ok());
  EXPECT_EQ(out, payload);

  // 匹配长度 294 触发 15 + 255 + 20 的扩展长度及重叠拷贝。
  std::string match_stream =
      Bytes({0x1F, 'a', 0x01, 0x00, 255, 20, 0x50, 'a', 'a', 'a', 'a', 'a'});
  ASSERT_TRUE(MiniLz4Decompress(Slice(match_stream), 300, &out).ok());
  EXPECT_EQ(out, std::string(300, 'a'));
}

TEST(MiniLz4Test, CorruptStreamsRejected) {
  const std::string data = RepeatPattern("abcdef", 512);
  const std::string compressed = CompressOk(Slice(data));
  ASSERT_GT(compressed.size(), 4U);

  // 截断流。
  for (size_t cut = 1; cut <= 3; ++cut) {
    ExpectCorruption(Slice(compressed.substr(0, compressed.size() - cut)),
                     data.size());
  }
  ExpectCorruption(Slice(compressed.substr(0, compressed.size() / 2)),
                   data.size());

  // offset == 0。
  ExpectCorruption(Slice(Bytes({0x10, 'a', 0x00, 0x00})), 5);
  // offset > decoded.size()。
  ExpectCorruption(Slice(Bytes({0x10, 'a', 0x02, 0x00})), 5);
  // 字面量长度扩展超大。
  ExpectCorruption(Slice(Bytes({0xF0, 0xFF, 0xFF, 0xFF, 0xFF})), 64);
  // 匹配长度扩展超大。
  ExpectCorruption(Slice(Bytes({0x1F, 'a', 0x01, 0x00, 0xFF, 0xFF})), 32);
  // 多余尾字节。
  ExpectCorruption(Slice(compressed + Bytes({0x00})), data.size());
  // 单比特翻转：offset 高位被置位导致越界。
  ExpectCorruption(Slice(Bytes({0x10, 'a', 0x01, 0x80})), 5);
  // 单比特翻转：token 中匹配长度位翻转为超长匹配。
  ExpectCorruption(Slice(Bytes({0x14, 'a', 0x01, 0x00})), 5);
  // 末尾 token 低 4 位非零。
  ExpectCorruption(Slice(Bytes({0x11, 'a'})), 1);
  // 1 字节截断 offset。
  ExpectCorruption(Slice(Bytes({0x10, 'a', 0x01})), 5);
  // 截断字面量。
  ExpectCorruption(Slice(Bytes({0x50, 'a'})), 5);
  // 解码长度小于 expected。
  ExpectCorruption(Slice(Bytes({0x10, 'a'})), 2);
  // 末尾空字面量 {0x00}。
  ExpectCorruption(Slice(Bytes({0x00})), 1);

  // 对真实压缩流逐位翻转：要么返回 Corruption，要么输出原串不同。
  for (size_t i = 0; i < compressed.size(); ++i) {
    for (int bit = 0; bit < 8; ++bit) {
      std::string mutated = compressed;
      mutated[i] = static_cast<char>(
          static_cast<unsigned char>(mutated[i]) ^ (1U << bit));
      std::string decoded;
      Status status =
          MiniLz4Decompress(Slice(mutated), data.size(), &decoded);
      if (status.ok()) {
        EXPECT_NE(decoded, data) << "pos=" << i << " bit=" << bit;
      } else {
        EXPECT_EQ(status.code(), Code::kCorruption)
            << status.ToString() << " pos=" << i << " bit=" << bit;
      }
    }
  }
}

TEST(MiniLz4Test, DecompressBombGuard) {
  std::string output = "sentinel";
  Status status =
      MiniLz4Decompress(Slice("x"), kMiniLz4MaxBlockSize + 1, &output);
  EXPECT_EQ(status.code(), Code::kCorruption);
  EXPECT_EQ(output, "sentinel");

  // 期望解压到最大块大小，但输入为短损坏流，应立即拒绝且不大量预分配。
  const std::string short_corrupt = Bytes({0xFF});
  status =
      MiniLz4Decompress(Slice(short_corrupt), kMiniLz4MaxBlockSize, &output);
  EXPECT_EQ(status.code(), Code::kCorruption);
  EXPECT_EQ(output, "sentinel");

  // 自定义 max_uncompressed_size 小于 expected 时同样拒绝。
  status = MiniLz4Decompress(Slice(Bytes({0x30, 'a', 'b', 'c'})), 3, &output,
                             2);
  EXPECT_EQ(status.code(), Code::kCorruption);
  EXPECT_EQ(output, "sentinel");
}

TEST(MiniLz4Test, ParameterValidation) {
  std::string out = "keep";
  EXPECT_EQ(MiniLz4Compress(Slice("abc"), nullptr).code(),
            Code::kInvalidArgument);
  EXPECT_EQ(MiniLz4Compress(Slice("abcdef"), &out, 5).code(),
            Code::kInvalidArgument);
  EXPECT_EQ(out, "keep");

  bool compressed = false;
  EXPECT_EQ(MiniLz4CompressOrNone(Slice("abc"), nullptr, &compressed).code(),
            Code::kInvalidArgument);
  EXPECT_EQ(MiniLz4CompressOrNone(Slice("abc"), &out, nullptr).code(),
            Code::kInvalidArgument);
  EXPECT_EQ(MiniLz4CompressOrNone(Slice("abcdef"), &out, &compressed, 5)
                .code(),
            Code::kInvalidArgument);
  EXPECT_EQ(out, "keep");

  EXPECT_EQ(MiniLz4Decompress(Slice("abc"), 3, nullptr).code(),
            Code::kInvalidArgument);

  // 空输入压缩清空输出；max_uncompressed_size 恰好等于输入长度时允许。
  out = "keep";
  ASSERT_TRUE(MiniLz4Compress(Slice(""), &out).ok());
  EXPECT_TRUE(out.empty());
  out = "keep";
  ASSERT_TRUE(MiniLz4Compress(Slice("abc"), &out, 3).ok());
  EXPECT_FALSE(out.empty());

  // 空输出的解压边界。
  out = "keep";
  EXPECT_EQ(MiniLz4Decompress(Slice("x"), 0, &out).code(), Code::kCorruption);
  EXPECT_EQ(out, "keep");
  out = "keep";
  ASSERT_TRUE(MiniLz4Decompress(Slice(""), 0, &out).ok());
  EXPECT_TRUE(out.empty());
}

}  // namespace
}  // namespace raftkv
