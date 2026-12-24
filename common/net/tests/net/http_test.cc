#include "te/net/http/http_context.h"
#include "te/net/http/http_request.h"
#include "te/net/http/http_response.h"
#include "te/net/http/http_server.h"

#include "te/net/base/timestamp.h"
#include "te/net/buffer.h"
#include "te/net/event_loop.h"
#include "te/net/inet_address.h"
#include "te/net/sockets_ops.h"

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <netinet/in.h>
#include <random>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

std::atomic<int> failures{0};

void Check(bool condition, const char* expression, int line) {
  if (!condition) {
    std::cerr << "line " << line << ": check failed: " << expression << '\n';
    failures.fetch_add(1, std::memory_order_relaxed);
  }
}

#define CHECK(expression) Check((expression), #expression, __LINE__)

bool WriteAll(int fd, const void* data, size_t len) {
  const char* p = static_cast<const char*>(data);
  size_t remaining = len;
  while (remaining > 0) {
    const ssize_t n = ::write(fd, p, remaining);
    if (n > 0) {
      p += n;
      remaining -= static_cast<size_t>(n);
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else {
      return false;
    }
  }
  return true;
}

bool WriteAll(int fd, std::string_view s) {
  return WriteAll(fd, s.data(), s.size());
}

void SetRecvTimeoutMs(int fd, int ms) {
  struct timeval tv;
  tv.tv_sec = ms / 1000;
  tv.tv_usec = (ms % 1000) * 1000;
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}

int ConnectLoopback(uint16_t port) {
  const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
  if (fd < 0) {
    return -1;
  }
  SetRecvTimeoutMs(fd, 5000);
  te::net::InetAddress addr("127.0.0.1", port, false);
  if (te::net::sockets::Connect(fd, addr.GetSockAddr()) != 0) {
    te::net::sockets::Close(fd);
    return -1;
  }
  return fd;
}

bool ReadOneHttpResponse(int fd, std::string* leftover, std::string* status_line,
                         te::net::Buffer* header_buf_out, std::string* body_out) {
  std::string data;
  if (leftover != nullptr && !leftover->empty()) {
    data.swap(*leftover);
  }

  size_t header_end = std::string::npos;
  while ((header_end = data.find("\r\n\r\n")) == std::string::npos) {
    char tmp[4096];
    const ssize_t n = ::read(fd, tmp, sizeof(tmp));
    if (n > 0) {
      data.append(tmp, static_cast<size_t>(n));
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else {
      return false;
    }
  }

  const std::string headers = data.substr(0, header_end);
  const size_t first_crlf = headers.find("\r\n");
  if (status_line != nullptr) {
    *status_line = first_crlf == std::string::npos
                       ? headers
                       : headers.substr(0, first_crlf);
  }

  size_t content_length = 0;
  size_t pos = first_crlf == std::string::npos ? headers.size() : first_crlf + 2;
  while (pos < headers.size()) {
    size_t next = headers.find("\r\n", pos);
    if (next == std::string::npos) {
      next = headers.size();
    }
    const std::string_view line(headers.data() + pos, next - pos);
    const size_t colon = line.find(':');
    if (colon != std::string_view::npos) {
      const std::string_view k = line.substr(0, colon);
      std::string_view v = line.substr(colon + 1);
      v = te::net::http_detail::TrimOWS(v);
      if (te::net::http_detail::AsciiEqualsIgnoreCase(k, "content-length")) {
        content_length = static_cast<size_t>(std::stoull(std::string(v)));
      }
    }
    pos = next + 2;
  }

  if (header_buf_out != nullptr) {
    header_buf_out->RetrieveAll();
    header_buf_out->Append(headers);
  }

  const size_t body_start = header_end + 4;
  while (data.size() < body_start + content_length) {
    char tmp[4096];
    const ssize_t n = ::read(fd, tmp, sizeof(tmp));
    if (n > 0) {
      data.append(tmp, static_cast<size_t>(n));
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else {
      return false;
    }
  }

  if (body_out != nullptr) {
    *body_out = data.substr(body_start, content_length);
  }
  if (leftover != nullptr) {
    *leftover = data.substr(body_start + content_length);
  }
  return true;
}

bool WaitForEof(int fd) {
  char buf[256];
  for (;;) {
    const ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n == 0) {
      return true;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    return false;
  }
}

void TestGetRequestAndHeaders() {
  te::net::HttpContext ctx;
  te::net::Buffer buf;
  const te::net::Timestamp now = te::net::Timestamp::Now();
  buf.Append(
      "GET /metrics?format=prom&verbose=1 HTTP/1.1\r\n"
      "Host: 127.0.0.1:8080\r\n"
      "X-Custom-Header: \t hello world \t \r\n"
      "User-Agent: te-test/1.0\r\n"
      "\r\n");

  CHECK(ctx.ParseRequest(&buf, now));
  CHECK(ctx.GotAll());
  CHECK(buf.ReadableBytes() == 0);

  const te::net::HttpRequest& req = ctx.Request();
  CHECK(req.Method() == te::net::HttpRequest::kGet);
  CHECK(std::string(req.MethodString()) == "GET");
  CHECK(req.Version() == te::net::HttpRequest::kHttp11);
  CHECK(req.Path() == "/metrics");
  CHECK(req.Query() == "format=prom&verbose=1");
  CHECK(req.Body().empty());
  CHECK(req.ReceiveTime() == now);

  CHECK(req.GetHeader("Host") == "127.0.0.1:8080");
  CHECK(req.GetHeader("host") == "127.0.0.1:8080");
  CHECK(req.GetHeader("HOST") == "127.0.0.1:8080");
  CHECK(req.GetHeader("x-custom-header") == "hello world");
  CHECK(req.GetHeader("X-CUSTOM-HEADER") == "hello world");
  CHECK(req.GetHeader("user-agent") == "te-test/1.0");
  CHECK(req.GetHeader("Missing").empty());
  CHECK(req.Headers().size() == 3);

  // Swap test.
  te::net::HttpRequest other;
  other.Swap(ctx.Request());
  CHECK(other.Path() == "/metrics");
  CHECK(other.GetHeader("host") == "127.0.0.1:8080");
  CHECK(ctx.Request().Method() == te::net::HttpRequest::kInvalid);
}

void TestPostBodyOneShotAndChunked() {
  const std::string body_with_nul =
      std::string("{\"order_id\":12345,\"symbol\":\"AAPL\",\"qty\":100}\n") +
      std::string("\0", 1) + "binary-tail";
  const std::string raw =
      "POST /api/orders HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Content-Type: application/octet-stream\r\n"
      "cOnTeNt-LeNgTh: " +
      std::to_string(body_with_nul.size()) +
      "\r\n"
      "\r\n" +
      body_with_nul;

  // 1) One-shot parse.
  {
    te::net::HttpContext ctx;
    te::net::Buffer buf;
    buf.Append(raw);
    CHECK(ctx.ParseRequest(&buf, te::net::Timestamp::Now()));
    CHECK(ctx.GotAll());
    CHECK(buf.ReadableBytes() == 0);
    CHECK(ctx.Request().Method() == te::net::HttpRequest::kPost);
    CHECK(ctx.Request().Path() == "/api/orders");
    CHECK(ctx.Request().GetHeader("content-length") ==
          std::to_string(body_with_nul.size()));
    CHECK(ctx.Request().Body() == body_with_nul);
  }

  // 2) Byte-by-byte parse.
  {
    te::net::HttpContext ctx;
    te::net::Buffer buf;
    const te::net::Timestamp ts = te::net::Timestamp::Now();
    for (size_t i = 0; i < raw.size(); ++i) {
      buf.Append(&raw[i], 1);
      CHECK(ctx.ParseRequest(&buf, ts));
      if (i + 1 < raw.size()) {
        CHECK(!ctx.GotAll());
      } else {
        CHECK(ctx.GotAll());
      }
    }
    CHECK(buf.ReadableBytes() == 0);
    CHECK(ctx.Request().Body() == body_with_nul);
  }

  // 3) Random chunked parse across multiple seeds.
  for (uint32_t seed = 1; seed <= 5; ++seed) {
    std::mt19937 rng(seed);
    std::uniform_int_distribution<size_t> dist(1, 7);
    te::net::HttpContext ctx;
    te::net::Buffer buf;
    size_t offset = 0;
    while (offset < raw.size()) {
      const size_t chunk = std::min(dist(rng), raw.size() - offset);
      buf.Append(raw.data() + offset, chunk);
      offset += chunk;
      CHECK(ctx.ParseRequest(&buf, te::net::Timestamp::Now()));
      if (offset < raw.size()) {
        CHECK(!ctx.GotAll());
      }
    }
    CHECK(ctx.GotAll());
    CHECK(buf.ReadableBytes() == 0);
    CHECK(ctx.Request().Body() == body_with_nul);
  }
}

void TestPostZeroContentLength() {
  te::net::HttpContext ctx;
  te::net::Buffer buf;
  buf.Append(
      "POST /empty HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Content-Length: 0\r\n"
      "\r\n");

  CHECK(ctx.ParseRequest(&buf, te::net::Timestamp::Now()));
  CHECK(ctx.GotAll());
  CHECK(ctx.Request().Method() == te::net::HttpRequest::kPost);
  CHECK(ctx.Request().Body().empty());
  CHECK(ctx.Request().GetHeader("Content-Length") == "0");
}

void TestDuplicateAndInvalidContentLength() {
  // Identical duplicate Content-Length is allowed per RFC 7230.
  {
    te::net::HttpContext ctx;
    te::net::Buffer buf;
    buf.Append(
        "POST /ok HTTP/1.1\r\n"
        "Content-Length: 4\r\n"
        "content-length: 4\r\n"
        "\r\n"
        "ping");
    CHECK(ctx.ParseRequest(&buf, te::net::Timestamp::Now()));
    CHECK(ctx.GotAll());
    CHECK(ctx.Request().Body() == "ping");
  }

  const std::vector<std::string> bad_requests = {
      // Non-numeric
      "POST /a HTTP/1.1\r\nContent-Length: abc\r\n\r\n",
      // Negative
      "POST /a HTTP/1.1\r\nContent-Length: -5\r\n\r\n",
      // Plus sign
      "POST /a HTTP/1.1\r\nContent-Length: +5\r\n\r\n",
      // Internal junk / whitespace
      "POST /a HTTP/1.1\r\nContent-Length: 12 34\r\n\r\n",
      "POST /a HTTP/1.1\r\nContent-Length: 12x\r\n\r\n",
      // Empty value
      "POST /a HTTP/1.1\r\nContent-Length: \r\n\r\n",
      // Overflow
      "POST /a HTTP/1.1\r\nContent-Length: 999999999999999999999999999999\r\n\r\n",
      // Conflicting duplicate Content-Length
      "POST /a HTTP/1.1\r\nContent-Length: 4\r\nContent-Length: 5\r\n\r\nhello",
  };

  for (const auto& raw : bad_requests) {
    te::net::HttpContext ctx;
    te::net::Buffer buf;
    buf.Append(raw);
    CHECK(!ctx.ParseRequest(&buf, te::net::Timestamp::Now()));
  }

  // Exceeding configurable max_body_size.
  {
    te::net::HttpContext ctx(10);
    te::net::Buffer buf;
    buf.Append(
        "POST /big HTTP/1.1\r\n"
        "Content-Length: 11\r\n"
        "\r\n"
        "12345678901");
    CHECK(!ctx.ParseRequest(&buf, te::net::Timestamp::Now()));
  }
}

void TestMalformedRequestsAndLimits() {
  const std::vector<std::string> bad_requests = {
      // Unknown method
      "TRACE / HTTP/1.1\r\n\r\n",
      "FETCH / HTTP/1.1\r\n\r\n",
      // Empty method / leading space
      " / HTTP/1.1\r\n\r\n",
      // Empty path
      "GET  HTTP/1.1\r\n\r\n",
      "GET ?a=1 HTTP/1.1\r\n\r\n",
      // Bad HTTP version
      "GET / HTTP/2.0\r\n\r\n",
      "GET / HTTP/1.2\r\n\r\n",
      "GET / HTTP/1.1 extra\r\n\r\n",
      // Missing colon in header
      "GET / HTTP/1.1\r\nBadHeader\r\n\r\n",
      // Empty header name
      "GET / HTTP/1.1\r\n: value\r\n\r\n",
      // Invalid character (space) in header name
      "GET / HTTP/1.1\r\nBad Header: value\r\n\r\n",
      // Bare CR in request line / header
      std::string("GET /a\rb HTTP/1.1\r\n\r\n"),
      std::string("GET / HTTP/1.1\r\nX-A: b\rc\r\n\r\n"),
      // Bare LF in request line / header
      std::string("GET /a\nb HTTP/1.1\r\n\r\n"),
      std::string("GET / HTTP/1.1\r\nX-A: b\nc\r\n\r\n"),
      // NUL in request line / header
      std::string("GET /a\0b HTTP/1.1\r\n\r\n", 21),
      std::string("GET / HTTP/1.1\r\nX-A: b\0c\r\n\r\n", 28),
      // Unsupported Transfer-Encoding (request smuggling protection)
      "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
      "POST / HTTP/1.1\r\ntRaNsFeR-eNcOdInG: gzip, chunked\r\n\r\n",
  };

  for (const auto& raw : bad_requests) {
    te::net::HttpContext ctx;
    te::net::Buffer buf;
    buf.Append(raw);
    CHECK(!ctx.ParseRequest(&buf, te::net::Timestamp::Now()));
  }

  // Request line length limit.
  {
    te::net::HttpContext ctx;
    ctx.SetMaxRequestLineSize(16);
    te::net::Buffer buf;
    buf.Append("GET /very-long-path HTTP/1.1\r\n\r\n");
    CHECK(!ctx.ParseRequest(&buf, te::net::Timestamp::Now()));
  }

  // Oversized incomplete request line (no CRLF yet) rejected immediately.
  {
    te::net::HttpContext ctx;
    ctx.SetMaxRequestLineSize(16);
    te::net::Buffer buf;
    buf.Append("GET /0123456789abc");  // 18 bytes > 16 + 1, no CRLF
    CHECK(!ctx.ParseRequest(&buf, te::net::Timestamp::Now()));
  }

  // Exact request line length limit split between '\r' and '\n' succeeds.
  {
    te::net::HttpContext ctx;
    const std::string line = "GET / HTTP/1.1";  // 14 bytes
    ctx.SetMaxRequestLineSize(line.size());
    te::net::Buffer buf;
    buf.Append(line);
    buf.Append("\r");  // line.size() + 1 bytes, no CRLF yet
    CHECK(ctx.ParseRequest(&buf, te::net::Timestamp::Now()));
    CHECK(!ctx.GotAll());
    buf.Append("\n\r\n");
    CHECK(ctx.ParseRequest(&buf, te::net::Timestamp::Now()));
    CHECK(ctx.GotAll());
  }

  // Header line length limit.
  {
    te::net::HttpContext ctx;
    ctx.SetMaxHeaderLineSize(16);
    te::net::Buffer buf;
    buf.Append("GET / HTTP/1.1\r\nX-Long-Header: 1234567890\r\n\r\n");
    CHECK(!ctx.ParseRequest(&buf, te::net::Timestamp::Now()));
  }

  // Oversized incomplete header line (no CRLF yet) rejected immediately.
  {
    te::net::HttpContext ctx;
    ctx.SetMaxHeaderLineSize(16);
    te::net::Buffer buf;
    buf.Append("GET / HTTP/1.1\r\nX-Header: 12345678");
    CHECK(!ctx.ParseRequest(&buf, te::net::Timestamp::Now()));
  }

  // Header count limit.
  {
    te::net::HttpContext ctx;
    ctx.SetMaxHeaderCount(2);
    te::net::Buffer buf;
    buf.Append(
        "GET / HTTP/1.1\r\n"
        "A: 1\r\n"
        "B: 2\r\n"
        "C: 3\r\n"
        "\r\n");
    CHECK(!ctx.ParseRequest(&buf, te::net::Timestamp::Now()));
  }
}

void TestPipelinedRequestsInSingleBuffer() {
  te::net::HttpContext ctx;
  te::net::Buffer buf;
  buf.Append(
      "POST /echo HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Content-Length: 5\r\n"
      "\r\n"
      "hello"
      "GET /health?full=1 HTTP/1.0\r\n"
      "Connection: keep-alive\r\n"
      "\r\n");

  const te::net::Timestamp ts = te::net::Timestamp::Now();
  CHECK(ctx.ParseRequest(&buf, ts));
  CHECK(ctx.GotAll());
  CHECK(ctx.Request().Method() == te::net::HttpRequest::kPost);
  CHECK(ctx.Request().Path() == "/echo");
  CHECK(ctx.Request().Body() == "hello");
  CHECK(buf.ReadableBytes() > 0);

  ctx.Reset();
  CHECK(!ctx.GotAll());
  CHECK(ctx.ParseRequest(&buf, ts));
  CHECK(ctx.GotAll());
  CHECK(ctx.Request().Method() == te::net::HttpRequest::kGet);
  CHECK(ctx.Request().Version() == te::net::HttpRequest::kHttp10);
  CHECK(ctx.Request().Path() == "/health");
  CHECK(ctx.Request().Query() == "full=1");
  CHECK(ctx.Request().GetHeader("connection") == "keep-alive");
  CHECK(buf.ReadableBytes() == 0);
}

void TestHttpResponseSerialization() {
  {
    te::net::HttpResponse resp(false);
    resp.SetStatusCode(te::net::HttpResponse::k200Ok);
    resp.SetStatusMessage("OK");
    resp.SetContentType("text/plain");
    resp.AddHeader("X-Test", "123");
    // Attempt duplicate Content-Length / Connection headers; should be skipped.
    resp.AddHeader("content-length", "999");
    resp.AddHeader("CONNECTION", "close");
    resp.SetBody("pong");

    te::net::Buffer buf;
    resp.AppendToBuffer(&buf);
    const std::string wire = buf.RetrieveAllAsString();
    CHECK(wire ==
          "HTTP/1.1 200 OK\r\n"
          "Connection: keep-alive\r\n"
          "Content-Length: 4\r\n"
          "Content-Type: text/plain\r\n"
          "X-Test: 123\r\n"
          "\r\n"
          "pong");
  }

  {
    te::net::HttpResponse resp(true);
    resp.SetStatusCode(te::net::HttpResponse::k404NotFound);
    resp.SetBody("missing");

    te::net::Buffer buf;
    resp.AppendToBuffer(&buf);
    const std::string wire = buf.RetrieveAllAsString();
    CHECK(wire ==
          "HTTP/1.1 404 Not Found\r\n"
          "Connection: close\r\n"
          "Content-Length: 7\r\n"
          "\r\n"
          "missing");
  }

  // CRLF / NUL injection and invalid header-name rejection.
  {
    te::net::HttpResponse resp(false);
    resp.SetStatusCode(te::net::HttpResponse::k200Ok);
    CHECK(resp.SetStatusMessage("OK"));
    CHECK(!resp.SetStatusMessage("OK\r\nSet-Cookie: evil=1"));
    CHECK(!resp.SetStatusMessage("OK\nEvil"));
    CHECK(!resp.SetStatusMessage(std::string("OK\0Evil", 7)));
    CHECK(resp.StatusMessage() == "OK");

    CHECK(!resp.AddHeader("", "value"));
    CHECK(!resp.AddHeader("Bad Name", "value"));
    CHECK(!resp.AddHeader("Bad:Name", "value"));
    CHECK(!resp.AddHeader("X-Bad\r\nName", "value"));
    CHECK(!resp.AddHeader("X-Good", "val\r\nInjected: 1"));
    CHECK(!resp.AddHeader("X-Good", "val\nInjected"));
    CHECK(!resp.AddHeader("X-Good", std::string_view("val\0nul", 7)));
    CHECK(!resp.SetContentType("text/plain\r\nX-Evil: 1"));
    CHECK(resp.AddHeader("X-Safe", "ok"));
    resp.SetBody("hi");

    te::net::Buffer buf;
    resp.AppendToBuffer(&buf);
    const std::string wire = buf.RetrieveAllAsString();
    CHECK(wire ==
          "HTTP/1.1 200 OK\r\n"
          "Connection: keep-alive\r\n"
          "Content-Length: 2\r\n"
          "X-Safe: ok\r\n"
          "\r\n"
          "hi");
  }
}

void TestHttpServerSafeLoopTeardown(int num_threads) {
  te::net::EventLoop loop;
  std::atomic<int> request_count{0};

  te::net::HttpServer server(&loop, te::net::InetAddress(0, true, false),
                             "LoopTeardownHttpServer");
  server.SetThreadNum(num_threads);
  server.SetHttpCallback([&](const te::net::HttpRequest& req,
                             te::net::HttpResponse* resp) {
    request_count.fetch_add(1, std::memory_order_relaxed);
    if (req.Method() == te::net::HttpRequest::kGet && req.Path() == "/health") {
      resp->SetStatusCode(te::net::HttpResponse::k200Ok);
      resp->SetContentType("text/plain");
      resp->SetBody("ok");
    } else if (req.Method() == te::net::HttpRequest::kPost &&
               req.Path() == "/echo") {
      resp->SetStatusCode(te::net::HttpResponse::k200Ok);
      resp->SetContentType("application/octet-stream");
      resp->SetBody(req.Body());
    } else {
      resp->SetStatusCode(te::net::HttpResponse::k404NotFound);
      resp->SetBody("not found");
    }
  });

  int saved_errno = 0;
  CHECK(server.Start(&saved_errno));
  CHECK(saved_errno == 0);
  const uint16_t port = server.LocalAddress().Port();
  CHECK(port > 0);
  CHECK(server.GetLoop() == &loop);

  std::atomic<bool> done{false};
  std::thread client([&]() {
    // 1) Keep-Alive reuse: two GET /health requests on same TCP connection.
    {
      const int fd = ConnectLoopback(port);
      CHECK(fd >= 0);
      std::string leftover;
      std::string status;
      te::net::Buffer hdrs;
      std::string body;

      CHECK(WriteAll(fd, "GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n"));
      CHECK(ReadOneHttpResponse(fd, &leftover, &status, &hdrs, &body));
      CHECK(status == "HTTP/1.1 200 OK");
      CHECK(body == "ok");
      CHECK(hdrs.ToStringView().find("Connection: keep-alive") !=
            std::string_view::npos);

      CHECK(WriteAll(fd, "GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n"));
      CHECK(ReadOneHttpResponse(fd, &leftover, &status, &hdrs, &body));
      CHECK(status == "HTTP/1.1 200 OK");
      CHECK(body == "ok");

      // 2) Split POST /echo on same keep-alive connection.
      const std::string payload = "hello-split-body-0123456789";
      const std::string post_head =
          "POST /echo HTTP/1.1\r\n"
          "Host: localhost\r\n"
          "Content-Length: " +
          std::to_string(payload.size()) + "\r\n\r\n";
      CHECK(WriteAll(fd, post_head.substr(0, 12)));
      ::usleep(5000);
      CHECK(WriteAll(fd, post_head.substr(12)));
      ::usleep(5000);
      CHECK(WriteAll(fd, payload.substr(0, 7)));
      ::usleep(5000);
      CHECK(WriteAll(fd, payload.substr(7)));

      CHECK(ReadOneHttpResponse(fd, &leftover, &status, &hdrs, &body));
      CHECK(status == "HTTP/1.1 200 OK");
      CHECK(body == payload);

      // 3) Pipelined POST + GET in one write.
      const std::string pipelined =
          "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 3\r\n\r\nabc"
          "GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n";
      CHECK(WriteAll(fd, pipelined));
      CHECK(ReadOneHttpResponse(fd, &leftover, &status, &hdrs, &body));
      CHECK(status == "HTTP/1.1 200 OK");
      CHECK(body == "abc");
      CHECK(ReadOneHttpResponse(fd, &leftover, &status, &hdrs, &body));
      CHECK(status == "HTTP/1.1 200 OK");
      CHECK(body == "ok");

      te::net::sockets::Close(fd);
    }

    // 4) Malformed request -> 400 Bad Request and server closes connection.
    {
      const int fd = ConnectLoopback(port);
      CHECK(fd >= 0);
      std::string leftover;
      std::string status;
      te::net::Buffer hdrs;
      std::string body;

      CHECK(WriteAll(fd, "BAD_METHOD / HTTP/1.1\r\n\r\n"));
      CHECK(ReadOneHttpResponse(fd, &leftover, &status, &hdrs, &body));
      CHECK(status == "HTTP/1.1 400 Bad Request");
      CHECK(body.empty());
      CHECK(hdrs.ToStringView().find("Connection: close") !=
            std::string_view::npos);
      CHECK(WaitForEof(fd));
      te::net::sockets::Close(fd);
    }

    // 5) Connection: close -> server responds and closes connection.
    {
      const int fd = ConnectLoopback(port);
      CHECK(fd >= 0);
      std::string leftover;
      std::string status;
      te::net::Buffer hdrs;
      std::string body;

      CHECK(WriteAll(fd,
                     "GET /health HTTP/1.1\r\n"
                     "Host: localhost\r\n"
                     "Connection: ClOsE\r\n"
                     "\r\n"));
      CHECK(ReadOneHttpResponse(fd, &leftover, &status, &hdrs, &body));
      CHECK(status == "HTTP/1.1 200 OK");
      CHECK(body == "ok");
      CHECK(hdrs.ToStringView().find("Connection: close") !=
            std::string_view::npos);
      CHECK(WaitForEof(fd));
      te::net::sockets::Close(fd);
    }

    // 6) Transfer-Encoding: chunked -> 400 Bad Request and server closes.
    {
      const int fd = ConnectLoopback(port);
      CHECK(fd >= 0);
      std::string leftover;
      std::string status;
      te::net::Buffer hdrs;
      std::string body;

      CHECK(WriteAll(
          fd, "POST /echo HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n"));
      CHECK(ReadOneHttpResponse(fd, &leftover, &status, &hdrs, &body));
      CHECK(status == "HTTP/1.1 400 Bad Request");
      CHECK(body.empty());
      CHECK(hdrs.ToStringView().find("Connection: close") !=
            std::string_view::npos);
      CHECK(WaitForEof(fd));
      te::net::sockets::Close(fd);
    }

    // 7) HTTP/1.0 default-close.
    {
      const int fd = ConnectLoopback(port);
      CHECK(fd >= 0);
      std::string leftover;
      std::string status;
      te::net::Buffer hdrs;
      std::string body;

      CHECK(WriteAll(fd, "GET /health HTTP/1.0\r\nHost: localhost\r\n\r\n"));
      CHECK(ReadOneHttpResponse(fd, &leftover, &status, &hdrs, &body));
      CHECK(status == "HTTP/1.1 200 OK");
      CHECK(body == "ok");
      CHECK(hdrs.ToStringView().find("Connection: close") !=
            std::string_view::npos);
      CHECK(WaitForEof(fd));
      te::net::sockets::Close(fd);
    }

    // 8) HTTP/1.0 with Connection: keep-alive stays open for a second request.
    {
      const int fd = ConnectLoopback(port);
      CHECK(fd >= 0);
      std::string leftover;
      std::string status;
      te::net::Buffer hdrs;
      std::string body;

      CHECK(WriteAll(fd,
                     "GET /health HTTP/1.0\r\n"
                     "Host: localhost\r\n"
                     "Connection: keep-alive\r\n"
                     "\r\n"));
      CHECK(ReadOneHttpResponse(fd, &leftover, &status, &hdrs, &body));
      CHECK(status == "HTTP/1.1 200 OK");
      CHECK(body == "ok");
      CHECK(hdrs.ToStringView().find("Connection: keep-alive") !=
            std::string_view::npos);

      CHECK(WriteAll(fd, "GET /health HTTP/1.0\r\nHost: localhost\r\n\r\n"));
      CHECK(ReadOneHttpResponse(fd, &leftover, &status, &hdrs, &body));
      CHECK(status == "HTTP/1.1 200 OK");
      CHECK(body == "ok");
      CHECK(hdrs.ToStringView().find("Connection: close") !=
            std::string_view::npos);
      CHECK(WaitForEof(fd));
      te::net::sockets::Close(fd);
    }

    // 9) Pipelined requests where the first has Connection: close; second
    // request must NOT be dispatched.
    {
      const int fd = ConnectLoopback(port);
      CHECK(fd >= 0);
      std::string leftover;
      std::string status;
      te::net::Buffer hdrs;
      std::string body;

      CHECK(WriteAll(fd,
                     "GET /health HTTP/1.1\r\n"
                     "Host: localhost\r\n"
                     "Connection: close\r\n"
                     "\r\n"
                     "GET /health HTTP/1.1\r\n"
                     "Host: localhost\r\n"
                     "\r\n"));
      CHECK(ReadOneHttpResponse(fd, &leftover, &status, &hdrs, &body));
      CHECK(status == "HTTP/1.1 200 OK");
      CHECK(body == "ok");
      CHECK(hdrs.ToStringView().find("Connection: close") !=
            std::string_view::npos);
      CHECK(leftover.empty());
      CHECK(WaitForEof(fd));
      te::net::sockets::Close(fd);
    }

    done.store(true, std::memory_order_release);
    loop.RunInLoop([&loop]() { loop.Quit(); });
  });

  loop.Loop();
  client.join();
  CHECK(done.load(std::memory_order_acquire));
  CHECK(request_count.load(std::memory_order_relaxed) == 10);
}

}  // namespace

int main() {
  TestGetRequestAndHeaders();
  TestPostBodyOneShotAndChunked();
  TestPostZeroContentLength();
  TestDuplicateAndInvalidContentLength();
  TestMalformedRequestsAndLimits();
  TestPipelinedRequestsInSingleBuffer();
  TestHttpResponseSerialization();
  TestHttpServerSafeLoopTeardown(0);
  TestHttpServerSafeLoopTeardown(2);
  return failures.load(std::memory_order_relaxed) == 0 ? 0 : 1;
}
