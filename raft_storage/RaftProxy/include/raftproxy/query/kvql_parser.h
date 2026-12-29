#ifndef RAFTPROXY_QUERY_KVQL_PARSER_H_
#define RAFTPROXY_QUERY_KVQL_PARSER_H_

#include <cstddef>
#include <string>
#include <string_view>

#include "raftproxy/common/status_or.h"

namespace raftproxy {

// KVQL 只读语句类型。
enum class KvqlStatementType {
  kGet,
  kScan,
  kSelect,
};

// SELECT 未显式指定 LIMIT 时的默认条数上限。
inline constexpr std::size_t kDefaultKvqlScanLimit = 1000;
// 所有 LIMIT 允许的最大值，与 kv_backend_client.h 中的
// kMaxKvScanLimit 保持一致。
inline constexpr std::size_t kMaxKvqlScanLimit = 10000;

// KVQL 解析器的安全限制配置。
struct KvqlParserOptions {
  // 输入字节数上限，超过立即拒绝。
  std::size_t max_input_bytes = 4096;
  // 单个字符串字面量解码后的字节数上限，实际生效值为
  // min(max_literal_bytes, max_input_bytes)。
  std::size_t max_literal_bytes = 4096;
};

// 解析后的只读 KVQL 语句。
// - GET:    key 为查询 key，end_key 为空，limit 为 0。
// - SCAN:   key 为前缀 prefix，end_key 为空，limit 必填。
// - SELECT: key 为区间起点，end_key 为区间终点，limit 为显式值或默认值。
//   BETWEEN 为半开区间 [start, end)，与 ScatterGather::ExecuteScanEntries 一致。
struct KvqlStatement {
  KvqlStatementType type = KvqlStatementType::kGet;
  std::string key;
  std::string end_key;
  std::size_t limit = 0;
  // 是否显式指定了 LIMIT 子句（用于区分 SELECT 的默认上限）。
  bool has_limit = false;
};

// 解析 KVQL 只读语句：
//   GET '<key>'
//   SCAN '<prefix>' LIMIT <n>
//   SELECT key, value FROM kv WHERE key BETWEEN '<start>' AND '<end>'
//       [LIMIT <n>]    -- 半开区间 [start, end)
//
// 解析器为纯手写迭代式流式词法 + 线性语法分析，不使用递归，无栈溢出风险；
// 词法层按需拉取下一个 Token，额外内存为 O(1)。
// 语法规则：
// - 关键字与标识符大小写不敏感；容忍前后空白与可选末尾单分号，
//   拒绝多语句与任何多余尾随 token。
// - 字符串字面量使用单引号 '...'，支持两类转义：
//   1) SQL 双单引号 '' 表示单引号 '；
//   2) 反斜杠转义：\' -> '，\\ -> \，\n -> 换行，\r -> 回车，\t -> 制表。
//   未闭合引号、悬空反斜杠、其他反斜杠转义一律拒绝。
// - 输入中禁止出现裸 NUL 字节；字面量内其他原始字节按字节透传
//   （不校验 UTF-8）。词法层允许空串，但语义层上述 GET/SCAN/BETWEEN
//   参数均要求非空。
// - LIMIT 必须为 1 到 kMaxKvqlScanLimit 之间的十进制正整数，
//   拒绝前导正负号、前导零（如 00010）、0 与超出上限的值。
// - SELECT 的 BETWEEN 为半开区间 [start, end)，与
//   ScatterGather::ExecuteScanEntries 一致；要求 start/end 均非空且
//   start < end，start == end 或 start > end 视为非法区间拒绝。
StatusOr<KvqlStatement> ParseKvql(
    std::string_view input,
    const KvqlParserOptions& options = {});

}  // namespace raftproxy

#endif  // RAFTPROXY_QUERY_KVQL_PARSER_H_
