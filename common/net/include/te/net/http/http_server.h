#pragma once

#include "te/net/base/noncopyable.h"
#include "te/net/callbacks.h"
#include "te/net/http/http_context.h"
#include "te/net/inet_address.h"
#include "te/net/tcp_server.h"

#include <cstddef>
#include <functional>
#include <string>

namespace te::net {

class EventLoop;
class HttpRequest;
class HttpResponse;

// Lightweight HTTP/1.1 server built on top of TcpServer.
// Supports Keep-Alive connection reuse, pipelined requests in a single read
// buffer, and Content-Length request bodies.
class HttpServer : public NonCopyable {
 public:
  using HttpCallback = std::function<void(const HttpRequest&, HttpResponse*)>;

  HttpServer(EventLoop* loop, const InetAddress& listen_addr,
             const std::string& name,
             TcpServer::Option option = TcpServer::kNoReusePort);

  EventLoop* GetLoop() const noexcept { return server_.GetLoop(); }
  InetAddress LocalAddress() const noexcept { return server_.LocalAddress(); }
  const std::string& Name() const noexcept { return server_.Name(); }

  void SetHttpCallback(const HttpCallback& cb) { http_callback_ = cb; }
  void SetThreadNum(int num_threads) { server_.SetThreadNum(num_threads); }
  void SetThreadInitCallback(const ThreadInitCallback& cb) {
    server_.SetThreadInitCallback(cb);
  }
  void SetMaxBodySize(size_t max_body_size) noexcept {
    max_body_size_ = max_body_size;
  }

  bool Start(int* saved_errno = nullptr);

 private:
  void OnConnection(const TcpConnectionPtr& conn);
  void OnMessage(const TcpConnectionPtr& conn, Buffer* buf,
                 Timestamp receive_time);
  bool OnRequest(const TcpConnectionPtr& conn, const HttpRequest& req);

  TcpServer server_;
  HttpCallback http_callback_;
  size_t max_body_size_{HttpContext::kDefaultMaxBodySize};
};

}  // namespace te::net
