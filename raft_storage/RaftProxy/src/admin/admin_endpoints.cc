#include "raftproxy/admin/admin_endpoints.h"

#if RAFTPROXY_ENABLE_ADMIN_HTTP

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "raftproxy/admin/admin_http_server.h"
#include "raftproxy/route/pd_client.h"
#include "raftproxy/route/region_cache.h"
#include "raftproxy/storage_client/circuit_breaker.h"
#include "raftproxy/storage_client/kv_backend_client.h"
#include "raftproxy/txn/lock_resolver.h"

namespace raftproxy {
namespace {

AdminHttpResponse MakeJsonResponse(int status_code, const char* status_message,
                                   std::string body) {
  AdminHttpResponse response;
  response.status_code = status_code;
  response.status_message = status_message;
  response.content_type = "application/json; charset=utf-8";
  response.body = std::move(body);
  return response;
}

AdminHttpResponse MakeErrorResponse(int status_code,
                                    const char* status_message,
                                    std::string_view error) {
  std::string body = "{\"error\":\"";
  body += EscapeJsonString(error);
  body += "\"}";
  return MakeJsonResponse(status_code, status_message, std::move(body));
}

// 将任意字节串编码为小写十六进制，用于无损展示二进制 MVCC key。
std::string EncodeHex(std::string_view input) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string output;
  output.reserve(input.size() * 2);
  for (unsigned char c : input) {
    output.push_back(kHex[(c >> 4) & 0x0F]);
    output.push_back(kHex[c & 0x0F]);
  }
  return output;
}

// JSON 字符串转义并保证输出为合法 RFC 8259 UTF-8：
// 合法 UTF-8 序列原样保留，非法字节逐字节转义为 \u00xx。
std::string EscapeUtf8SafeJsonString(std::string_view input) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string output;
  output.reserve(input.size());
  std::size_t index = 0;
  while (index < input.size()) {
    const unsigned char c = static_cast<unsigned char>(input[index]);
    if (c < 0x80) {
      switch (c) {
        case '"':
          output += "\\\"";
          break;
        case '\\':
          output += "\\\\";
          break;
        case '\b':
          output += "\\b";
          break;
        case '\f':
          output += "\\f";
          break;
        case '\n':
          output += "\\n";
          break;
        case '\r':
          output += "\\r";
          break;
        case '\t':
          output += "\\t";
          break;
        default:
          if (c < 0x20) {
            output += "\\u00";
            output.push_back(kHex[(c >> 4) & 0x0F]);
            output.push_back(kHex[c & 0x0F]);
          } else {
            output.push_back(static_cast<char>(c));
          }
          break;
      }
      ++index;
      continue;
    }

    // 按 RFC 3629 校验多字节 UTF-8 序列长度与后续续字节。
    std::size_t sequence_length = 0;
    if (c >= 0xC2 && c <= 0xDF) {
      sequence_length = 2;
    } else if (c >= 0xE0 && c <= 0xEF) {
      sequence_length = 3;
    } else if (c >= 0xF0 && c <= 0xF4) {
      sequence_length = 4;
    }
    bool valid = sequence_length != 0 &&
                 index + sequence_length <= input.size();
    for (std::size_t offset = 1; valid && offset < sequence_length; ++offset) {
      const unsigned char continuation =
          static_cast<unsigned char>(input[index + offset]);
      if ((continuation & 0xC0) != 0x80) {
        valid = false;
      }
    }
    if (valid && sequence_length >= 3) {
      const unsigned char second =
          static_cast<unsigned char>(input[index + 1]);
      if (sequence_length == 3) {
        // 拒绝过长编码与 UTF-16 代理区。
        if ((c == 0xE0 && second < 0xA0) || (c == 0xED && second > 0x9F)) {
          valid = false;
        }
      } else {
        // 拒绝过长编码与超出 U+10FFFF 的码点。
        if ((c == 0xF0 && second < 0x90) || (c == 0xF4 && second > 0x8F)) {
          valid = false;
        }
      }
    }
    if (valid) {
      output.append(input.substr(index, sequence_length));
      index += sequence_length;
    } else {
      output += "\\u00";
      output.push_back(kHex[(c >> 4) & 0x0F]);
      output.push_back(kHex[c & 0x0F]);
      ++index;
    }
  }
  return output;
}

const char* CircuitStateName(CircuitState state) {
  switch (state) {
    case CircuitState::kClosed:
      return "closed";
    case CircuitState::kOpen:
      return "open";
    case CircuitState::kHalfOpen:
      return "half_open";
  }
  return "unknown";
}

// 严格解析无符号十进制 std::size_t；拒绝空串、符号、空白、尾随字符与溢出。
bool ParseUnsignedDecimal(std::string_view text, std::size_t* value) {
  if (text.empty()) {
    return false;
  }
  // 先限定为纯数字，避免 from_chars 接受任何非预期前缀。
  for (char c : text) {
    if (c < '0' || c > '9') {
      return false;
    }
  }
  std::size_t parsed = 0;
  const auto result =
      std::from_chars(text.data(), text.data() + text.size(), parsed, 10);
  if (result.ec != std::errc{} || result.ptr != text.data() + text.size()) {
    return false;
  }
  *value = parsed;
  return true;
}

