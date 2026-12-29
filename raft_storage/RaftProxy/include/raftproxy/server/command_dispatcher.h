#ifndef RAFTPROXY_SERVER_COMMAND_DISPATCHER_H_
#define RAFTPROXY_SERVER_COMMAND_DISPATCHER_H_

#include <functional>
#include <string>

#include "raftproxy/coro/task.h"
#include "raftproxy/protocol/resp_value.h"
#include "raftproxy/server/command_executor.h"
#include "raftproxy/server/scatter_gather.h"

namespace raftproxy {

class KvBackendClient;

// 诊断命令的信息提供者，回调需自行保证线程安全。
struct DiagnosticsProvider {
  std::function<std::string()> info_provider;
  std::function<std::string()> client_list_provider;
};

// 将 RESP 命令分发到 RaftKV 后端。
class CommandDispatcher final : public CommandExecutor {
 public:
  explicit CommandDispatcher(KvBackendClient* backend);

  // 设置诊断命令（INFO/CLIENT LIST）的数据来源；须在开始服务（调用 Execute）前设置。
  void SetDiagnosticsProvider(DiagnosticsProvider provider);

  // 执行单 Key 或多 Key 命令并返回标准 RESP 响应。
  Task<RespValue> Execute(const RespValue& command) override;

 private:
  KvBackendClient* backend_;
  ScatterGather scatter_gather_;
  DiagnosticsProvider diagnostics_;
};

}  // namespace raftproxy

#endif  // RAFTPROXY_SERVER_COMMAND_DISPATCHER_H_
