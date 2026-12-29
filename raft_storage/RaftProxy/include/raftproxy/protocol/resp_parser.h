#ifndef RAFTPROXY_PROTOCOL_RESP_PARSER_H_
#define RAFTPROXY_PROTOCOL_RESP_PARSER_H_

#include <cstddef>
#include <string_view>

#include "raftproxy/protocol/resp_value.h"

namespace raftkv {
class Buffer;
}

namespace raftproxy {

// 单个 RESP 值的增量解析结果。
enum class ParseResult {
  kOk,
  kIncomplete,
  kProtocolError,
};

// 解析器资源上限。
struct RespParserOptions {
  // 单个 Bulk 字符串默认上限 16 MiB，可按需配置。
  std::size_t max_bulk_string_bytes = 16U * 1024U * 1024U;
  std::size_t max_array_elements = 1024U * 1024U;
  std::size_t max_nesting_depth = 128U;
};

// 零拷贝解析核心：从 input 解析一个完整 RESP 值。
// 成功时写入 *output 与 *consumed_bytes；不完整或协议错误时不修改 *output，
// 且将 *consumed_bytes 置 0。output 或 consumed_bytes 为空时抛出 std::invalid_argument。
ParseResult TryParse(
    std::string_view input,
    RespValue* output,
    std::size_t* consumed_bytes,
    const RespParserOptions& options = RespParserOptions{});

// 兼容重载：成功时才从 input 消费对应字节。
// input 或 output 为空时抛出 std::invalid_argument。
ParseResult TryParse(
    raftkv::Buffer* input,
    RespValue* output,
    const RespParserOptions& options = RespParserOptions{});

}  // namespace raftproxy

#endif  // RAFTPROXY_PROTOCOL_RESP_PARSER_H_