enum class RegionQueryStatus {
  kOk,
  kQueryTooLong,
  kInvalidOffset,
  kInvalidLimit,
};

// 解析 regions 分页参数；忽略空段与未知参数，合法重复参数以后出现者为准；
// 任一非法出现（含 limit=0）立即返回 400。
RegionQueryStatus ParseRegionQuery(const std::string& raw_query,
                                   std::size_t* offset, std::size_t* limit) {
  if (raw_query.size() > kMaxAdminQueryLength) {
    return RegionQueryStatus::kQueryTooLong;
  }
  std::string_view query(raw_query);
  // te::net HTTP 解析器会剥离 '?'；同时兼容调用方保留前导 '?' 的情况。
  if (!query.empty() && query.front() == '?') {
    query.remove_prefix(1);
  }

  std::size_t parsed_offset = 0;
  std::size_t parsed_limit = kDefaultAdminRegionsLimit;
  std::size_t begin = 0;
  while (begin <= query.size()) {
    const std::size_t ampersand = query.find('&', begin);
    const std::size_t end =
        ampersand == std::string_view::npos ? query.size() : ampersand;
    const std::string_view segment = query.substr(begin, end - begin);
    if (!segment.empty()) {
      const std::size_t equals = segment.find('=');
      const std::string_view key = equals == std::string_view::npos
                                       ? segment
                                       : segment.substr(0, equals);
      const std::string_view value =
          equals == std::string_view::npos ? std::string_view{}
                                           : segment.substr(equals + 1);
      if (key == "offset") {
        if (!ParseUnsignedDecimal(value, &parsed_offset)) {
          return RegionQueryStatus::kInvalidOffset;
        }
      } else if (key == "limit") {
        if (!ParseUnsignedDecimal(value, &parsed_limit)) {
          return RegionQueryStatus::kInvalidLimit;
        }
        // 逐段拒绝 limit=0，使重复参数无论先后顺序都一致报错。
        if (parsed_limit == 0) {
          return RegionQueryStatus::kInvalidLimit;
        }
      }
    }
    if (ampersand == std::string_view::npos) {
      break;
    }
    begin = ampersand + 1;
  }

  *offset = parsed_offset;
  *limit = std::min(parsed_limit, kMaxAdminRegionsLimit);
  return RegionQueryStatus::kOk;
}

std::string BuildClusterJson(const std::vector<StoreSnapshot>& stores) {
  std::string body;
  body.reserve(64 + stores.size() * 256);
  body += "{\"stores\":[";
  for (std::size_t index = 0; index < stores.size(); ++index) {
    if (index > 0) {
      body += ',';
    }
    const StoreSnapshot& store = stores[index];
    const CircuitBreakerSnapshot& breaker = store.circuit_breaker;
    body += "{\"address\":\"";
    body += EscapeUtf8SafeJsonString(store.address);
    body += "\",\"connected\":";
    body += store.connected ? "true" : "false";
    body += ",\"circuit_breaker\":{\"state\":\"";
    body += CircuitStateName(breaker.state);
    body += "\",\"consecutive_failures\":";
    body += std::to_string(breaker.consecutive_failures);
    body += ",\"half_open_in_flight\":";
    body += std::to_string(breaker.half_open_in_flight);
    body += ",\"total_successes\":";
    body += std::to_string(breaker.total_successes);
    body += ",\"total_failures\":";
    body += std::to_string(breaker.total_failures);
    body += ",\"total_rejected\":";
    body += std::to_string(breaker.total_rejected);
    body += ",\"open_transitions\":";
    body += std::to_string(breaker.open_transitions);
    body += "}}";
  }
  body += "]}";
  return body;
}

std::string BuildRegionsJson(const RegionSnapshotPage& page,
                             std::size_t offset, std::size_t limit) {
  std::string body;
  body.reserve(96 + page.regions.size() * 256);
  body += "{\"total_regions\":";
  body += std::to_string(page.total_regions);
  body += ",\"offset\":";
  body += std::to_string(offset);
  body += ",\"limit\":";
  body += std::to_string(limit);
  body += ",\"regions\":[";
  for (std::size_t index = 0; index < page.regions.size(); ++index) {
    if (index > 0) {
      body += ',';
    }
    const RegionRoute& region = page.regions[index];
    body += "{\"region_id\":";
    body += std::to_string(region.region_id);
    body += ",\"start_key\":\"";
    body += EscapeUtf8SafeJsonString(region.start_key);
    body += "\",\"start_key_hex\":\"";
    body += EncodeHex(region.start_key);
    body += "\",\"end_key\":\"";
    body += EscapeUtf8SafeJsonString(region.end_key);
    body += "\",\"end_key_hex\":\"";
    body += EncodeHex(region.end_key);
    body += "\",\"epoch_conf_ver\":";
    body += std::to_string(region.epoch_conf_ver);
    body += ",\"epoch_version\":";
    body += std::to_string(region.epoch_version);
    body += ",\"leader_peer_id\":";
    body += std::to_string(region.leader_peer_id);
    body += ",\"leader_store_id\":";
    body += std::to_string(region.leader_store_id);
    body += ",\"leader_address\":\"";
    body += EscapeUtf8SafeJsonString(region.leader_address);
    body += "\"}";
  }
  body += "]}";
  return body;
}

