#include <pthread.h>

#include <csignal>
#include <exception>
#include <iostream>
#include <memory>
#include <thread>
#include <utility>

#include "raftkv/net/event_loop.h"
#include "raftpd/server/pd_config.h"
#include "raftpd/server/pd_server.h"

#if RAFTPD_ENABLE_TELEMETRY
#include "telemetry/metrics_http_server.h"
#include "telemetry/metrics_registry.h"
#endif

namespace {

void PrintUsage(const char* program) {
  std::cout
      << "Usage: " << program << " [options]\n"
      << "  --config=PATH\n"
      << "  --node-id=ID\n"
      << "  --listen=HOST:PORT\n"
      << "  --peers=ID@HOST:PORT,...\n"
      << "  --data-dir=PATH\n"
      << "  --max-replicas=N\n"
      << "  --schedule-interval-ms=N\n"
      << "  --store-heartbeat-timeout-ms=N\n"
      << "  --max-pending-operators=N\n"
      << "  --tso-lease-window-ms=N\n"
      << "  --balance-tolerance=N\n"
      << "  --max-region-size-bytes=N\n"
      << "  --max-region-write-qps=N\n"
      << "  --metrics-bind=ADDR\n"
      << "  --metrics-port=PORT\n"
      << "  --metrics-nice=N\n";
}

}  // namespace

int main(int argc, char** argv) {
  raftpd::PdConfig config;
  bool help_requested = false;
  raftkv::Status status = raftpd::ParsePdCommandLine(
      argc, argv, &config, &help_requested);
  if (!status.ok()) {
    std::cerr << status.ToString() << '\n';
    return 1;
  }
  if (help_requested) {
    PrintUsage(argv[0]);
    return 0;
  }
#if !RAFTPD_ENABLE_TELEMETRY
  if (config.metrics_port > 0) {
    std::cerr
        << "--metrics-port requires RAFTPD_ENABLE_TELEMETRY=ON\n";
    return 1;
  }
#endif

  // 终止信号由专用线程消费，避免 Raft 和 RPC 线程分别处理。
  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals, SIGINT);
  sigaddset(&signals, SIGTERM);
  if (pthread_sigmask(SIG_BLOCK, &signals, nullptr) != 0) {
    std::cerr << "failed to block termination signals\n";
    return 1;
  }

  try {
    raftkv::EventLoop loop;
#if RAFTPD_ENABLE_TELEMETRY
    std::unique_ptr<telemetry::MetricsRegistry> metrics_registry;
    std::unique_ptr<telemetry::MetricsHttpServer> metrics_server;
#endif
    std::unique_ptr<raftpd::PdServer> server;
#if RAFTPD_ENABLE_TELEMETRY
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
            << config.metrics_bind << ":"
            << config.metrics_port << '\n';
        pthread_sigmask(SIG_UNBLOCK, &signals, nullptr);
        return 1;
      }
    }
#endif
    status = raftpd::PdServer::Create(
        &loop, std::move(config), &server);
    if (!status.ok()) {
      std::cerr << status.ToString() << '\n';
#if RAFTPD_ENABLE_TELEMETRY
      if (metrics_server != nullptr) {
        metrics_server->Stop();
      }
#endif
      pthread_sigmask(SIG_UNBLOCK, &signals, nullptr);
      return 1;
    }
#if RAFTPD_ENABLE_TELEMETRY
    if (metrics_registry != nullptr) {
      server->SetMetricsRegistry(metrics_registry.get());
    }
#endif
    status = server->Start();
    if (!status.ok()) {
      std::cerr << status.ToString() << '\n';
      server->Stop();
#if RAFTPD_ENABLE_TELEMETRY
      if (metrics_server != nullptr) {
        metrics_server->Stop();
      }
#endif
      pthread_sigmask(SIG_UNBLOCK, &signals, nullptr);
      return 1;
    }

    std::thread signal_thread([&loop, signals] {
      int signal = 0;
      (void)sigwait(&signals, &signal);
      loop.Quit();
    });

    std::cout << "raftpd_server listening on 127.0.0.1:"
              << server->Port() << '\n';
    loop.Loop();

    server->Stop();
#if RAFTPD_ENABLE_TELEMETRY
    if (metrics_server != nullptr) {
      metrics_server->Stop();
    }
#endif
    signal_thread.join();
    pthread_sigmask(SIG_UNBLOCK, &signals, nullptr);
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "raftpd_server failed: " << error.what() << '\n';
  } catch (...) {
    std::cerr << "raftpd_server failed with unknown exception\n";
  }

  pthread_sigmask(SIG_UNBLOCK, &signals, nullptr);
  return 1;
}
