#include "te/net/http/http_server.h"

#include "te/net/base/logging.h"
#include "te/net/buffer.h"
#include "te/net/http/http_request.h"
#include "te/net/http/http_response.h"

#include <any>
#include <string_view>

namespace te::net {

namespace {

constexpr std::string_view kBadRequestResponse =
    "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";

void DefaultHttpCallback(const HttpRequest&, HttpResponse* resp) {
  resp->SetStatusCode(HttpResponse::k404NotFound);
  resp->SetStatusMessage("Not Found");
  resp->SetCloseConnection(true);
}

}  // namespace

HttpServer::HttpServer(EventLoop* loop, const InetAddress& listen_addr,
                       const std::string& name, TcpServer::Option option)
    : server_(loop, listen_addr, name, option),
      http_callback_(DefaultHttpCallback) {
  server_.SetConnectionCallback(
      [this](const TcpConnectionPtr& conn) { OnConnection(conn); });
  server_.SetMessageCallback(
      [this](const TcpConnectionPtr& conn, Buffer* buf,
             Timestamp receive_time) { OnMessage(conn, buf, receive_time); });
}

bool HttpServer::Start(int* saved_errno) {
  if (!http_callback_) {
    http_callback_ = DefaultHttpCallback;
  }
  LOG_INFO << "HttpServer[" << server_.Name() << "] starts listening on "
           << server_.IpPort();
  return server_.Start(saved_errno);
}

void HttpServer::OnConnection(const TcpConnectionPtr& conn) {
  if (conn->Connected()) {
    conn->SetContext(HttpContext(max_body_size_));
  }
}

void HttpServer::OnMessage(const TcpConnectionPtr& conn, Buffer* buf,
                           Timestamp receive_time) {
  if (!conn->Connected()) {
    return;
  }
  auto* context = std::any_cast<HttpContext>(conn->GetMutableContext());
  if (context == nullptr) {
    conn->Send(kBadRequestResponse);
    conn->Shutdown();
    return;
  }

  while (buf->ReadableBytes() > 0) {
    if (!context->ParseRequest(buf, receive_time)) {
      conn->Send(kBadRequestResponse);
      conn->Shutdown();
      return;
    }

    if (!context->GotAll()) {
      return;
    }

    const bool should_close = OnRequest(conn, context->Request());
    context->Reset();
    if (should_close || !conn->Connected()) {
      return;
    }
  }
}

bool HttpServer::OnRequest(const TcpConnectionPtr& conn,
                           const HttpRequest& req) {
  const std::string& connection = req.GetHeader("Connection");
  const bool close =
      http_detail::AsciiEqualsIgnoreCase(connection, "close") ||
      (req.Version() == HttpRequest::kHttp10 &&
       !http_detail::AsciiEqualsIgnoreCase(connection, "keep-alive"));
  HttpResponse response(close);
  http_callback_(req, &response);
  Buffer buf;
  response.AppendToBuffer(&buf);
  conn->Send(&buf);
  if (response.CloseConnection()) {
    conn->Shutdown();
    return true;
  }
  return false;
}

}  // namespace te::net
