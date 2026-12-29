#ifndef RAFTPROXY_ROUTE_PD_CLIENT_H_
#define RAFTPROXY_ROUTE_PD_CLIENT_H_

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "raftproxy/common/status_or.h"
#include "raftproxy/coro/task.h"

namespace raftkv {
class EventLoop;
}

namespace raftproxy {

// Region 路由及其当前 Leader Store。
struct RegionRoute {
  uint64_t region_id = 0;
  std::string start_key;
  std::string end_key;
  uint64_t epoch_conf_ver = 0;
  uint64_t epoch_version = 0;
  uint64_t leader_peer_id = 0;
  uint64_t leader_store_id = 0;
  std::string leader_address;
};

// PD RPC 客户端的连接与重试配置。
struct PdClientOptions {
  // 单地址兼容入口；与 endpoints 同时设置会被拒绝。
  std::string endpoint;
  std::vector<std::string> endpoints;
  uint64_t rpc_timeout_ms = 2000;
  uint64_t retry_interval_ms = 10;
  uint32_t max_attempts = 200;
  uint32_t max_redirects = 3;
};

// 查询 Region 路由；实例方法必须在 EventLoop 线程调用。
class PdClient {
 public:
  PdClient(raftkv::EventLoop* loop, PdClientOptions options);
  ~PdClient();

  PdClient(const PdClient&) = delete;
  PdClient& operator=(const PdClient&) = delete;

  Task<StatusOr<RegionRoute>> GetRegionByKey(std::string_view key);

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

// 最近一次 TSO 拉取结果与累计统计。
struct TsoSnapshot {
  bool valid = false;
  uint64_t last_tso = 0;
  uint64_t last_latency_us = 0;
  uint64_t updated_at_unix_ms = 0;
  uint64_t fetch_successes = 0;
  uint64_t fetch_failures = 0;
};

// PD TSO 客户端；GetTimestamp 必须在 EventLoop 线程调用，
// 缓存快照与后台刷新控制接口可从任意线程调用。
class TsoClient {
 public:
  TsoClient(raftkv::EventLoop* loop, PdClientOptions options);
  // 析构会取消后台定时器；若有在途刷新，调用方可轮询
  // HasInFlightBackgroundRefresh() 直至为 false 后再销毁 EventLoop。
  ~TsoClient();

  TsoClient(const TsoClient&) = delete;
  TsoClient& operator=(const TsoClient&) = delete;

  // 获取单次 PD TSO；必须在 EventLoop 线程调用。
  Task<StatusOr<uint64_t>> GetTimestamp();

  // 任意线程可调用；读取互斥锁保护的缓存快照，不发起任何 RPC。
  TsoSnapshot GetCachedTsoSnapshot() const;

  // 任意线程可调用；在 EventLoop 上启动周期性刷新，interval_ms 为 0 抛异常。
  void StartBackgroundRefresh(uint64_t interval_ms);

  // 任意线程可调用；取消待触发定时器，在途请求完成后不再次排期。
  void StopBackgroundRefresh();

  // 任意线程可调用；查询是否仍有在途后台刷新任务。
  bool HasInFlightBackgroundRefresh() const;

 private:
  class Impl;
  std::shared_ptr<Impl> impl_;
};

}  // namespace raftproxy

#endif  // RAFTPROXY_ROUTE_PD_CLIENT_H_
