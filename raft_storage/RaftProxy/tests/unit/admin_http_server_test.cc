#include "raftproxy/admin/admin_http_server.h"

#if RAFTPROXY_ENABLE_ADMIN_HTTP

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <fstream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "te/net/event_loop.h"
#include "te/net/event_loop_thread.h"

namespace raftproxy {
namespace {

int ConnectTo(std::uint16_t port) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return -1;
  }
  timeval timeout{};
  timeout.tv_sec = 2;
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  ::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&address),
                sizeof(address)) != 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

bool WriteAll(int fd, std::string_view data) {
  std::size_t written = 0;
  while (written < data.size()) {
    const ssize_t count = ::send(fd, data.data() + written,
                                 data.size() - written, MSG_NOSIGNAL);
    if (count <= 0) {
      return false;
    }
    written += static_cast<std::size_t>(count);
  }
  return true;
}

struct RawResponse {
  int status = -1;
  std::string status_message;
  std::string status_line;
  std::map<std::string, std::string> headers;
  std::string body;
};

std::string Trim(std::string value) {
  std::size_t begin = 0;
  while (begin < value.size() &&
         (value[begin] == ' ' || value[begin] == '\t')) {
    ++begin;
  }
  std::size_t end = value.size();
  while (end > begin && (value[end - 1] == ' ' || value[end - 1] == '\t')) {
    --end;
  }
  return value.substr(begin, end - begin);
}

std::string LowerAscii(std::string value) {
  for (char& c : value) {
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  return value;
}

class HttpClient {
 public:
  explicit HttpClient(std::uint16_t port) : fd_(ConnectTo(port)) {}
  ~HttpClient() {
    if (fd_ >= 0) {
      ::close(fd_);
    }
  }

  bool valid() const { return fd_ >= 0; }

  bool Send(std::string_view data) {
    return fd_ >= 0 && WriteAll(fd_, data);
  }

  RawResponse ReadResponse() {
    RawResponse response;
    std::size_t header_end = std::string::npos;
    while (true) {
      header_end = buffer_.find("\r\n\r\n");
      if (header_end != std::string::npos) {
        break;
      }
      if (!Fill()) {
        return response;
      }
    }

    const std::string head = buffer_.substr(0, header_end);
    buffer_.erase(0, header_end + 4);

    const std::size_t first_line_end = head.find("\r\n");
    const std::string status_line =
        first_line_end == std::string::npos ? head
                                            : head.substr(0, first_line_end);
    response.status_line = status_line;
    const std::size_t space1 = status_line.find(' ');
    if (space1 != std::string::npos) {
      const std::size_t space2 = status_line.find(' ', space1 + 1);
      const std::string code =
          status_line.substr(space1 + 1,
                             space2 == std::string::npos
                                 ? std::string::npos
                                 : space2 - space1 - 1);
      try {
        response.status = std::stoi(code);
      } catch (...) {
        response.status = -1;
      }
      if (space2 != std::string::npos) {
        response.status_message = status_line.substr(space2 + 1);
      }
    }

    std::size_t pos = first_line_end == std::string::npos
                          ? head.size()
                          : first_line_end + 2;
    while (pos < head.size()) {
      const std::size_t line_end = head.find("\r\n", pos);
      const std::string line =
          head.substr(pos, line_end == std::string::npos
                               ? std::string::npos
                               : line_end - pos);
      const std::size_t colon = line.find(':');
      if (colon != std::string::npos) {
        response.headers[LowerAscii(Trim(line.substr(0, colon)))] =
            Trim(line.substr(colon + 1));
      }
      if (line_end == std::string::npos) {
        break;
      }
      pos = line_end + 2;
    }

    std::size_t content_length = 0;
    const auto length_it = response.headers.find("content-length");
    if (length_it != response.headers.end()) {
      try {
        content_length = static_cast<std::size_t>(
            std::stoull(length_it->second));
      } catch (...) {
        content_length = 0;
      }
    }
    while (buffer_.size() < content_length) {
      if (!Fill()) {
        break;
      }
    }
    response.body = buffer_.substr(0, content_length);
    if (buffer_.size() >= content_length) {
      buffer_.erase(0, content_length);
    }
    return response;
  }

 private:
  bool Fill() {
    char data[4096];
    const ssize_t count = ::recv(fd_, data, sizeof(data), 0);
    if (count <= 0) {
      return false;
    }
    buffer_.append(data, static_cast<std::size_t>(count));
    return true;
  }

  int fd_ = -1;
  std::string buffer_;
};

std::size_t CountThreads() {
  std::ifstream in("/proc/self/status");
  std::string line;
  while (std::getline(in, line)) {
    if (line.rfind("Threads:", 0) == 0) {
      try {
        return static_cast<std::size_t>(std::stoul(line.substr(8)));
      } catch (...) {
        return 0;
      }
    }
  }
  return 0;
}

template <typename Predicate>
bool WaitUntil(Predicate predicate, int timeout_ms = 3000) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (!predicate()) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return true;
}

