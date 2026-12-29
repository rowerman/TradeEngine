#pragma once

#include <cstddef>

#if RAFTPROXY_ENABLE_ADMIN_HTTP

namespace raftproxy {

class KvBackendClient;
class RegionCache;
class LockResolver;
class TsoClient;
class AdminHttpServer;

inline constexpr std::size_t kDefaultAdminRegionsLimit = 100;
inline constexpr std::size_t kMaxAdminRegionsLimit = 1000;
inline constexpr std::size_t kMaxAdminQueryLength = 4096;

// 非拥有只读快照数据源；调用方须保证所有非空指针生命周期覆盖 AdminHttpServer。
struct AdminEndpointsSources {
  const KvBackendClient* kv_client = nullptr;
  const RegionCache* region_cache = nullptr;
  const LockResolver* lock_resolver = nullptr;
  const TsoClient* tso_client = nullptr;
};

// 向 AdminHttpServer 注册 4 个纯只读 GET 端点（必须在 server->Start() 前调用）。
// 当任意数据源为空指针时，对应端点返回 503 JSON 错误。
// /api/v1/tso 严禁发起同步 RPC（忽略 ?refresh=1 等查询参数，仅读缓存快照）。
bool RegisterAdminEndpoints(AdminHttpServer* server,
                            const AdminEndpointsSources& sources);

}  // namespace raftproxy

#endif  // RAFTPROXY_ENABLE_ADMIN_HTTP
