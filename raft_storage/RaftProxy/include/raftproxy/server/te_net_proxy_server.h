#ifndef RAFTPROXY_SERVER_TE_NET_PROXY_SERVER_H_
#define RAFTPROXY_SERVER_TE_NET_PROXY_SERVER_H_

#if RAFTPROXY_USE_TE_NET

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "raftkv/common/status.h"
#include "raftproxy/protocol/resp_parser.h"
#include "raftproxy/server/rate_limiter.h"
#include "raftproxy/server/slow_log.h"

namespace raftkv {
class EventLoop;
}

namespace te::net {
class EventLoop;
}

namespace raftproxy {

class SessionHandler;

// TeNetProxyServer 的启动与接入参数。
struct TeNetProxyServerOptions {
  std::string listen_ip = "127.0.0.1";
  std::uint16_t port = 6379;
  int io_threads = 0;
  // 单连接输出缓冲高水位阈值（字节）；超过后触发滞回背压，
  // 暂停该连接读取与后端排空，待写缓冲清空后恢复。
  // 这是软上限：已跨双 Loop 边界（backend_loop_ -> frontend_loop_ ->
  // io_loop）在途排队的响应可能使输出缓冲短暂超过该阈值，
  // 随后 Drain() 才会观察到背压并暂停。
  std::size_t high_water_mark = 64U * 1024U * 1024U;
  RespParserOptions parser_options{};
  // 0 表示不限制最大连接数。
  std::size_t max_connections = 0;
  // 0 表示不启用空闲超时踢出。
  std::uint64_t idle_timeout_ms = 0;
  SlowLogOptions slowlog_options{};
};

// 基于 te::net 前端与 raftkv::EventLoop 后端的双 Loop RESP 代理服务。
// 所有后端会话仅在 backend_loop 线程创建、执行与析构。
class TeNetProxyServer {
 public:
  using SessionFactory =
      std::function<std::unique_ptr<SessionHandler>()>;

  TeNetProxyServer(te::net::EventLoop* frontend_loop,
                   raftkv::EventLoop* backend_loop,
                   TeNetProxyServerOptions options,
                   SessionFactory session_factory,
                   TokenBucketRateLimiter* rate_limiter = nullptr);
  // 析构时自动执行四步停机。
  ~TeNetProxyServer();

  TeNetProxyServer(const TeNetProxyServer&) = delete;
  TeNetProxyServer& operator=(const TeNetProxyServer&) = delete;

  // 启动监听；停止后不可重新启动。
  raftkv::Status Start();

  // 幂等停机。必须从既非 frontend_loop 也非 backend_loop 的线程调用；
  // 两个 Loop 必须保持存活直到本调用返回。
  void Stop();

  // 返回实际绑定的监听端口（Start 成功后有效）。
  std::uint16_t Port() const;

  // 返回当前后端在途命令任务数（用于测试与可观测性）。
  std::size_t InFlightTaskCount() const;

  // 返回当前活跃前端会话数（用于测试与可观测性）。
  std::size_t ActiveSessionCount() const;

  // 线程安全地获取慢查询记录（最新在前）。
  std::vector<SlowLogEntry> GetSlowLogEntries(std::size_t limit = 0) const;

  // 返回因超过最大连接数而被拒绝的累计连接数。
  std::size_t RejectedConnectionCount() const;

  // 返回触发输出高水位背压的累计次数。
  std::size_t HighWaterMarkEventCount() const;

  // 返回从背压恢复的累计次数。
  std::size_t BackpressureResumeCount() const;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace raftproxy

#endif  // RAFTPROXY_USE_TE_NET

#endif  // RAFTPROXY_SERVER_TE_NET_PROXY_SERVER_H_
