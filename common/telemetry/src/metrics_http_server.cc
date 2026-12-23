#include "telemetry/metrics_http_server.h"

#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <string>
#include <string_view>
#include <sys/resource.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace telemetry {
namespace {

constexpr int kPollTimeoutMs = 100;
constexpr int kClientIoTimeoutMs = 250;
constexpr std::size_t kMaxRequestBytes = 8192;

int CreateListener(std::string_view address,
                   std::uint16_t requested_port,
                   std::uint16_t* bound_port) {
  if (bound_port == nullptr) {
    return -1;
  }

  const int listener =
      ::socket(
          AF_INET,
          SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (listener < 0) {
    return -1;
  }

  int reuse = 1;
  if (::setsockopt(
          listener, SOL_SOCKET, SO_REUSEADDR, &reuse,
          sizeof(reuse)) != 0) {
    ::close(listener);
    return -1;
  }

  sockaddr_in endpoint{};
  endpoint.sin_family = AF_INET;
  endpoint.sin_port = htons(requested_port);
  const std::string address_text(address);
  if (::inet_pton(
          AF_INET, address_text.c_str(),
          &endpoint.sin_addr) != 1) {
    ::close(listener);
    return -1;
  }

  if (::bind(
          listener,
          reinterpret_cast<const sockaddr*>(&endpoint),
          sizeof(endpoint)) != 0 ||
      ::listen(listener, 16) != 0) {
    ::close(listener);
    return -1;
  }

  sockaddr_in actual{};
  socklen_t actual_size = sizeof(actual);
  if (::getsockname(
          listener,
          reinterpret_cast<sockaddr*>(&actual),
          &actual_size) != 0) {
    ::close(listener);
    return -1;
  }
  *bound_port = ntohs(actual.sin_port);
  return listener;
}

void SendResponse(int client, std::string_view status,
                  std::string_view body) {
  std::string response;
  response.reserve(
      128 + body.size());
  response.append("HTTP/1.1 ");
  response.append(status);
  response.append(
      "\r\nContent-Type: text/plain; "
      "version=0.0.4; charset=utf-8"
      "\r\nContent-Length: ");
  response.append(std::to_string(body.size()));
  response.append(
      "\r\nConnection: close\r\n\r\n");
  response.append(body);

  std::size_t offset = 0;
  while (offset < response.size()) {
    const ssize_t sent = ::send(
        client, response.data() + offset,
        response.size() - offset, MSG_NOSIGNAL);
    if (sent > 0) {
      offset += static_cast<std::size_t>(sent);
      continue;
    }
    if (sent < 0 && errno == EINTR) {
      continue;
    }
    break;
  }
}

void ServeClient(
    int client,
    const MetricsRegistry& registry) {
  timeval timeout{};
  timeout.tv_sec = 0;
  timeout.tv_usec = kClientIoTimeoutMs * 1000;
  (void)::setsockopt(
      client, SOL_SOCKET, SO_RCVTIMEO, &timeout,
      sizeof(timeout));
  (void)::setsockopt(
      client, SOL_SOCKET, SO_SNDTIMEO, &timeout,
      sizeof(timeout));

  std::string request;
  request.reserve(512);
  char buffer[1024];
  bool complete = false;
  while (request.size() < kMaxRequestBytes) {
    const ssize_t received = ::recv(
        client, buffer, sizeof(buffer), 0);
    if (received > 0) {
      request.append(
          buffer, static_cast<std::size_t>(received));
      if (request.find("\r\n\r\n") != std::string::npos) {
        complete = true;
        break;
      }
      continue;
    }
    if (received < 0 && errno == EINTR) {
      continue;
    }
    break;
  }

  if (complete) {
    constexpr std::string_view kMetricsPrefix = "GET /metrics ";
    if (request.size() >= kMetricsPrefix.size() &&
        request.compare(0, kMetricsPrefix.size(), kMetricsPrefix) == 0) {
      SendResponse(
          client, "200 OK",
          registry.ExportPrometheus());
    } else {
      SendResponse(client, "404 Not Found", "Not Found\n");
    }
  }
  ::close(client);
}

void LowerCurrentThreadPriority(int nice_value) {
  (void)::pthread_setname_np(
      ::pthread_self(), "metrics-http");
  if (nice_value > 0) {
    // 只调整当前服务线程，业务线程继续使用原有调度策略。
    (void)::setpriority(
        PRIO_PROCESS, 0, nice_value);
  }
}

}  // namespace

struct MetricsHttpServer::Impl {
  Impl(const MetricsRegistry& source,
       MetricsHttpServerOptions server_options)
      : registry(source),
        options(std::move(server_options)) {}

  void Run(int listener) {
    // 指标快照构造、文本转换和网络收发全部隔离在此低优先级线程。
    LowerCurrentThreadPriority(options.nice_value);
    while (!stop_requested.load(std::memory_order_acquire)) {
      pollfd descriptor{};
      descriptor.fd = listener;
      descriptor.events = POLLIN;
      descriptor.revents = 0;
      const int ready = ::poll(
          &descriptor, 1, kPollTimeoutMs);
      if (ready < 0) {
        if (errno == EINTR) {
          continue;
        }
        break;
      }
      if (ready == 0) {
        continue;
      }
      if ((descriptor.revents & POLLIN) == 0) {
        break;
      }

      const int client = ::accept(
          listener, nullptr, nullptr);
      if (client < 0) {
        if (errno == EINTR || errno == EAGAIN ||
            errno == EWOULDBLOCK) {
          continue;
        }
        break;
      }
      ServeClient(client, registry);
    }

    ::close(listener);
    running.store(false, std::memory_order_release);
  }

  const MetricsRegistry& registry;
  MetricsHttpServerOptions options;
  std::mutex lifecycle_mutex;
  std::thread worker;
  std::atomic<bool> stop_requested{false};
  std::atomic<bool> running{false};
  std::atomic<std::uint16_t> bound_port{0};
};

MetricsHttpServer::MetricsHttpServer(
    const MetricsRegistry& registry,
    MetricsHttpServerOptions options)
    : impl_(std::make_unique<Impl>(
          registry, std::move(options))) {}

MetricsHttpServer::~MetricsHttpServer() {
  Stop();
}

bool MetricsHttpServer::Start() {
  std::lock_guard lock(impl_->lifecycle_mutex);
  if (impl_->running.load(std::memory_order_acquire)) {
    return false;
  }
  if (impl_->worker.joinable()) {
    impl_->worker.join();
  }

  std::uint16_t bound_port = 0;
  const int listener = CreateListener(
      impl_->options.bind_address,
      impl_->options.port, &bound_port);
  if (listener < 0) {
    return false;
  }

  impl_->bound_port.store(
      bound_port, std::memory_order_release);
  impl_->stop_requested.store(false, std::memory_order_release);
  impl_->running.store(true, std::memory_order_release);
  impl_->worker = std::thread(
      [this, listener]() {
        impl_->Run(listener);
      });
  return true;
}

void MetricsHttpServer::Stop() noexcept {
  std::lock_guard lock(impl_->lifecycle_mutex);
  impl_->stop_requested.store(true, std::memory_order_release);
  if (impl_->worker.joinable()) {
    impl_->worker.join();
  }
  impl_->running.store(
      false, std::memory_order_release);
  impl_->bound_port.store(
      0, std::memory_order_release);
}

bool MetricsHttpServer::IsRunning() const noexcept {
  return impl_->running.load(std::memory_order_acquire);
}

std::uint16_t MetricsHttpServer::BoundPort() const noexcept {
  return impl_->bound_port.load(
      std::memory_order_acquire);
}

}  // namespace telemetry
