#include <csignal>
#include <iostream>
#include <memory>
#include <pthread.h>
#include <stdexcept>
#include <thread>
#include <utility>

#include "raftkv/net/event_loop.h"
#include "raftproxy/route/pd_client.h"
#include "raftproxy/route/region_cache.h"
#include "raftproxy/server/client_session.h"
#include "raftproxy/server/command_dispatcher.h"
#include "raftproxy/server/proxy_config.h"
#include "raftproxy/server/proxy_server.h"
#include "raftproxy/server/rate_limiter.h"
#include "raftproxy/server/session_handler.h"
#include "raftproxy/storage_client/kv_backend_client.h"
#include "raftproxy/txn/lock_resolver.h"
#include "raftproxy/txn/txn_coordinator.h"

#if RAFTPROXY_ENABLE_TELEMETRY
#include "telemetry/metrics_http_server.h"
#include "telemetry/metrics_registry.h"
#endif

namespace {

class TsoTimestampOracle final : public raftproxy::TxnTimestampOracle {
 public:
  explicit TsoTimestampOracle(raftproxy::TsoClient* client)
      : client_(client) {
    if (client_ == nullptr) {
      throw std::invalid_argument("TSO 客户端不能为空");
    }
  }

  raftproxy::Task<raftproxy::StatusOr<std::uint64_t>>
  GetTimestamp() override {
    co_return co_await client_->GetTimestamp();
  }

 private:
  raftproxy::TsoClient* client_;
};

}  // namespace

int main(int argc, char** argv) {
  raftproxy::ProxyConfig config;
  bool help_requested = false;
  const raftkv::Status parse_status =
      raftproxy::ParseProxyCommandLine(
          argc, argv, &config, &help_requested);
  if (!parse_status.ok()) {
    std::cerr << parse_status.ToString() << '\n';
    raftproxy::PrintProxyUsage(argv[0]);
    return 1;
  }
  if (help_requested) {
    raftproxy::PrintProxyUsage(argv[0]);
    return 0;
  }

  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals, SIGINT);
  sigaddset(&signals, SIGTERM);
  if (pthread_sigmask(SIG_BLOCK, &signals, nullptr) != 0) {
    std::cerr << "failed to block termination signals\n";
    return 1;
  }

#if RAFTPROXY_ENABLE_TELEMETRY
  std::unique_ptr<telemetry::MetricsRegistry> metrics_registry;
  std::unique_ptr<telemetry::MetricsHttpServer> metrics_server;
#endif
  raftkv::EventLoop loop;
  raftproxy::PdClientOptions pd_options;
  pd_options.endpoint = config.pd_endpoint;
  pd_options.endpoints = config.pd_endpoints;
  raftproxy::PdClient pd_client(&loop, pd_options);
  raftproxy::TsoClient tso_client(&loop, std::move(pd_options));
  raftproxy::RegionCache region_cache(&loop, &pd_client);
  raftproxy::KvBackendClientOptions kv_options;
  kv_options.max_attempts = 50;
  kv_options.initial_backoff_ms = 10;
  kv_options.max_backoff_ms = 250;
  raftproxy::KvBackendClient kv_client(
      &loop, &region_cache, kv_options);
  raftproxy::CommandDispatcher dispatcher(&kv_client);
  raftproxy::KvTxnBackend txn_backend(&region_cache, &kv_client);
  raftproxy::LockResolver lock_resolver(&txn_backend);
  TsoTimestampOracle timestamp_oracle(&tso_client);
  raftproxy::TxnCoordinatorOptions coordinator_options;
  coordinator_options.lock_ttl_ms = config.lock_ttl_ms;
  raftproxy::TxnCoordinator coordinator(
      &timestamp_oracle, &txn_backend, &lock_resolver,
      coordinator_options);
  raftproxy::TokenBucketRateLimiter rate_limiter(
      config.rate_capacity, config.rate_refill);

  raftproxy::ProxyServerOptions server_options;
  server_options.listen_ip = config.listen_ip;
  server_options.port = config.port;
  raftproxy::ProxyServer server(
      &loop, std::move(server_options),
      [&]() -> std::unique_ptr<raftproxy::SessionHandler> {
        return std::make_unique<raftproxy::ClientSession>(
            &dispatcher, &timestamp_oracle, &txn_backend,
            &lock_resolver, &coordinator);
      },
      &rate_limiter);

#if RAFTPROXY_ENABLE_TELEMETRY
  if (config.metrics_port > 0) {
    metrics_registry =
        std::make_unique<telemetry::MetricsRegistry>();
    telemetry::MetricsHttpServerOptions metrics_options;
    metrics_options.bind_address = config.metrics_bind;
    metrics_options.port = config.metrics_port;
    metrics_options.nice_value = config.metrics_nice;
    metrics_server =
        std::make_unique<telemetry::MetricsHttpServer>(
            *metrics_registry, std::move(metrics_options));
    if (!metrics_server->Start()) {
      std::cerr
          << "failed to start metrics HTTP server on "
          << config.metrics_bind << ":" << config.metrics_port
          << '\n';
      pthread_sigmask(SIG_UNBLOCK, &signals, nullptr);
      return 1;
    }
    server.SetMetricsRegistry(
        metrics_registry.get(), &coordinator, &kv_client);
  }
#endif
  const raftkv::Status start_status = server.Start();
  if (!start_status.ok()) {
    std::cerr << start_status.ToString() << '\n';
#if RAFTPROXY_ENABLE_TELEMETRY
    if (metrics_server != nullptr) {
      metrics_server->Stop();
    }
#endif
    pthread_sigmask(SIG_UNBLOCK, &signals, nullptr);
    return 1;
  }

  std::jthread signal_thread([&server, signals] {
    int signal = 0;
    (void)sigwait(&signals, &signal);
    server.RequestStop();
  });

  std::cout << "raftproxy listening on " << config.listen_ip
            << ":" << server.Port() << '\n';
  loop.Loop();

  server.RequestStop();
#if RAFTPROXY_ENABLE_TELEMETRY
  if (metrics_server != nullptr) {
    metrics_server->Stop();
  }
#endif
  signal_thread.join();
  pthread_sigmask(SIG_UNBLOCK, &signals, nullptr);
  return 0;
}