std::string BuildLocksJson(const LockResolverStatsSnapshot& stats) {
  std::string body;
  body.reserve(192);
  body += "{\"resolve_attempts\":";
  body += std::to_string(stats.resolve_attempts);
  body += ",\"skipped_future_locks\":";
  body += std::to_string(stats.skipped_future_locks);
  body += ",\"lock_conflicts\":";
  body += std::to_string(stats.lock_conflicts);
  body += ",\"roll_forwards\":";
  body += std::to_string(stats.roll_forwards);
  body += ",\"roll_backs\":";
  body += std::to_string(stats.roll_backs);
  body += ",\"resolve_errors\":";
  body += std::to_string(stats.resolve_errors);
  body += "}";
  return body;
}

std::string BuildTsoJson(const TsoSnapshot& snapshot) {
  std::string body;
  body.reserve(192);
  body += "{\"valid\":";
  body += snapshot.valid ? "true" : "false";
  body += ",\"last_tso\":";
  body += std::to_string(snapshot.last_tso);
  body += ",\"last_latency_us\":";
  body += std::to_string(snapshot.last_latency_us);
  body += ",\"updated_at_unix_ms\":";
  body += std::to_string(snapshot.updated_at_unix_ms);
  body += ",\"fetch_successes\":";
  body += std::to_string(snapshot.fetch_successes);
  body += ",\"fetch_failures\":";
  body += std::to_string(snapshot.fetch_failures);
  body += "}";
  return body;
}

AdminHttpResponse HandleCluster(const AdminEndpointsSources& sources) {
  if (sources.kv_client == nullptr) {
    return MakeErrorResponse(503, "Service Unavailable", "source unavailable");
  }
  return MakeJsonResponse(200, "OK",
                          BuildClusterJson(sources.kv_client->GetStoreSnapshots()));
}

AdminHttpResponse HandleRegions(const AdminEndpointsSources& sources,
                                const AdminHttpRequest& request) {
  if (sources.region_cache == nullptr) {
    return MakeErrorResponse(503, "Service Unavailable", "source unavailable");
  }
  std::size_t offset = 0;
  std::size_t limit = kDefaultAdminRegionsLimit;
  switch (ParseRegionQuery(request.query, &offset, &limit)) {
    case RegionQueryStatus::kOk:
      break;
    case RegionQueryStatus::kQueryTooLong:
      return MakeErrorResponse(400, "Bad Request", "query too long");
    case RegionQueryStatus::kInvalidOffset:
      return MakeErrorResponse(400, "Bad Request", "invalid offset");
    case RegionQueryStatus::kInvalidLimit:
      return MakeErrorResponse(400, "Bad Request", "invalid limit");
  }
  const RegionSnapshotPage page =
      sources.region_cache->GetRegionSnapshots(offset, limit);
  return MakeJsonResponse(200, "OK", BuildRegionsJson(page, offset, limit));
}

AdminHttpResponse HandleLocks(const AdminEndpointsSources& sources) {
  if (sources.lock_resolver == nullptr) {
    return MakeErrorResponse(503, "Service Unavailable", "source unavailable");
  }
  return MakeJsonResponse(
      200, "OK", BuildLocksJson(sources.lock_resolver->GetStatsSnapshot()));
}

AdminHttpResponse HandleTso(const AdminEndpointsSources& sources) {
  if (sources.tso_client == nullptr) {
    return MakeErrorResponse(503, "Service Unavailable", "source unavailable");
  }
  // 仅读取缓存快照，忽略任意查询参数且不发起任何 RPC。
  return MakeJsonResponse(
      200, "OK", BuildTsoJson(sources.tso_client->GetCachedTsoSnapshot()));
}

}  // namespace

bool RegisterAdminEndpoints(AdminHttpServer* server,
                            const AdminEndpointsSources& sources) {
  if (server == nullptr) {
    return false;
  }
  std::vector<AdminHttpServer::RouteDefinition> routes;
  routes.reserve(4);
  routes.push_back(
      {"/api/v1/cluster", "GET",
       [sources](const AdminHttpRequest&) { return HandleCluster(sources); }});
  routes.push_back(
      {"/api/v1/regions", "GET",
       [sources](const AdminHttpRequest& request) {
         return HandleRegions(sources, request);
       }});
  routes.push_back(
      {"/api/v1/locks", "GET",
       [sources](const AdminHttpRequest&) { return HandleLocks(sources); }});
  routes.push_back(
      {"/api/v1/tso", "GET",
       [sources](const AdminHttpRequest&) { return HandleTso(sources); }});
  return server->RegisterRoutes(std::move(routes));
}

}  // namespace raftproxy

#endif  // RAFTPROXY_ENABLE_ADMIN_HTTP
