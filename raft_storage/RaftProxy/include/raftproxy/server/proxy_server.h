#ifndef RAFTPROXY_SERVER_PROXY_SERVER_H_
#define RAFTPROXY_SERVER_PROXY_SERVER_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "raftkv/common/status.h"
#include "raftproxy/server/rate_limiter.h"
#include "raftproxy/server/slow_log.h"

namespace raftkv {
class EventLoop;
}

#if RAFTPROXY_ENABLE_TELEMETRY
namespace telemetry {
class MetricsRegistry;
}
#endif

namespace raftproxy {

class KvBackendClient;
class SessionHandler;
class TxnCoordinator;

struct ProxyServerOptions {
  std::string listen_ip = "127.0.0.1";
  std::uint16_t port = 6379;
  std::size_t high_water_mark = 64U * 1024U * 1024U;
  // 0 表示不限制最大连接数。
  std::size_t max_connections = 0;
  // 0 表示不启用空闲超时踢出。
  std::uint64_t idle_timeout_ms = 0;
  SlowLogOptions slowlog_options{};
};

// 活跃连接只读摘要，不持有连接指针。
struct ClientSessionSummary {
  std::uint64_t id = 0;
  std::string name;
  std::uint64_t commands_processed = 0;
};

// 管理 RESP TCP 连接、客户端会话和停服流程。
class ProxyServer {
 public:
  using SessionFactory =
      std::function<std::unique_ptr<SessionHandler>()>;

  ProxyServer(raftkv::EventLoop* loop,
              ProxyServerOptions options,
              SessionFactory session_factory,
              TokenBucketRateLimiter* rate_limiter = nullptr);
  ~ProxyServer();

  ProxyServer(const ProxyServer&) = delete;
  ProxyServer& operator=(const ProxyServer&) = delete;

#if RAFTPROXY_ENABLE_TELEMETRY
  // 必须在 Start 前设置，并同时覆盖已创建的协调器和后端客户端。
  void SetMetricsRegistry(telemetry::MetricsRegistry* metrics,
                          TxnCoordinator* coordinator,
                          KvBackendClient* backend);
#endif

  raftkv::Status Start();

  // 可从任意线程请求停服，实际关闭在 EventLoop 线程执行。
  void RequestStop();

  std::uint16_t Port() const;

  // 线程安全地获取活跃连接摘要，按 id 升序。
  std::vector<ClientSessionSummary> GetClientSummaries() const;

  // 线程安全地格式化 CLIENT LIST 输出。
  std::string FormatClientList() const;

  // 线程安全地格式化 INFO 输出。
  std::string FormatInfo() const;

  // 线程安全地获取慢查询记录（最新在前）。
  std::vector<SlowLogEntry> GetSlowLogEntries(std::size_t limit = 0) const;

  // 返回因超过最大连接数而被拒绝的累计连接数。
  std::size_t RejectedConnectionCount() const;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace raftproxy

#endif  // RAFTPROXY_SERVER_PROXY_SERVER_H_
