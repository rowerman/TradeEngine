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

  const raftkv::Status start_status = server.Start();
  if (!start_status.ok()) {
    std::cerr << start_status.ToString() << '\n';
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
  signal_thread.join();
  pthread_sigmask(SIG_UNBLOCK, &signals, nullptr);
  return 0;
}
