#ifndef RAFTPROXY_SERVER_SESSION_HANDLER_H_
#define RAFTPROXY_SERVER_SESSION_HANDLER_H_

#include "raftproxy/coro/task.h"
#include "raftproxy/protocol/resp_value.h"

namespace raftproxy {

// 单个客户端连接的 RESP 命令处理器。
class SessionHandler {
 public:
  virtual ~SessionHandler() = default;

  virtual Task<RespValue> Execute(const RespValue& command) = 0;

  // 当前会话是否已通过鉴权；默认无鉴权。
  virtual bool is_authenticated() const noexcept { return true; }

  // 当前会话是否处于 MULTI 事务态；默认无事务。
  virtual bool is_transaction_active() const noexcept { return false; }
};

}  // namespace raftproxy

#endif  // RAFTPROXY_SERVER_SESSION_HANDLER_H_