// 在指定 EventLoop 线程同步执行 fn，并等待完成。
template <typename Fn>
void RunSyncOnLoop(te::net::EventLoop* loop, Fn&& fn) {
  std::mutex mutex;
  std::condition_variable cv;
  bool done = false;
  std::exception_ptr error;
  loop->QueueInLoop(
      [&mutex, &cv, &done, &error, fn = std::forward<Fn>(fn)]() mutable {
        try {
          fn();
        } catch (...) {
          error = std::current_exception();
        }
        {
          std::lock_guard<std::mutex> lock(mutex);
          done = true;
          cv.notify_all();
        }
      });
  std::unique_lock<std::mutex> lock(mutex);
  cv.wait(lock, [&done] { return done; });
  if (error) {
    std::rethrow_exception(error);
  }
}

AdminHttpServerOptions DefaultOptions() {
  AdminHttpServerOptions options;
  options.listen_ip = "127.0.0.1";
  options.port = 0;
  return options;
}

AdminHttpResponse JsonResponse(std::string body, int status = 200,
                               std::string message = "OK") {
  AdminHttpResponse response;
  response.status_code = status;
  response.status_message = std::move(message);
  response.body = std::move(body);
  return response;
}

TEST(AdminHttpServerTest, EscapeJsonString) {
  std::string input = "a\"b\\c";
  input.push_back('\b');
  input.push_back('\f');
  input.push_back('\n');
  input.push_back('\r');
  input.push_back('\t');
  input.push_back('\x00');
  input.push_back('\x1f');
  input += "中文";
  const std::string expected =
      "a\\\"b\\\\c\\b\\f\\n\\r\\t\\u0000\\u001f中文";
  EXPECT_EQ(EscapeJsonString(input), expected);
  EXPECT_EQ(EscapeJsonString("plain"), "plain");
}

TEST(AdminHttpServerTest, RouteReturns200JsonAndSupportsKeepAlive) {
  AdminHttpServer server(DefaultOptions());
  ASSERT_TRUE(server.RegisterGetRoute(
      "/health", [](const AdminHttpRequest&) {
        return JsonResponse("{\"status\":\"ok\"}");
      }));

  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;
  ASSERT_TRUE(server.IsRunning());
  ASSERT_GT(server.Port(), 0);

  HttpClient client(server.Port());
  ASSERT_TRUE(client.valid());
  ASSERT_TRUE(client.Send(
      "GET /health?verbose=1 HTTP/1.1\r\nHost: localhost\r\n"
      "Connection: keep-alive\r\n\r\n"));
  const RawResponse first = client.ReadResponse();
  EXPECT_EQ(first.status, 200);
  EXPECT_EQ(first.status_line, "HTTP/1.1 200 OK");
  const auto content_type = first.headers.find("content-type");
  ASSERT_NE(content_type, first.headers.end());
  EXPECT_NE(content_type->second.find("application/json"),
            std::string::npos);
  EXPECT_EQ(first.body, "{\"status\":\"ok\"}");

  // 同一连接上的第二个请求验证 Keep-Alive。
  ASSERT_TRUE(client.Send(
      "GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n"));
  const RawResponse second = client.ReadResponse();
  EXPECT_EQ(second.status, 200);
  EXPECT_EQ(second.body, "{\"status\":\"ok\"}");
  server.Stop();
}

TEST(AdminHttpServerTest, UnknownPathReturns404Json) {
  AdminHttpServer server(DefaultOptions());
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  HttpClient client(server.Port());
  ASSERT_TRUE(client.valid());
  ASSERT_TRUE(client.Send(
      "GET /missing HTTP/1.1\r\nHost: localhost\r\n\r\n"));
  const RawResponse response = client.ReadResponse();
  EXPECT_EQ(response.status, 404);
  EXPECT_EQ(response.status_message, "Not Found");
  const auto content_type = response.headers.find("content-type");
  ASSERT_NE(content_type, response.headers.end());
  EXPECT_EQ(content_type->second, "application/json; charset=utf-8");
  EXPECT_EQ(response.body, "{\"error\":\"not found\"}");
  server.Stop();
}

