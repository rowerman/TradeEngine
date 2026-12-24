#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "te/net/base/logging.h"
#include "te/net/buffer.h"
#include "te/net/event_loop.h"
#include "te/net/inet_address.h"
#include "te/net/tcp_connection.h"
#include "te/net/tcp_server.h"
#include "te/net/timer_id.h"

#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <string_view>

namespace {

volatile std::sig_atomic_t g_shutdown_requested = 0;

void HandleShutdownSignal(int /*signo*/) {
  g_shutdown_requested = 1;
}

bool InstallSignalHandlers() {
  struct sigaction sa{};
  sa.sa_handler = HandleShutdownSignal;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;
  if (::sigaction(SIGINT, &sa, nullptr) != 0) {
    return false;
  }
  if (::sigaction(SIGTERM, &sa, nullptr) != 0) {
    return false;
  }
  return true;
}

struct ServerConfig {
  std::string host = "127.0.0.1";
  uint16_t port = 9876;
  int threads = 1;
};

void PrintUsage(const char* argv0) {
  std::cout << "Usage: " << argv0 << " [options]\n"
            << "Options:\n"
            << "  --host <ip>       Listen IP address (default: 127.0.0.1)\n"
            << "  --port <port>     Listen port, 0-65535 (default: 9876)\n"
            << "  --threads <n>     Worker IO threads, 0-1024 (default: 1)\n"
            << "  -h, --help        Show this help message\n";
}

bool ParseIntRange(std::string_view text, int64_t min_val, int64_t max_val,
                   int64_t* out) {
  if (text.empty()) {
    return false;
  }
  int64_t value = 0;
  const char* const begin = text.data();
  const char* const end = begin + text.size();
  const auto res = std::from_chars(begin, end, value);
  if (res.ec != std::errc{} || res.ptr != end) {
    return false;
  }
  if (value < min_val || value > max_val) {
    return false;
  }
  *out = value;
  return true;
}

bool ParseFlagValue(int argc, char* argv[], int* index, std::string_view flag,
                    std::string_view* value_out, bool* matched) {
  *matched = false;
  const std::string_view arg(argv[*index]);
  if (arg == flag) {
    *matched = true;
    if (*index + 1 >= argc) {
      std::cerr << "Error: missing value for " << flag << '\n';
      return false;
    }
    ++(*index);
    *value_out = argv[*index];
    return true;
  }
  if (arg.size() > flag.size() && arg.substr(0, flag.size()) == flag &&
      arg[flag.size()] == '=') {
    *matched = true;
    *value_out = arg.substr(flag.size() + 1);
    return true;
  }
  return true;
}

bool ParseArgs(int argc, char* argv[], ServerConfig* cfg, bool* show_help) {
  *show_help = false;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "-h" || arg == "--help") {
      *show_help = true;
      return true;
    }

    std::string_view value;
    bool matched = false;

    if (!ParseFlagValue(argc, argv, &i, "--host", &value, &matched)) {
      return false;
    }
    if (matched) {
      if (value.empty()) {
        std::cerr << "Error: --host must not be empty\n";
        return false;
      }
      cfg->host.assign(value);
      continue;
    }

    if (!ParseFlagValue(argc, argv, &i, "--port", &value, &matched)) {
      return false;
    }
    if (matched) {
      int64_t port = 0;
      if (!ParseIntRange(value, 0, 65535, &port)) {
        std::cerr << "Error: invalid --port '" << value
                  << "' (expected 0..65535)\n";
        return false;
      }
      cfg->port = static_cast<uint16_t>(port);
      continue;
    }

    if (!ParseFlagValue(argc, argv, &i, "--threads", &value, &matched)) {
      return false;
    }
    if (matched) {
      int64_t threads = 0;
      if (!ParseIntRange(value, 0, 1024, &threads)) {
        std::cerr << "Error: invalid --threads '" << value
                  << "' (expected 0..1024)\n";
        return false;
      }
      cfg->threads = static_cast<int>(threads);
      continue;
    }

    std::cerr << "Error: unknown option '" << arg << "'\n";
    return false;
  }
  return true;
}

}  // namespace

int main(int argc, char* argv[]) {
  ServerConfig cfg;
  bool show_help = false;
  if (!ParseArgs(argc, argv, &cfg, &show_help)) {
    PrintUsage(argv[0]);
    return 1;
  }
  if (show_help) {
    PrintUsage(argv[0]);
    return 0;
  }

  te::net::Logger::SetLogLevel(te::net::Logger::kWarn);

  if (!InstallSignalHandlers()) {
    std::cerr << "Error: failed to install signal handlers: "
              << std::strerror(errno) << '\n';
    return 1;
  }

  const bool is_ipv6 = (cfg.host.find(':') != std::string::npos);
  const te::net::InetAddress listen_addr(cfg.host, cfg.port, is_ipv6);
  if (!listen_addr.Valid()) {
    std::cerr << "Error: invalid listen IP address '" << cfg.host << "'\n";
    return 1;
  }

  te::net::EventLoop loop;
  te::net::TcpServer server(&loop, listen_addr, "PingPongServer",
                            te::net::TcpServer::kNoReusePort);
  server.SetThreadNum(cfg.threads);

  server.SetConnectionCallback([](const te::net::TcpConnectionPtr& conn) {
    if (conn->Connected()) {
      conn->SetTcpNoDelay(true);
    }
  });
  server.SetMessageCallback([](const te::net::TcpConnectionPtr& conn,
                               te::net::Buffer* buf, te::net::Timestamp) {
    conn->Send(buf);
  });

  int saved_errno = 0;
  if (!server.Start(&saved_errno)) {
    std::cerr << "Error: failed to start server on " << cfg.host << ':'
              << cfg.port << ": " << std::strerror(saved_errno) << '\n';
    return 1;
  }

  std::cout << "PingPongServer listening on "
            << server.LocalAddress().ToIpPort() << " threads=" << cfg.threads
            << std::endl;

  const te::net::TimerId stop_timer = loop.RunEvery(0.1, [&loop]() {
    if (g_shutdown_requested != 0) {
      loop.Quit();
    }
  });

  loop.Loop();
  loop.Cancel(stop_timer);

  std::cout << "PingPongServer shutting down cleanly\n";
  return 0;
}
