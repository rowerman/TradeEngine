#ifndef RAFTPROXY_SERVER_PROXY_CONFIG_H_
#define RAFTPROXY_SERVER_PROXY_CONFIG_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "raftkv/common/status.h"

namespace raftproxy {

struct ProxyConfig {
  std::string pd_endpoint{"127.0.0.1:2379"};
  std::vector<std::string> pd_endpoints;
  std::string listen_ip{"0.0.0.0"};
  std::uint16_t port{6379};
  std::size_t rate_capacity{100000};
  double rate_refill{100000.0};
  std::uint64_t lock_ttl_ms{3000};
  std::string metrics_bind{"127.0.0.1"};
  std::uint16_t metrics_port{0};
  int metrics_nice{19};
};

raftkv::Status ParseProxyCommandLine(
    int argc, char** argv, ProxyConfig* config,
    bool* help_requested);

void PrintProxyUsage(const char* program);

}  // namespace raftproxy

#endif  // RAFTPROXY_SERVER_PROXY_CONFIG_H_
