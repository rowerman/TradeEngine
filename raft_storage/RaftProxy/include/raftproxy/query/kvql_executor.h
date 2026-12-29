#ifndef RAFTPROXY_QUERY_KVQL_EXECUTOR_H_
#define RAFTPROXY_QUERY_KVQL_EXECUTOR_H_

#include <string_view>
#include <vector>

#include "raftproxy/common/status_or.h"
#include "raftproxy/coro/task.h"
#include "raftproxy/query/kvql_parser.h"
#include "raftproxy/server/scatter_gather.h"

namespace raftproxy {

class KvBackendClient;

// KVQL 执行结果。
// 直接读取原始 KV 命名空间，与 W_/L_/D_ MVCC 前缀隔离；
// SCAN/SELECT 无跨页 read_ts 快照语义。
struct KvqlResult {
  std::vector<KvKeyValue> entries;
};

// KVQL 只读查询执行器：解析语句并分派到单 Key 读取或范围扫描。
class KvqlExecutor {
 public:
  // backend 用于 GET，scatter_gather 用于 SCAN/SELECT；两者均不能为空。
  KvqlExecutor(KvBackendClient* backend,
               ScatterGather* scatter_gather);
  ~KvqlExecutor();

  KvqlExecutor(const KvqlExecutor&) = delete;
  KvqlExecutor& operator=(const KvqlExecutor&) = delete;

  // 解析并执行一条 KVQL 只读语句。
  // query 的生命周期须覆盖协程首次恢复并完成解析（至少存活至首次恢复结束）；
  // options 按值保存到协程帧，避免调用方临时对象悬垂。
  Task<StatusOr<KvqlResult>> Execute(
      std::string_view query,
      KvqlParserOptions options = {});

  // 执行已解析的 KVQL 语句；statement 按值移入协程帧。
  Task<StatusOr<KvqlResult>> ExecuteStatement(KvqlStatement statement);

 private:
  KvBackendClient* backend_;
  ScatterGather* scatter_gather_;
};

}  // namespace raftproxy

#endif  // RAFTPROXY_QUERY_KVQL_EXECUTOR_H_