TEST(AdminHttpServerTest, MethodMismatchReturns405WithAllow) {
  AdminHttpServer server(DefaultOptions());
  ASSERT_TRUE(server.RegisterGetRoute(
      "/read", [](const AdminHttpRequest&) {
        return JsonResponse("{\"ok\":true}");
      }));
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  HttpClient client(server.Port());
  ASSERT_TRUE(client.valid());
  ASSERT_TRUE(client.Send(
      "POST /read HTTP/1.1\r\nHost: localhost\r\n"
      "Content-Length: 0\r\n\r\n"));
  const RawResponse post = client.ReadResponse();
  EXPECT_EQ(post.status, 405);
  EXPECT_EQ(post.status_line, "HTTP/1.1 405 Method Not Allowed");
  const auto post_allow = post.headers.find("allow");
  ASSERT_NE(post_allow, post.headers.end());
  EXPECT_EQ(post_allow->second, "GET");
  EXPECT_EQ(post.body, "{\"error\":\"method not allowed\"}");

  ASSERT_TRUE(client.Send(
      "DELETE /read HTTP/1.1\r\nHost: localhost\r\n\r\n"));
  const RawResponse del = client.ReadResponse();
  EXPECT_EQ(del.status, 405);
  const auto del_allow = del.headers.find("allow");
  ASSERT_NE(del_allow, del.headers.end());
  EXPECT_EQ(del_allow->second, "GET");
  EXPECT_EQ(del.body, "{\"error\":\"method not allowed\"}");
  server.Stop();
}

TEST(AdminHttpServerTest, ParserUnsupportedMethodsReturn400) {
  AdminHttpServer server(DefaultOptions());
  ASSERT_TRUE(server.RegisterGetRoute(
      "/read", [](const AdminHttpRequest&) {
        return JsonResponse("{\"ok\":true}");
      }));
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  for (const char* method : {"PATCH", "TRACE"}) {
    HttpClient client(server.Port());
    ASSERT_TRUE(client.valid());
    const std::string request = std::string(method) +
                                " /read HTTP/1.1\r\nHost: localhost\r\n"
                                "Content-Length: 0\r\n\r\n";
    ASSERT_TRUE(client.Send(request));
    const RawResponse response = client.ReadResponse();
    EXPECT_EQ(response.status, 400) << method;
    EXPECT_EQ(response.status_message, "Bad Request") << method;
  }
  server.Stop();
}

TEST(AdminHttpServerTest, HandlerExceptionReturns500AndServerStaysAlive) {
  AdminHttpServer server(DefaultOptions());
  ASSERT_TRUE(server.RegisterGetRoute(
      "/boom", [](const AdminHttpRequest&) -> AdminHttpResponse {
        throw std::runtime_error("boom");
      }));
  ASSERT_TRUE(server.RegisterGetRoute(
      "/health", [](const AdminHttpRequest&) {
        return JsonResponse("{\"status\":\"ok\"}");
      }));
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  HttpClient client(server.Port());
  ASSERT_TRUE(client.valid());
  ASSERT_TRUE(client.Send("GET /boom HTTP/1.1\r\nHost: localhost\r\n\r\n"));
  const RawResponse failed = client.ReadResponse();
  EXPECT_EQ(failed.status, 500);
  EXPECT_EQ(failed.status_line, "HTTP/1.1 500 Internal Server Error");
  EXPECT_EQ(failed.body, "{\"error\":\"internal server error\"}");

  ASSERT_TRUE(client.Send("GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n"));
  const RawResponse healthy = client.ReadResponse();
  EXPECT_EQ(healthy.status, 200);
  EXPECT_EQ(healthy.body, "{\"status\":\"ok\"}");
  server.Stop();
}

