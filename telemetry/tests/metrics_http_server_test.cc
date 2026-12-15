#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <netinet/in.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#include <gtest/gtest.h>

#include "telemetry/metrics_http_server.h"

namespace {

std::string HttpRequest(std::uint16_t port,
                        std::string_view request) {
  const int socket_fd =
      ::socket(AF_INET, SOCK_STREAM, 0);
  if (socket_fd < 0) {
    return {};
  }

  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  (void)::inet_pton(
      AF_INET, "127.0.0.1", &address.sin_addr);
  if (::connect(
          socket_fd,
          reinterpret_cast<const sockaddr*>(&address),
          sizeof(address)) != 0) {
    ::close(socket_fd);
    return {};
  }

  std::size_t sent_total = 0;
  while (sent_total < request.size()) {
    const ssize_t sent = ::send(
        socket_fd,
        request.data() + sent_total,
        request.size() - sent_total, 0);
    if (sent <= 0) {
      ::close(socket_fd);
      return {};
    }
    sent_total += static_cast<std::size_t>(sent);
  }
  (void)::shutdown(socket_fd, SHUT_WR);

  std::string response;
  char buffer[1024];
  while (true) {
    const ssize_t received =
        ::recv(socket_fd, buffer, sizeof(buffer), 0);
    if (received > 0) {
      response.append(
          buffer, static_cast<std::size_t>(received));
      continue;
    }
    break;
  }
  ::close(socket_fd);
  return response;
}

TEST(MetricsHttpServerTest,
     ServesLiveMetricsAndRejectsUnknownPaths) {
  telemetry::MetricsRegistry registry;
  registry.RecordEvent(
      telemetry::MetricsModule::kOms, 7);
  telemetry::MetricsHttpServer server(
      registry,
      {.bind_address = "127.0.0.1",
       .port = 0,
       .nice_value = 19});

  ASSERT_TRUE(server.Start());
  const std::uint16_t port = server.BoundPort();
  ASSERT_NE(port, 0);
  EXPECT_TRUE(server.IsRunning());

  const auto request =
      HttpRequest(
          port,
          "GET /metrics HTTP/1.1\r\n"
          "Host: localhost\r\n\r\n");
  ASSERT_FALSE(request.empty());
  EXPECT_TRUE(
      std::string_view(request).starts_with(
          "HTTP/1.1 200 OK\r\n"));
  EXPECT_NE(
      request.find(
          "Content-Type: text/plain; "
          "version=0.0.4; charset=utf-8"),
      std::string::npos);
  EXPECT_NE(
      request.find(
          "tradeengine_module_events_total{"
          "module=\"oms\"} 7\n"),
      std::string::npos);

  registry.RecordEvent(
      telemetry::MetricsModule::kOms, 3);
  const auto refreshed =
      HttpRequest(
          port,
          "GET /metrics HTTP/1.1\r\n"
          "Host: localhost\r\n\r\n");
  EXPECT_NE(
      refreshed.find(
          "tradeengine_module_events_total{"
          "module=\"oms\"} 10\n"),
      std::string::npos);

  const auto not_found =
      HttpRequest(
          port,
          "GET /health HTTP/1.1\r\n"
          "Host: localhost\r\n\r\n");
  EXPECT_TRUE(
      std::string_view(not_found).starts_with(
          "HTTP/1.1 404 Not Found\r\n"));

  server.Stop();
  EXPECT_FALSE(server.IsRunning());
  EXPECT_EQ(server.BoundPort(), 0U);
  server.Stop();
}

TEST(MetricsHttpServerTest,
     ConcurrentScrapesObserveCompleteAtomicUpdates) {
  telemetry::MetricsRegistry registry;
  telemetry::MetricsHttpServer server(
      registry,
      {.bind_address = "127.0.0.1",
       .port = 0,
       .nice_value = 19});
  ASSERT_TRUE(server.Start());

  std::atomic<bool> writer_done{false};
  std::thread writer([&] {
    for (std::size_t batch = 0; batch < 40; ++batch) {
      registry.RecordEvent(
          telemetry::MetricsModule::kMatchCore, 25);
      std::this_thread::sleep_for(
          std::chrono::milliseconds{1});
    }
    writer_done.store(true, std::memory_order_release);
  });

  while (!writer_done.load(std::memory_order_acquire)) {
    const auto response =
        HttpRequest(
            server.BoundPort(),
            "GET /metrics HTTP/1.1\r\n"
            "Host: localhost\r\n\r\n");
    ASSERT_TRUE(
        std::string_view(response).starts_with(
            "HTTP/1.1 200 OK\r\n"));
    EXPECT_NE(
        response.find("tradeengine_latency_p99_nanoseconds"),
        std::string::npos);
  }
  writer.join();

  const auto final_response =
      HttpRequest(
          server.BoundPort(),
          "GET /metrics HTTP/1.1\r\n"
          "Host: localhost\r\n\r\n");
  EXPECT_NE(
      final_response.find(
          "tradeengine_module_events_total{"
          "module=\"matchcore\"} 1000\n"),
      std::string::npos);
  server.Stop();
}

TEST(MetricsHttpServerTest,
     CanRestartAfterCleanStop) {
  telemetry::MetricsRegistry registry;
  telemetry::MetricsHttpServer server(
      registry,
      {.bind_address = "127.0.0.1",
       .port = 0,
       .nice_value = 0});

  ASSERT_TRUE(server.Start());
  server.Stop();
  ASSERT_TRUE(server.Start());
  EXPECT_TRUE(server.IsRunning());
  EXPECT_NE(server.BoundPort(), 0U);
  server.Stop();
}

TEST(MetricsHttpServerTest,
     RejectsInvalidAddressAndDuplicateStart) {
  telemetry::MetricsRegistry registry;
  telemetry::MetricsHttpServer invalid_server(
      registry,
      {.bind_address = "not-an-address",
       .port = 0,
       .nice_value = 0});
  EXPECT_FALSE(invalid_server.Start());
  EXPECT_FALSE(invalid_server.IsRunning());
  EXPECT_EQ(invalid_server.BoundPort(), 0U);

  telemetry::MetricsHttpServer server(
      registry,
      {.bind_address = "127.0.0.1",
       .port = 0,
       .nice_value = 0});
  ASSERT_TRUE(server.Start());
  EXPECT_FALSE(server.Start());
  server.Stop();
}

}  // namespace
