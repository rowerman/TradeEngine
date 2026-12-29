#ifndef RAFTPROXY_SERVER_SCATTER_GATHER_H_
#define RAFTPROXY_SERVER_SCATTER_GATHER_H_

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "raftproxy/common/status_or.h"
#include "raftproxy/coro/task.h"
#include "raftproxy/protocol/resp_value.h"
#include "raftproxy/storage_client/kv_backend_client.h"

namespace raftproxy {

struct KvKeyValue {
  std::string key;
  std::string value;
};

// 并发执行多 Key 请求并按客户端顺序归并。
class ScatterGather {
 public:
  // 分页扫描函数类型：按 (start_key, end_key, limit) 拉取一页结果。
  using ScanPageFetcher = std::function<Task<StatusOr<KvScanResult>>(
      std::string_view start_key,
      std::string_view end_key,
      std::size_t limit)>;

  explicit ScatterGather(KvBackendClient* backend);
  // 测试注入自定义分页拉取实现以覆盖异常后端响应；
  // fetcher 为空时使用 backend，此时 backend 不能为空。
  // 当 backend 为 nullptr 时仅支持 ExecuteScan/ExecuteScanEntries，
  // 调用 ExecuteMGet/ExecuteMSet 将返回错误。
  ScatterGather(KvBackendClient* backend,
                ScanPageFetcher scan_page_fetcher);

  Task<RespValue> ExecuteMGet(
      const std::vector<std::string_view>& keys);
  Task<RespValue> ExecuteMSet(
      const std::vector<KvKeyValue>& entries);
  Task<RespValue> ExecuteScan(
      std::string_view start_key,
      std::string_view end_key,
      std::size_t limit);

  // 扫描 [start_key, end_key) 并保留完整 (key, value)。
  // 无 read_ts 跨页快照语义：跨页读取期间若发生并发写，前后页可能来自
  // 不同版本视图；直接读取原始 KV 命名空间，与 W_/L_/D_ MVCC 前缀隔离。
  // end_key 为空表示无上界；参数非法或后端失败时返回对应 Status。
  Task<StatusOr<std::vector<KvKeyValue>>> ExecuteScanEntries(
      std::string_view start_key,
      std::string_view end_key,
      std::size_t limit);

 private:
  KvBackendClient* backend_;
  ScanPageFetcher scan_page_fetcher_;
};

}  // namespace raftproxy

#endif  // RAFTPROXY_SERVER_SCATTER_GATHER_H_
