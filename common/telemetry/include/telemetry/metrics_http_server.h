#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "telemetry/metrics_registry.h"

namespace telemetry {

struct MetricsHttpServerOptions {
  std::string bind_address{"127.0.0.1"};
  std::uint16_t port{9100};
  int nice_value{19};
};

// 在独立低优先级线程中提供只读 GET /metrics 接口。
class MetricsHttpServer {
 public:
  explicit MetricsHttpServer(
      const MetricsRegistry& registry,
      MetricsHttpServerOptions options = {});
  ~MetricsHttpServer();

  MetricsHttpServer(const MetricsHttpServer&) = delete;
  MetricsHttpServer& operator=(const MetricsHttpServer&) = delete;
  MetricsHttpServer(MetricsHttpServer&&) = delete;
  MetricsHttpServer& operator=(MetricsHttpServer&&) = delete;

  // 同步完成绑定并启动服务线程；端口设为 0 时由系统分配端口。
  [[nodiscard]] bool Start();

  // 停止服务并回收线程；重复调用安全。
  void Stop() noexcept;

  [[nodiscard]] bool IsRunning() const noexcept;
  [[nodiscard]] std::uint16_t BoundPort() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace telemetry
