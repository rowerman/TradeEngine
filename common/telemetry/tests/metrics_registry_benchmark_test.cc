#include <arpa/inet.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <netinet/in.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#include <gtest/gtest.h>

#include "telemetry/clock.h"
#include "telemetry/metrics_http_server.h"
#include "telemetry/metrics_registry.h"

namespace {

constexpr std::size_t kIterations = 100'000;
constexpr std::size_t kSamples = 7;

template <typename Record>
double BestNanosecondsPerRecord(Record&& record) {
  double best = std::numeric_limits<double>::max();
  for (std::size_t sample = 0; sample < kSamples; ++sample) {
    const std::uint64_t started_ns =
        telemetry::NowNs();
    for (std::size_t index = 0;
         index < kIterations; ++index) {
      record();
    }
    const std::uint64_t elapsed_ns =
        telemetry::NowNs() - started_ns;
    best = std::min(
        best, static_cast<double>(elapsed_ns) /
                  static_cast<double>(kIterations));
  }
  return best;
}

bool ScrapeMetrics(std::uint16_t port) {
  const int socket_fd =
      ::socket(AF_INET, SOCK_STREAM, 0);
  if (socket_fd < 0) {
    return false;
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
    return false;
  }

  constexpr std::string_view kRequest =
      "GET /metrics HTTP/1.1\r\n"
      "Host: localhost\r\n\r\n";
  if (::send(
          socket_fd, kRequest.data(), kRequest.size(), 0) !=
      static_cast<ssize_t>(kRequest.size())) {
    ::close(socket_fd);
    return false;
  }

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
  return response.starts_with("HTTP/1.1 200 OK\r\n");
}

TEST(MetricsRegistryPerformanceTest,
     HotPathRecordsStayBelowTwentyFiveNanoseconds) {
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
  GTEST_SKIP() << "Sanitizer 插桩会显著放大原子记录开销";
#endif
  telemetry::MetricsRegistry registry;
  const double event_ns =
      BestNanosecondsPerRecord([&registry] {
        registry.RecordEvent(
            telemetry::MetricsModule::kMatchCore);
      });
  EXPECT_LE(event_ns, 25.0);

  constexpr std::uint64_t kTimestampNs =
      20'000'000'000ULL;
  const double latency_ns =
      BestNanosecondsPerRecord([&registry] {
        registry.RecordLatencyAt(
            telemetry::MetricsLatency::kMatch,
            1'000, kTimestampNs);
      });
  EXPECT_LE(latency_ns, 25.0);
}

TEST(MetricsRegistryPerformanceTest,
     HttpScrapingKeepsAtomicRecordsBelowTwentyFiveNanoseconds) {
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
  GTEST_SKIP() << "Sanitizer 插桩会显著放大并发记录开销";
#endif
  telemetry::MetricsRegistry registry;
  telemetry::MetricsHttpServer server(
      registry,
      {.bind_address = "127.0.0.1",
       .port = 0,
       .nice_value = 19});
  ASSERT_TRUE(server.Start());

  std::atomic<bool> first_scrape_done{false};
  std::atomic<bool> scrape_failed{false};
  std::atomic<std::uint64_t> scrape_count{0};
  std::jthread scraper([&](std::stop_token stop_token) {
    while (!stop_token.stop_requested()) {
      if (!ScrapeMetrics(server.BoundPort())) {
        scrape_failed.store(true, std::memory_order_release);
        break;
      }
      scrape_count.fetch_add(1, std::memory_order_relaxed);
      first_scrape_done.store(true, std::memory_order_release);
    }
  });

  for (std::size_t wait = 0;
       wait < 1000 &&
       !first_scrape_done.load(std::memory_order_acquire);
       ++wait) {
    std::this_thread::sleep_for(
        std::chrono::milliseconds{1});
  }
  ASSERT_TRUE(
      first_scrape_done.load(std::memory_order_acquire));

  const std::uint64_t scrapes_before =
      scrape_count.load(std::memory_order_relaxed);
  const double event_ns =
      BestNanosecondsPerRecord([&registry] {
        registry.RecordEvent(
            telemetry::MetricsModule::kOms);
      });
  const double latency_ns =
      BestNanosecondsPerRecord([&registry] {
        registry.RecordLatencyAt(
            telemetry::MetricsLatency::kEndToEnd, 900,
            20'000'000'000ULL);
      });
  const std::uint64_t scrapes_after =
      scrape_count.load(std::memory_order_relaxed);

  scraper.request_stop();
  scraper.join();
  server.Stop();

  EXPECT_FALSE(scrape_failed.load(std::memory_order_acquire));
  EXPECT_GT(scrapes_after, scrapes_before);
  EXPECT_LE(event_ns, 25.0);
  EXPECT_LE(latency_ns, 25.0);
}

}  // namespace
