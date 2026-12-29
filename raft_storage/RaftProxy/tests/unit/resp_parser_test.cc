#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "raftkv/net/buffer.h"
#include "raftproxy/protocol/resp_parser.h"
#include "raftproxy/protocol/resp_value.h"

namespace raftproxy {
namespace {

void Append(raftkv::Buffer* buffer, std::string_view data) {
  buffer->Append(data.data(), data.size());
}

RespValue ParseSingle(std::string_view wire) {
  raftkv::Buffer input;
  Append(&input, wire);
  RespValue output;

  EXPECT_EQ(TryParse(&input, &output), ParseResult::kOk);
  EXPECT_EQ(input.ReadableBytes(), 0U);
  return output;
}

std::string MakeCommand(int value) {
  RespValue command;
  command.type = RespType::kArray;

  RespValue command_name;
  command_name.type = RespType::kBulkString;
  command_name.text = "SET";
  command.elements.push_back(std::move(command_name));

  RespValue key;
  key.type = RespType::kBulkString;
  key.text = "pipeline:key";
  command.elements.push_back(std::move(key));

  RespValue payload;
  payload.type = RespType::kBulkString;
  payload.text = std::to_string(value);
  command.elements.push_back(std::move(payload));

  raftkv::Buffer output;
  Encode(command, &output);
  return output.RetrieveAllAsString();
}

void ExpectCommand(const RespValue& value, int expected) {
  ASSERT_EQ(value.type, RespType::kArray);
  ASSERT_EQ(value.elements.size(), 3U);
  ASSERT_EQ(value.elements[0].type, RespType::kBulkString);
  ASSERT_EQ(value.elements[1].type, RespType::kBulkString);
  ASSERT_EQ(value.elements[2].type, RespType::kBulkString);
  EXPECT_EQ(value.elements[0].text, "SET");
  EXPECT_EQ(value.elements[1].text, "pipeline:key");
  EXPECT_EQ(value.elements[2].text, std::to_string(expected));
}

void DrainAvailable(raftkv::Buffer* input,
                    std::size_t* parsed,
                    std::size_t expected_count) {
  while (true) {
    RespValue output;
    const ParseResult result = TryParse(input, &output);
    if (result == ParseResult::kOk) {
      ExpectCommand(output, static_cast<int>(*parsed));
      ++*parsed;
      continue;
    }
    EXPECT_EQ(result, ParseResult::kIncomplete);
    EXPECT_LE(*parsed, expected_count);
    return;
  }
}

void ExpectRejected(std::string_view wire, ParseResult expected) {
  raftkv::Buffer input;
  Append(&input, wire);
  const std::size_t readable_before = input.ReadableBytes();
  RespValue output = MakeSimpleOk();

  const ParseResult result = TryParse(&input, &output);

  EXPECT_EQ(result, expected);
  EXPECT_EQ(input.ReadableBytes(), readable_before);
  ASSERT_EQ(output.type, RespType::kSimpleString);
  EXPECT_EQ(output.text, "OK");
}

TEST(RespParserTest, ParsesEveryBasicType) {
  const RespValue simple = ParseSingle("+PONG\r\n");
  EXPECT_EQ(simple.type, RespType::kSimpleString);
  EXPECT_EQ(simple.text, "PONG");

  const RespValue error = ParseSingle("-ERR bad value\r\n");
  EXPECT_EQ(error.type, RespType::kError);
  EXPECT_EQ(error.text, "ERR bad value");

  const RespValue integer = ParseSingle(":42\r\n");
  EXPECT_EQ(integer.type, RespType::kInteger);
  EXPECT_EQ(integer.integer, 42);

  const RespValue bulk = ParseSingle("$5\r\nhello\r\n");
  EXPECT_EQ(bulk.type, RespType::kBulkString);
  EXPECT_EQ(bulk.text, "hello");

  const RespValue null = ParseSingle("$-1\r\n");
  EXPECT_EQ(null.type, RespType::kNull);
}

TEST(RespParserTest, ParsesEmptyValuesAndNullArray) {
  const RespValue empty_bulk = ParseSingle("$0\r\n\r\n");
  EXPECT_EQ(empty_bulk.type, RespType::kBulkString);
  EXPECT_TRUE(empty_bulk.text.empty());

  const RespValue empty_array = ParseSingle("*0\r\n");
  EXPECT_EQ(empty_array.type, RespType::kArray);
  EXPECT_TRUE(empty_array.elements.empty());

  const RespValue null_array = ParseSingle("*-1\r\n");
  EXPECT_EQ(null_array.type, RespType::kNull);
}

TEST(RespParserTest, ParsesBinarySafeBulkString) {
  const std::string wire("$5\r\na\0b\r\n\r\n", 11);

  const RespValue value = ParseSingle(wire);

  ASSERT_EQ(value.type, RespType::kBulkString);
  EXPECT_EQ(value.text, std::string("a\0b\r\n", 5));
}

TEST(RespParserTest, ParsesNestedArrayInOrder) {
  const RespValue value = ParseSingle(
      "*3\r\n"
      ":-1\r\n"
      "*2\r\n"
      "$1\r\nx\r\n"
      "$-1\r\n"
      "+OK\r\n");

  ASSERT_EQ(value.type, RespType::kArray);
  ASSERT_EQ(value.elements.size(), 3U);
  EXPECT_EQ(value.elements[0].type, RespType::kInteger);
  EXPECT_EQ(value.elements[0].integer, -1);
  ASSERT_EQ(value.elements[1].type, RespType::kArray);
  ASSERT_EQ(value.elements[1].elements.size(), 2U);
  EXPECT_EQ(value.elements[1].elements[0].text, "x");
  EXPECT_EQ(value.elements[1].elements[1].type, RespType::kNull);
  EXPECT_EQ(value.elements[2].type, RespType::kSimpleString);
  EXPECT_EQ(value.elements[2].text, "OK");
}

TEST(RespParserTest, ParsesIntegerLimits) {
  const RespValue minimum = ParseSingle(":-9223372036854775808\r\n");
  EXPECT_EQ(minimum.integer, std::numeric_limits<std::int64_t>::min());

  const RespValue maximum = ParseSingle(":9223372036854775807\r\n");
  EXPECT_EQ(maximum.integer, std::numeric_limits<std::int64_t>::max());
}

TEST(RespParserTest, LeavesInputAndOutputUnchangedForIncompleteValue) {
  ExpectRejected("*2\r\n$1\r\na\r\n", ParseResult::kIncomplete);
  ExpectRejected("$3\r\nabc\r", ParseResult::kIncomplete);
  ExpectRejected("+OK", ParseResult::kIncomplete);
}

TEST(RespParserTest, RejectsMalformedProtocolWithoutConsumingInput) {
  ExpectRejected("?unknown\r\n", ParseResult::kProtocolError);
  ExpectRejected(":abc\r\n", ParseResult::kProtocolError);
  ExpectRejected(":9223372036854775808\r\n", ParseResult::kProtocolError);
  ExpectRejected("$-2\r\n", ParseResult::kProtocolError);
  ExpectRejected("*-2\r\n", ParseResult::kProtocolError);
  ExpectRejected("$3\r\nabcXX", ParseResult::kProtocolError);
  ExpectRejected(":1\n", ParseResult::kProtocolError);
}

TEST(RespParserTest, EnforcesResourceLimits) {
  RespParserOptions options;
  options.max_bulk_string_bytes = 3;
  raftkv::Buffer bulk_input;
  Append(&bulk_input, "$4\r\nabcd\r\n");
  RespValue output;
  EXPECT_EQ(TryParse(&bulk_input, &output, options),
            ParseResult::kProtocolError);

  options.max_array_elements = 1;
  raftkv::Buffer array_input;
  Append(&array_input, "*2\r\n+OK\r\n+OK\r\n");
  EXPECT_EQ(TryParse(&array_input, &output, options),
            ParseResult::kProtocolError);

  options = RespParserOptions{};
  options.max_nesting_depth = 1;
  raftkv::Buffer depth_input;
  Append(&depth_input, "*1\r\n*1\r\n+OK\r\n");
  EXPECT_EQ(TryParse(&depth_input, &output, options),
            ParseResult::kProtocolError);
}

TEST(RespParserTest, RejectsNullPointers) {
  RespValue output;
  raftkv::Buffer input;

  EXPECT_THROW(TryParse(nullptr, &output), std::invalid_argument);
  EXPECT_THROW(TryParse(&input, nullptr), std::invalid_argument);
}

TEST(RespParserTest, ParsesFiftyPipelineValuesOneByteAtATime) {
  constexpr std::size_t kValueCount = 50;
  std::string pipeline;
  for (std::size_t index = 0; index < kValueCount; ++index) {
    pipeline += MakeCommand(static_cast<int>(index));
  }

  raftkv::Buffer input;
  std::size_t parsed = 0;
  for (char byte : pipeline) {
    input.Append(&byte, 1);
    DrainAvailable(&input, &parsed, kValueCount);
  }

  EXPECT_EQ(parsed, kValueCount);
  EXPECT_EQ(input.ReadableBytes(), 0U);
}

TEST(RespParserTest, ParsesFiftyPipelineValuesAcrossRandomChunks) {
  constexpr std::size_t kValueCount = 50;
  std::string pipeline;
  for (std::size_t index = 0; index < kValueCount; ++index) {
    pipeline += MakeCommand(static_cast<int>(index));
  }

  std::mt19937 generator(20261201U);
  std::uniform_int_distribution<std::size_t> chunk_size(1, 17);
  raftkv::Buffer input;
  std::size_t parsed = 0;
  std::size_t offset = 0;
  while (offset < pipeline.size()) {
    const std::size_t length =
        std::min(chunk_size(generator), pipeline.size() - offset);
    Append(&input, std::string_view(pipeline).substr(offset, length));
    offset += length;
    DrainAvailable(&input, &parsed, kValueCount);
  }

  EXPECT_EQ(parsed, kValueCount);
  EXPECT_EQ(input.ReadableBytes(), 0U);
}

void ExpectSameValue(const RespValue& lhs, const RespValue& rhs) {
  EXPECT_EQ(lhs.type, rhs.type);
  EXPECT_EQ(lhs.integer, rhs.integer);
  EXPECT_EQ(lhs.text, rhs.text);
  ASSERT_EQ(lhs.elements.size(), rhs.elements.size());
  for (std::size_t index = 0; index < lhs.elements.size(); ++index) {
    ExpectSameValue(lhs.elements[index], rhs.elements[index]);
  }
}

void ExpectOverloadsAgree(std::string_view wire,
                          const RespParserOptions& options = {}) {
  raftkv::Buffer buffer;
  Append(&buffer, wire);
  RespValue buffer_output = MakeSimpleOk();
  RespValue view_output = MakeSimpleOk();
  std::size_t consumed = 999;

  const ParseResult view_result =
      TryParse(wire, &view_output, &consumed, options);
  const ParseResult buffer_result = TryParse(&buffer, &buffer_output, options);

  EXPECT_EQ(view_result, buffer_result);
  if (buffer_result == ParseResult::kOk) {
    EXPECT_GT(consumed, 0U);
    EXPECT_LE(consumed, wire.size());
    EXPECT_EQ(buffer.ReadableBytes(), wire.size() - consumed);
    ExpectSameValue(view_output, buffer_output);
  } else {
    EXPECT_EQ(consumed, 0U);
    EXPECT_EQ(buffer.ReadableBytes(), wire.size());
    EXPECT_EQ(view_output.type, RespType::kSimpleString);
    EXPECT_EQ(view_output.text, "OK");
    EXPECT_EQ(buffer_output.type, RespType::kSimpleString);
    EXPECT_EQ(buffer_output.text, "OK");
  }
}

TEST(RespParserTest, StringViewOverloadMatchesBufferOverloadOnAllInputs) {
  const char binary_wire[] = "$5\r\na\0b\r\n\r\n";
  const std::string_view binary(binary_wire, sizeof(binary_wire) - 1);
  const std::vector<std::string_view> wires = {
      "+PONG\r\n",
      "-ERR bad value\r\n",
      ":42\r\n",
      "$5\r\nhello\r\n",
      "$-1\r\n",
      "$0\r\n\r\n",
      "*0\r\n",
      "*-1\r\n",
      binary,
      "*3\r\n:-1\r\n*2\r\n$1\r\nx\r\n$-1\r\n+OK\r\n",
      ":-9223372036854775808\r\n",
      ":9223372036854775807\r\n",
      "?unknown\r\n",
      ":abc\r\n",
      ":9223372036854775808\r\n",
      "$-2\r\n",
      "*-2\r\n",
      "$3\r\nabcXX",
      ":1\n",
      "+OK",
      "$3\r\nabc\r",
      "*2\r\n$1\r\na\r\n",
      "",
      "+OK\r\n:1\r\n$2\r\nhi\r\n*1\r\n$-1\r\n",
  };
  for (const std::string_view wire : wires) {
    ExpectOverloadsAgree(wire);
  }
}

TEST(RespParserTest, StringViewOverloadRejectsNullPointers) {
  RespValue output;
  std::size_t consumed = 0;
  const std::string_view input = "+OK\r\n";

  EXPECT_THROW(TryParse(input, nullptr, &consumed), std::invalid_argument);
  EXPECT_THROW(TryParse(input, &output, nullptr), std::invalid_argument);
  EXPECT_NO_THROW(TryParse(input, &output, &consumed));
}

TEST(RespParserTest, StringViewOverloadPreservesOutputAndConsumedOnFailure) {
  const std::vector<std::pair<std::string_view, ParseResult>> cases = {
      {"*2\r\n$1\r\na\r\n", ParseResult::kIncomplete},
      {"$3\r\nabc\r", ParseResult::kIncomplete},
      {"+OK", ParseResult::kIncomplete},
      {"?unknown\r\n", ParseResult::kProtocolError},
      {"$3\r\nabcXX", ParseResult::kProtocolError},
      {":1\n", ParseResult::kProtocolError},
  };
  for (const auto& [wire, expected] : cases) {
    RespValue output = MakeSimpleOk();
    std::size_t consumed = 123;
    EXPECT_EQ(TryParse(wire, &output, &consumed), expected);
    EXPECT_EQ(consumed, 0U);
    ASSERT_EQ(output.type, RespType::kSimpleString);
    EXPECT_EQ(output.text, "OK");
  }
}

TEST(RespParserTest, StringViewOverloadParsesPipelineOneByteAtATime) {
  constexpr std::size_t kValueCount = 50;
  std::string pipeline;
  for (std::size_t index = 0; index < kValueCount; ++index) {
    pipeline += MakeCommand(static_cast<int>(index));
  }

  std::string view_buffer;
  raftkv::Buffer buffer;
  std::size_t view_parsed = 0;
  for (char byte : pipeline) {
    view_buffer.push_back(byte);
    buffer.Append(&byte, 1);

    while (true) {
      RespValue view_output;
      std::size_t consumed = 0;
      const ParseResult view_result = TryParse(
          std::string_view(view_buffer), &view_output, &consumed);
      RespValue buffer_output;
      const std::size_t before_readable = buffer.ReadableBytes();
      const ParseResult buffer_result = TryParse(&buffer, &buffer_output);

      ASSERT_EQ(view_result, buffer_result);
      if (buffer_result == ParseResult::kOk) {
        ExpectSameValue(view_output, buffer_output);
        ExpectCommand(view_output, static_cast<int>(view_parsed));
        ++view_parsed;
        EXPECT_EQ(buffer.ReadableBytes(), before_readable - consumed);
        view_buffer.erase(0, consumed);
        continue;
      }
      EXPECT_EQ(view_result, ParseResult::kIncomplete);
      EXPECT_EQ(consumed, 0U);
      break;
    }
  }

  EXPECT_EQ(view_parsed, kValueCount);
  EXPECT_TRUE(view_buffer.empty());
  EXPECT_EQ(buffer.ReadableBytes(), 0U);
}

TEST(RespParserTest, StringViewOverloadParsesPipelineAcrossRandomChunks) {
  constexpr std::size_t kValueCount = 50;
  std::string pipeline;
  for (std::size_t index = 0; index < kValueCount; ++index) {
    pipeline += MakeCommand(static_cast<int>(index));
  }

  std::mt19937 generator(20261229U);
  std::uniform_int_distribution<std::size_t> chunk_size(1, 17);
  std::string view_buffer;
  raftkv::Buffer buffer;
  std::size_t parsed = 0;
  std::size_t offset = 0;
  while (offset < pipeline.size()) {
    const std::size_t length =
        std::min(chunk_size(generator), pipeline.size() - offset);
    const std::string_view chunk =
        std::string_view(pipeline).substr(offset, length);
    view_buffer.append(chunk.data(), chunk.size());
    Append(&buffer, chunk);
    offset += length;

    while (true) {
      RespValue view_output;
      std::size_t consumed = 0;
      const ParseResult view_result = TryParse(
          std::string_view(view_buffer), &view_output, &consumed);
      RespValue buffer_output;
      const std::size_t before_readable = buffer.ReadableBytes();
      const ParseResult buffer_result = TryParse(&buffer, &buffer_output);

      ASSERT_EQ(view_result, buffer_result);
      if (buffer_result == ParseResult::kOk) {
        ExpectSameValue(view_output, buffer_output);
        ExpectCommand(view_output, static_cast<int>(parsed));
        ++parsed;
        EXPECT_EQ(buffer.ReadableBytes(), before_readable - consumed);
        view_buffer.erase(0, consumed);
        continue;
      }
      EXPECT_EQ(view_result, ParseResult::kIncomplete);
      EXPECT_EQ(consumed, 0U);
      break;
    }
  }

  EXPECT_EQ(parsed, kValueCount);
  EXPECT_TRUE(view_buffer.empty());
  EXPECT_EQ(buffer.ReadableBytes(), 0U);
}

TEST(RespParserTest, DefaultMaxBulkStringIsSixteenMiB) {
  constexpr std::size_t kSixteenMiB = 16U * 1024U * 1024U;
  const RespParserOptions defaults;
  EXPECT_EQ(defaults.max_bulk_string_bytes, kSixteenMiB);

  const std::string over_limit_header = "$16777217\r\n";
  ExpectOverloadsAgree(over_limit_header);

  RespValue output = MakeSimpleOk();
  std::size_t consumed = 123;
  EXPECT_EQ(TryParse(over_limit_header, &output, &consumed),
            ParseResult::kProtocolError);
  EXPECT_EQ(consumed, 0U);
  ASSERT_EQ(output.type, RespType::kSimpleString);
  EXPECT_EQ(output.text, "OK");

  // 恰好等于默认上限但尚未收到负载时仍视为不完整。
  const std::string at_limit_header = "$16777216\r\n";
  ExpectOverloadsAgree(at_limit_header);
  consumed = 123;
  EXPECT_EQ(TryParse(at_limit_header, &output, &consumed),
            ParseResult::kIncomplete);
  EXPECT_EQ(consumed, 0U);

  // 溢出 int64 范围的超大长度声明应立即拒绝。
  for (const std::string_view overflow_header :
       {"$9223372036854775808\r\n", "$99999999999999999999\r\n"}) {
    ExpectOverloadsAgree(overflow_header);
    RespValue overflow_output = MakeSimpleOk();
    std::size_t overflow_consumed = 123;
    EXPECT_EQ(TryParse(overflow_header, &overflow_output, &overflow_consumed),
              ParseResult::kProtocolError);
    EXPECT_EQ(overflow_consumed, 0U);
    ASSERT_EQ(overflow_output.type, RespType::kSimpleString);
    EXPECT_EQ(overflow_output.text, "OK");
  }

  RespParserOptions zero_limit;
  zero_limit.max_bulk_string_bytes = 0;
  ExpectOverloadsAgree("$0\r\n\r\n", zero_limit);
  ExpectOverloadsAgree("$1\r\na\r\n", zero_limit);
  RespValue zero_output = MakeSimpleOk();
  std::size_t zero_consumed = 123;
  EXPECT_EQ(TryParse("$1\r\na\r\n", &zero_output, &zero_consumed,
                     zero_limit),
            ParseResult::kProtocolError);
  EXPECT_EQ(zero_consumed, 0U);
  ASSERT_EQ(zero_output.type, RespType::kSimpleString);
  EXPECT_EQ(zero_output.text, "OK");
}

TEST(RespParserTest, CustomMaxBulkStringLimitStillConfigurable) {
  RespParserOptions options;
  options.max_bulk_string_bytes = 32U * 1024U * 1024U;

  // 超过默认 16 MiB 的声明在自定义上限下允许继续等待负载。
  const std::string header_only = "$16777217\r\n";
  ExpectOverloadsAgree(header_only, options);
  RespValue output;
  std::size_t consumed = 0;
  EXPECT_EQ(TryParse(header_only, &output, &consumed, options),
            ParseResult::kIncomplete);

  const std::size_t payload_length = 16U * 1024U * 1024U + 1U;
  std::string wire = "$" + std::to_string(payload_length) + "\r\n";
  wire.append(payload_length, 'x');
  wire += "\r\n";

  EXPECT_EQ(TryParse(wire, &output, &consumed, options), ParseResult::kOk);
  EXPECT_EQ(consumed, wire.size());
  ASSERT_EQ(output.type, RespType::kBulkString);
  EXPECT_EQ(output.text.size(), payload_length);
  EXPECT_EQ(output.text.front(), 'x');
  EXPECT_EQ(output.text.back(), 'x');
}

}  // namespace
}  // namespace raftproxy