TEST(AdminHttpServerTest, RegisterRouteValidation) {
  AdminHttpServer server(DefaultOptions());
  auto handler = [](const AdminHttpRequest&) {
    return JsonResponse("{\"ok\":true}");
  };
  EXPECT_FALSE(server.RegisterRoute("", "GET", handler));
  EXPECT_FALSE(server.RegisterRoute("no-slash", "GET", handler));
  EXPECT_FALSE(server.RegisterRoute("/x", "PATCH", handler));
  EXPECT_FALSE(server.RegisterRoute("/x", "get", handler));
  EXPECT_FALSE(server.RegisterRoute("/x", "GET", AdminHttpServer::RouteHandler{}));
  EXPECT_TRUE(server.RegisterRoute("/x", "GET", handler));
  EXPECT_FALSE(server.RegisterRoute("/x", "GET", handler));
  EXPECT_TRUE(server.RegisterRoute("/x", "POST", handler));

  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;
  EXPECT_FALSE(server.RegisterRoute("/after", "GET", handler));
  EXPECT_FALSE(server.RegisterGetRoute("/after", handler));

  // 同一路径多方法时 Allow 应按字典序输出。
  HttpClient client(server.Port());
  ASSERT_TRUE(client.valid());
  ASSERT_TRUE(client.Send(
      "DELETE /x HTTP/1.1\r\nHost: localhost\r\n\r\n"));
  const RawResponse response = client.ReadResponse();
  EXPECT_EQ(response.status, 405);
  const auto allow = response.headers.find("allow");
  ASSERT_NE(allow, response.headers.end());
  EXPECT_EQ(allow->second, "GET, POST");
  server.Stop();
}

TEST(AdminHttpServerTest, StopIsIdempotentAndNonRestartable) {
  {
    AdminHttpServer unstarted(DefaultOptions());
    unstarted.Stop();
    unstarted.Stop();
    EXPECT_FALSE(unstarted.IsRunning());
    EXPECT_EQ(unstarted.Port(), 0);
  }

  AdminHttpServer server(DefaultOptions());
  ASSERT_TRUE(server.RegisterGetRoute(
      "/ping", [](const AdminHttpRequest&) {
        return JsonResponse("{\"pong\":true}");
      }));
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;
  const std::uint16_t port = server.Port();
  EXPECT_FALSE(server.Start(&error));
  server.Stop();
  EXPECT_FALSE(server.IsRunning());
  EXPECT_EQ(server.Port(), 0);
  EXPECT_EQ(ConnectTo(port), -1);
  server.Stop();
  EXPECT_FALSE(server.Start(&error));
}


TEST(AdminHttpServerTest, DefaultOptionsListenIpIsLoopback) {
  AdminHttpServerOptions options;
  EXPECT_EQ(options.listen_ip, "127.0.0.1");
  EXPECT_EQ(options.port, 0);
  EXPECT_EQ(options.io_threads, 0);
}

TEST(AdminHttpServerTest, RequestQueryBodyAndExtraHeadersAreApplied) {
  AdminHttpServer server(DefaultOptions());
  ASSERT_TRUE(server.RegisterRoute(
      "/echo", "POST", [](const AdminHttpRequest& request) {
        AdminHttpResponse response =
            JsonResponse(request.query + "|" + request.body);
        response.extra_headers["X-Test"] = "ok";
        response.extra_headers["X-Bad"] = "value\r\nInjected: 1";
        return response;
      }));
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  HttpClient client(server.Port());
  ASSERT_TRUE(client.valid());
  ASSERT_TRUE(client.Send(
      "POST /echo?verbose=1 HTTP/1.1\r\nHost: localhost\r\n"
      "Content-Length: 5\r\n\r\nhello"));
  const RawResponse response = client.ReadResponse();
  EXPECT_EQ(response.status, 200);
  EXPECT_EQ(response.body, "verbose=1|hello");
  const auto test_header = response.headers.find("x-test");
  ASSERT_NE(test_header, response.headers.end());
  EXPECT_EQ(test_header->second, "ok");
  EXPECT_EQ(response.headers.find("x-bad"), response.headers.end());
  EXPECT_EQ(response.headers.find("injected"), response.headers.end());
  server.Stop();
}

TEST(AdminHttpServerTest, OutOfRangeStatusCodeFallsBackTo500) {
  AdminHttpServer server(DefaultOptions());
  ASSERT_TRUE(server.RegisterGetRoute(
      "/high", [](const AdminHttpRequest&) {
        return JsonResponse("{\"ok\":false}", 600, "Custom");
      }));
  ASSERT_TRUE(server.RegisterGetRoute(
      "/low", [](const AdminHttpRequest&) {
        return JsonResponse("{\"ok\":false}", -1, "");
      }));
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  HttpClient client(server.Port());
  ASSERT_TRUE(client.valid());
  ASSERT_TRUE(client.Send("GET /high HTTP/1.1\r\nHost: localhost\r\n\r\n"));
  const RawResponse high = client.ReadResponse();
  EXPECT_EQ(high.status, 500);
  EXPECT_EQ(high.status_message, "Internal Server Error");

  ASSERT_TRUE(client.Send("GET /low HTTP/1.1\r\nHost: localhost\r\n\r\n"));
  const RawResponse low = client.ReadResponse();
  EXPECT_EQ(low.status, 500);
  EXPECT_EQ(low.status_message, "Internal Server Error");
  server.Stop();
}

