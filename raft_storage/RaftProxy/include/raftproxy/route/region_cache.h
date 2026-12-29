#ifndef RAFTPROXY_ROUTE_REGION_CACHE_H_
#define RAFTPROXY_ROUTE_REGION_CACHE_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

#include "raftproxy/common/status_or.h"
#include "raftproxy/coro/task.h"
#include "raftproxy/route/pd_client.h"

namespace raftkv {
class EventLoop;
}

namespace raftproxy {

// 缓存中的 Region 路由与 PD 返回的完整路由一致。
using CachedRegion = RegionRoute;

// 一页 Region 路由快照；total_regions 与本页条目在同一共享锁内生成。
struct RegionSnapshotPage {
  std::size_t total_regions = 0;
  std::vector<CachedRegion> regions;
};

// Region 路由缓存；实例方法必须在 PdClient 所属 EventLoop 线程调用。
class RegionCache {
 public:
  RegionCache(raftkv::EventLoop* loop, PdClient* pd_client);
  ~RegionCache();

  RegionCache(const RegionCache&) = delete;
  RegionCache& operator=(const RegionCache&) = delete;

  // 查询 Key 所属 Region，缓存未命中时向 PD 刷新。
  Task<StatusOr<CachedRegion>> LocateKey(std::string_view key);

  // 删除旧路由并刷新 key_hint 所属 Region。
  Task<StatusOr<CachedRegion>> InvalidateAndRefresh(
      uint64_t region_id, std::string_view key_hint);

  // 线程安全地分页导出 Region 快照，条目按 EndKey 确定性排序。
  RegionSnapshotPage GetRegionSnapshots(
      std::size_t offset, std::size_t limit) const;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace raftproxy

#endif  // RAFTPROXY_ROUTE_REGION_CACHE_H_
