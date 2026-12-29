#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#if RAFTPROXY_ENABLE_ADMIN_HTTP

namespace raftproxy {

// 严格 JSON 字符串转义：转义引号、反斜杠、常见控制字符与全部 0x00-0x1F。
std::string EscapeJsonString(std::string_view input);

// 管理服务收到的 HTTP 请求快照。
struct AdminHttpRequest {
  std::string method;
  std::string path;
  std::string query;
  std::string body;
};

// 管理服务返回的 HTTP 响应描述。
struct AdminHttpResponse {
  int status_code = 200;
  std::string status_message = "OK";
  std::string content_type = "application/json; charset=utf-8";
  std::string body;
  std::map<std::string, std::string> extra_headers;
};

// 管理 HTTP 服务配置。
struct AdminHttpServerOptions {
  std::string listen_ip = "127.0.0.1";
  std::uint16_t port = 0;  // 0 表示由内核自动分配
  // > 0 时 RouteHandler 可能在多个 IO worker 线程并发调用，需保证线程安全；
  // 且禁止在任意 admin loop / IO worker 线程中调用 Stop()。
  int io_threads = 0;
  std::size_t max_body_size = 64U * 1024U;
};

// 复用 te::net::HttpServer 的 HTTP/JSON 管理服务骨架。
class AdminHttpServer {
 public:
  using RouteHandler =
      std::function<AdminHttpResponse(const AdminHttpRequest&)>;

  // 单条路由定义，用于原子批量注册。
  struct RouteDefinition {
    std::string path;
    std::string method;
    RouteHandler handler;
  };

  explicit AdminHttpServer(AdminHttpServerOptions options = {});
  ~AdminHttpServer();

  AdminHttpServer(const AdminHttpServer&) = delete;
  AdminHttpServer& operator=(const AdminHttpServer&) = delete;

  // 注册路由；须在 Start() 前调用，非法参数或重复注册返回 false。
  // io_threads > 0 时 handler 可能被多个 IO worker 线程并发调用，须线程安全；
  // 禁止在任意 admin loop / IO worker 线程中调用 Stop()。
  bool RegisterRoute(std::string path, std::string method,
                     RouteHandler handler);
  // 原子注册一组路由；全部校验通过且无冲突才生效，否则不改动已有路由表并返回 false。
  bool RegisterRoutes(std::vector<RouteDefinition> routes);
  // 注册 GET 路由的便捷方法。
  bool RegisterGetRoute(std::string path, RouteHandler handler);

  // 启动服务；失败时清理已创建线程并返回 false。
  bool Start(std::string* error_message = nullptr);
  // 幂等停机；不能在 admin 事件循环线程调用。
  void Stop();

  // 实际监听端口（停止后为 0）。
  std::uint16_t Port() const;
  bool IsRunning() const;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace raftproxy

#endif  // RAFTPROXY_ENABLE_ADMIN_HTTP