TEST(AdminHttpServerTest, IoThreadsServeConcurrentRequests) {
  AdminHttpServerOptions options = DefaultOptions();
  options.io_threads = 2;
  AdminHttpServer server(options);
  ASSERT_TRUE(server.RegisterGetRoute(
      "/ping", [](const AdminHttpRequest&) {
        return JsonResponse("{\"pong\":true}");
      }));
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;
  ASSERT_TRUE(server.IsRunning());

  constexpr int kClientThreads = 4;
  constexpr int kRequestsPerThread = 4;
  std::atomic<int> failures{0};
  std::vector<std::thread> clients;
  clients.reserve(kClientThreads);
  for (int i = 0; i < kClientThreads; ++i) {
    clients.emplace_back([&, port = server.Port()] {
      HttpClient client(port);
      if (!client.valid()) {
        failures.fetch_add(1);
        return;
      }
      for (int j = 0; j < kRequestsPerThread; ++j) {
        if (!client.Send(
                "GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n")) {
          failures.fetch_add(1);
          return;
        }
        const RawResponse response = client.ReadResponse();
        if (response.status != 200 || response.body != "{\"pong\":true}") {
          failures.fetch_add(1);
          return;
        }
      }
    });
  }
  for (auto& client : clients) {
    client.join();
  }
  EXPECT_EQ(failures.load(), 0);
  server.Stop();
}

TEST(AdminHttpServerTest, StopFromIoWorkerThreadThrowsWithoutDeadlock) {
  AdminHttpServerOptions options = DefaultOptions();
  options.io_threads = 2;
  AdminHttpServer server(options);
  const std::thread::id main_thread_id = std::this_thread::get_id();
  std::atomic<bool> ran_on_worker{false};
  std::atomic<bool> threw_logic_error{false};
  ASSERT_TRUE(server.RegisterRoute(
      "/self-stop", "POST", [&](const AdminHttpRequest&) {
        ran_on_worker.store(std::this_thread::get_id() != main_thread_id);
        try {
          server.Stop();
        } catch (const std::logic_error&) {
          threw_logic_error.store(true);
        }
        return JsonResponse("{\"stopped\":false}");
      }));
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  HttpClient client(server.Port());
  ASSERT_TRUE(client.valid());
  ASSERT_TRUE(client.Send(
      "POST /self-stop HTTP/1.1\r\nHost: localhost\r\n"
      "Content-Length: 0\r\n\r\n"));
  const RawResponse response = client.ReadResponse();
  EXPECT_EQ(response.status, 200);
  EXPECT_TRUE(ran_on_worker.load());
  EXPECT_TRUE(threw_logic_error.load());
  EXPECT_TRUE(server.IsRunning());
  server.Stop();
  EXPECT_FALSE(server.IsRunning());
}

TEST(AdminHttpServerTest, StartFailureCleansUpWithoutThreadLeak) {
  const std::size_t baseline_threads = CountThreads();
  {
    AdminHttpServerOptions options = DefaultOptions();
    options.listen_ip.clear();
    AdminHttpServer server(options);
    std::string error;
    EXPECT_FALSE(server.Start(&error));
    EXPECT_FALSE(error.empty());
    EXPECT_FALSE(server.IsRunning());
    EXPECT_EQ(server.Port(), 0);
  }
  {
    AdminHttpServerOptions options = DefaultOptions();
    options.io_threads = -1;
    AdminHttpServer server(options);
    std::string error;
    EXPECT_FALSE(server.Start(&error));
    EXPECT_FALSE(server.IsRunning());
    EXPECT_EQ(server.Port(), 0);
  }
  EXPECT_TRUE(WaitUntil(
      [&] { return CountThreads() <= baseline_threads; }));

  const int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(listen_fd, 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;
  ASSERT_EQ(
      ::bind(listen_fd, reinterpret_cast<sockaddr*>(&address),
             sizeof(address)),
      0);
  ASSERT_EQ(::listen(listen_fd, 1), 0);
  socklen_t address_len = sizeof(address);
  ASSERT_EQ(
      ::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&address),
                    &address_len),
      0);
  const std::uint16_t conflict_port = ntohs(address.sin_port);
  {
    AdminHttpServerOptions options = DefaultOptions();
    options.port = conflict_port;
    AdminHttpServer server(options);
    std::string error;
    EXPECT_FALSE(server.Start(&error));
    EXPECT_FALSE(error.empty());
    EXPECT_FALSE(server.IsRunning());
    EXPECT_EQ(server.Port(), 0);
  }
  ::close(listen_fd);
  EXPECT_TRUE(WaitUntil(
      [&] { return CountThreads() <= baseline_threads; }));
}

