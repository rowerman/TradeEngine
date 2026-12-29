#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

#include "raftproxy/query/kvql_parser.h"

namespace raftproxy {
namespace {

KvqlStatement ParseOk(std::string_view input,
                      const KvqlParserOptions& options = {}) {
  StatusOr<KvqlStatement> parsed = ParseKvql(input, options);
  EXPECT_TRUE(parsed.ok())
      << "input: " << input << " error: "
      << (parsed.ok() ? std::string() : parsed.status().ToString());
  if (!parsed.ok()) {
    return KvqlStatement{};
  }
  return std::move(parsed).value();
}

void ExpectError(std::string_view input,
                 std::string_view expected_hint = {},
                 const KvqlParserOptions& options = {}) {
  StatusOr<KvqlStatement> parsed = ParseKvql(input, options);
  ASSERT_FALSE(parsed.ok()) << "输入应被拒绝: " << input;
  EXPECT_EQ(parsed.status().code(), raftkv::Code::kInvalidArgument)
      << parsed.status().ToString();
  if (!expected_hint.empty()) {
    EXPECT_NE(parsed.status().message().find(expected_hint),
              std::string::npos)
        << "input: " << input
        << " message: " << parsed.status().message();
  }
}

TEST(KvqlParserTest, ParsesGetWithKeywordsWhitespaceAndSemicolon) {
  const KvqlStatement basic = ParseOk("GET 'user:1'");
  EXPECT_EQ(basic.type, KvqlStatementType::kGet);
  EXPECT_EQ(basic.key, "user:1");
  EXPECT_TRUE(basic.end_key.empty());
  EXPECT_EQ(basic.limit, 0U);
  EXPECT_FALSE(basic.has_limit);

  const KvqlStatement mixed = ParseOk(" \t get   'abc' ; \n");
  EXPECT_EQ(mixed.type, KvqlStatementType::kGet);
  EXPECT_EQ(mixed.key, "abc");
}

TEST(KvqlParserTest, ParsesGetStringEscapes) {
  EXPECT_EQ(ParseOk("GET 'it''s'").key, "it's");
  EXPECT_EQ(ParseOk("GET ''''").key, "'");
  EXPECT_EQ(ParseOk("GET 'a\\'b'").key, "a'b");
  EXPECT_EQ(ParseOk("GET 'a\\\\b'").key, "a\\b");
  // 转义反斜杠紧邻闭合引号。
  EXPECT_EQ(ParseOk("GET 'a\\\\'").key, "a\\");
  EXPECT_EQ(ParseOk("GET 'l1\\nl2\\r\\t'").key,
            "l1\nl2\r\t");
  // 非 ASCII 原始字节按原样透传。
  EXPECT_EQ(ParseOk("GET '\xE4\xB8\xAD'").key,
            "\xE4\xB8\xAD");
}

TEST(KvqlParserTest, RejectsInvalidGet) {
  ExpectError("", "为空");
  ExpectError("   ", "为空");
  ExpectError("GET 'abc", "未闭合");
  ExpectError("GET 'abc\\", "悬空反斜杠");
  ExpectError("GET 'a\\q'", "转义");
  ExpectError("GET 'a\\0'", "转义");
  ExpectError("GET ''", "不能为空");
  ExpectError("GET abc", "GET");
  ExpectError("GET", "GET");
  ExpectError("GET 'a' 'b'", "尾随");
  ExpectError("GET 'a'; GET 'b'", "多语句");
  ExpectError("GET 'a';;", "尾随");
  ExpectError("GET 'a' @", "非法字符");

  std::string non_ascii = "GET ";
  non_ascii.push_back(static_cast<char>(0xE4));
  ExpectError(non_ascii, "非 ASCII");

  std::string nul_input = "GET 'a";
  nul_input.push_back('\0');
  nul_input += "b'";
  ExpectError(nul_input, "NUL");
}

TEST(KvqlParserTest, ParsesScanWithRequiredLimit) {
  const KvqlStatement statement = ParseOk("SCAN 'pre' LIMIT 10");
  EXPECT_EQ(statement.type, KvqlStatementType::kScan);
  EXPECT_EQ(statement.key, "pre");
  EXPECT_TRUE(statement.end_key.empty());
  EXPECT_EQ(statement.limit, 10U);
  EXPECT_TRUE(statement.has_limit);

  const KvqlStatement mixed = ParseOk(
      "  scan   'user:'   limit   10000 ;  ");
  EXPECT_EQ(mixed.type, KvqlStatementType::kScan);
  EXPECT_EQ(mixed.key, "user:");
  EXPECT_EQ(mixed.limit, kMaxKvqlScanLimit);
  EXPECT_TRUE(mixed.has_limit);

  EXPECT_EQ(ParseOk("SCAN 'p' LIMIT 1").limit, 1U);
}

TEST(KvqlParserTest, RejectsInvalidScan) {
  ExpectError("SCAN 'pre'", "LIMIT");
  ExpectError("SCAN 'pre' 10", "LIMIT");
  ExpectError("SCAN '' LIMIT 10", "不能为空");
  ExpectError("SCAN LIMIT 10", "SCAN");
  ExpectError("SCAN 'p' LIMIT 0", "LIMIT");
  ExpectError("SCAN 'p' LIMIT 00010", "前导零");
  ExpectError("SCAN 'p' LIMIT 10001", "LIMIT");
  ExpectError("SCAN 'p' LIMIT -1", "非法字符");
  ExpectError("SCAN 'p' LIMIT +1", "非法字符");
  ExpectError("SCAN 'p' LIMIT 1.5", "非法字符");
  ExpectError("SCAN 'p' LIMIT abc", "LIMIT");
  ExpectError("SCAN 'p' LIMIT", "LIMIT");
  ExpectError(
      "SCAN 'p' LIMIT 999999999999999999999999999999",
      "LIMIT");
  ExpectError("SCAN 'p' LIMIT 10 extra", "尾随");
  ExpectError("SCAN 'p' LIMIT 10 LIMIT 20", "尾随");
}

TEST(KvqlParserTest, ParsesSelectWithOptionalLimit) {
  const KvqlStatement defaults = ParseOk(
      "SELECT key, value FROM kv WHERE key BETWEEN 'a' AND 'z'");
  EXPECT_EQ(defaults.type, KvqlStatementType::kSelect);
  EXPECT_EQ(defaults.key, "a");
  EXPECT_EQ(defaults.end_key, "z");
  EXPECT_EQ(defaults.limit, kDefaultKvqlScanLimit);
  EXPECT_FALSE(defaults.has_limit);

  const KvqlStatement mixed = ParseOk(
      "  select KEY , VALUE from KV where KEY between 'a' and 'z' "
      "limit 25 ; ");
  EXPECT_EQ(mixed.type, KvqlStatementType::kSelect);
  EXPECT_EQ(mixed.key, "a");
  EXPECT_EQ(mixed.end_key, "z");
  EXPECT_EQ(mixed.limit, 25U);
  EXPECT_TRUE(mixed.has_limit);

  const KvqlStatement escaped = ParseOk(
      "SELECT key, value FROM kv WHERE key BETWEEN 'a''b' AND 'c\\'d'");
  EXPECT_EQ(escaped.key, "a'b");
  EXPECT_EQ(escaped.end_key, "c'd");
}

TEST(KvqlParserTest, RejectsInvalidSelect) {
  ExpectError("SELECT key, value FROM kv WHERE key BETWEEN 'a' AND 'a'",
              "区间非法");
  ExpectError("SELECT key, value FROM kv WHERE key BETWEEN 'z' AND 'a'",
              "区间非法");
  ExpectError("SELECT key, value FROM kv WHERE key BETWEEN '' AND 'z'",
              "不能为空");
  ExpectError("SELECT key, value FROM kv WHERE key BETWEEN 'a' AND ''",
              "不能为空");
  ExpectError("SELECT key, val FROM kv WHERE key BETWEEN 'a' AND 'z'",
              "key, value");
  ExpectError("SELECT k, value FROM kv WHERE key BETWEEN 'a' AND 'z'",
              "key, value");
  ExpectError("SELECT key value FROM kv WHERE key BETWEEN 'a' AND 'z'",
              "key, value");
  ExpectError("SELECT key, value FROM other WHERE key BETWEEN 'a' AND 'z'",
              "kv");
  ExpectError("SELECT key, value WHERE key BETWEEN 'a' AND 'z'",
              "FROM");
  ExpectError("SELECT key, value FROM kv key BETWEEN 'a' AND 'z'",
              "WHERE");
  ExpectError("SELECT key, value FROM kv WHERE key = 'a'",
              "非法字符");
  ExpectError("SELECT key, value FROM kv WHERE key LIKE 'a'",
              "BETWEEN");
  ExpectError("SELECT key, value FROM kv WHERE key BETWEEN 'a' 'z'",
              "AND");
  ExpectError("SELECT key, value FROM kv WHERE key BETWEEN 'a' AND",
              "结束字符串");
  ExpectError("SELECT key, value FROM kv WHERE key BETWEEN 'a' AND 'z' "
              "LIMIT 0",
              "LIMIT");
  ExpectError("SELECT key, value FROM kv WHERE key BETWEEN 'a' AND 'z' "
              "LIMIT 00010",
              "前导零");
  ExpectError("SELECT key, value FROM kv WHERE key BETWEEN 'a' AND 'z' "
              "LIMIT 10001",
              "LIMIT");
  ExpectError("SELECT key, value FROM kv WHERE key BETWEEN 'a' AND 'z' "
              "LIMIT",
              "LIMIT");
  ExpectError("SELECT key, value FROM kv WHERE key BETWEEN 'a' AND 'z' "
              "garbage",
              "尾随");
}

TEST(KvqlParserTest, RejectsWriteAndMultiStatements) {
  ExpectError("SET 'a' 'b'", "拒绝写语句");
  ExpectError("PUT 'a' 'b'", "拒绝写语句");
  ExpectError("DELETE 'a'", "拒绝写语句");
  ExpectError("DROP", "拒绝写语句");
  ExpectError("GET 'a'; SET 'b' 'c'", "多语句");
  ExpectError(";", "GET/SCAN/SELECT");
  ExpectError("GET 'a'; GET 'b'", "多语句");
  ExpectError(
      "SELECT key, value FROM kv WHERE key BETWEEN 'a' AND 'z'; "
      "SCAN 'p' LIMIT 1",
      "多语句");
}

TEST(KvqlParserTest, EnforcesInputAndLiteralLimits) {
  // 默认输入上限 4096 字节。
  ExpectError(std::string(4097, ' '), "超过上限");
  const std::string exact_4096 =
      "GET '" + std::string(4090, 'a') + "'";
  ASSERT_EQ(exact_4096.size(), 4096U);
  EXPECT_EQ(ParseOk(exact_4096).key.size(), 4090U);

  KvqlParserOptions small;
  small.max_input_bytes = 32;
  small.max_literal_bytes = 8;
  EXPECT_EQ(ParseOk("GET '12345678'", small).key, "12345678");
  ExpectError("GET '123456789'", "长度上限", small);
  ExpectError(std::string(33, ' '), "超过上限", small);

  // 字面量长度按解码后的字节数计算，包含转义结果。
  KvqlParserOptions literal_only;
  literal_only.max_input_bytes = 128;
  literal_only.max_literal_bytes = 4;
  EXPECT_EQ(ParseOk("GET 'abcd'", literal_only).key, "abcd");
  ExpectError("GET 'abcde'", "长度上限", literal_only);
  ExpectError("GET 'ab''cd'", "长度上限", literal_only);

  // max_literal_bytes 为 0 时拒绝任何非空字面量。
  KvqlParserOptions zero_literal;
  zero_literal.max_input_bytes = 32;
  zero_literal.max_literal_bytes = 0;
  ExpectError("GET 'a'", "长度上限", zero_literal);
}

TEST(KvqlParserTest, LongTokenStreamIsIterativeAndRejected) {
  // 大量 token 仅触发迭代式词法分析，不产生递归栈增长。
  std::string many_tokens;
  many_tokens.reserve(4000);
  for (std::size_t index = 0; index < 600; ++index) {
    many_tokens += "a ";
  }
  ExpectError(many_tokens, "拒绝写语句");

  // 超长非法单词与全逗号输入均在首个 token 即失败，不构造 token 数组。
  ExpectError(std::string(600, 'a'), "拒绝写语句");
  ExpectError(std::string(4096, ','), "GET/SCAN/SELECT");

  std::string long_whitespace(3000, ' ');
  long_whitespace += "GET 'k'";
  long_whitespace.append(1000, ' ');
  EXPECT_EQ(ParseOk(long_whitespace).key, "k");

  ExpectError(std::string(4000, '('), "非法字符");
}

}  // namespace
}  // namespace raftproxy