TEST(AdminHttpServerTest, DestructorStopsServerAndReleasesResources) {
  const std::size_t baseline_threads = CountThreads();
  std::uint16_t port = 0;
  {
    AdminHttpServer server(DefaultOptions());
    ASSERT_TRUE(server.RegisterGetRoute(
        "/ping", [](const AdminHttpRequest&) {
          return JsonResponse("{\"pong\":true}");
        }));
    std::string error;
    ASSERT_TRUE(server.Start(&error)) << error;
    port = server.Port();
    HttpClient client(port);
    ASSERT_TRUE(client.valid());
    ASSERT_TRUE(client.Send("GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    ASSERT_EQ(client.ReadResponse().status, 200);
    // 不显式 Stop，交由析构函数自动停机。
  }
  EXPECT_TRUE(WaitUntil(
      [&] { return CountThreads() <= baseline_threads; }));
  EXPECT_EQ(ConnectTo(port), -1);
}

TEST(AdminHttpServerTest, StopFromAdminLoopThreadThrows) {
  AdminHttpServer server(DefaultOptions());
  ASSERT_TRUE(server.RegisterGetRoute(
      "/self-stop", [&server](const AdminHttpRequest&) {
        server.Stop();
        return JsonResponse("{\"stopped\":true}");
      }));
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  HttpClient client(server.Port());
  ASSERT_TRUE(client.valid());
  ASSERT_TRUE(client.Send(
      "GET /self-stop HTTP/1.1\r\nHost: localhost\r\n\r\n"));
  const RawResponse response = client.ReadResponse();
  // Stop 抛出的 logic_error 被 handler 兜底捕获并返回 500。
  EXPECT_EQ(response.status, 500);
  EXPECT_EQ(response.body, "{\"error\":\"internal server error\"}");
  EXPECT_TRUE(server.IsRunning());
  server.Stop();
}

TEST(AdminHttpServerTest, StartStopFromEventLoopThreadRepeatedly) {
  te::net::EventLoopThread outer(te::net::EventLoopThread::ThreadInitCallback(),
                                 "admin_test_outer");
  te::net::EventLoop* outer_loop = outer.StartLoop();
  ASSERT_NE(outer_loop, nullptr);
  const std::size_t baseline_threads = CountThreads();

  for (int round = 0; round < 5; ++round) {
    AdminHttpServer server(DefaultOptions());
    ASSERT_TRUE(server.RegisterGetRoute(
        "/ping", [](const AdminHttpRequest&) {
          return JsonResponse("{\"pong\":true}");
        }));
    std::string error;
    bool started = false;
    RunSyncOnLoop(outer_loop, [&] { started = server.Start(&error); });
    ASSERT_TRUE(started) << error;
    ASSERT_TRUE(server.IsRunning());
    const std::uint16_t port = server.Port();
    ASSERT_GT(port, 0);

    HttpClient client(port);
    ASSERT_TRUE(client.valid());
    ASSERT_TRUE(client.Send("GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    const RawResponse response = client.ReadResponse();
    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(response.body, "{\"pong\":true}");

    bool stopped = false;
    RunSyncOnLoop(outer_loop, [&] {
      server.Stop();
      stopped = true;
    });
    ASSERT_TRUE(stopped);
    EXPECT_FALSE(server.IsRunning());
    EXPECT_EQ(server.Port(), 0);
    EXPECT_EQ(ConnectTo(port), -1);
    EXPECT_TRUE(WaitUntil(
        [&] { return CountThreads() <= baseline_threads; }));
  }
}

}  // namespace
}  // namespace raftproxy

#endif  // RAFTPROXY_ENABLE_ADMIN_HTTP
