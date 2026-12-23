#include "raftproxy/server/proxy_config.h"

#include <charconv>
#include <cmath>
#include <iostream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>

#include "raftkv/common/config_file.h"

namespace raftproxy {
namespace {

template <typename Integer>
bool ParseInteger(std::string_view text, Integer* output) {
  if (output == nullptr || text.empty()) {
    return false;
  }
  Integer value{};
  const auto [end, error] = std::from_chars(
      text.data(), text.data() + text.size(), value);
  if (error != std::errc{} ||
      end != text.data() + text.size()) {
    return false;
  }
  *output = value;
  return true;
}

bool ValidEndpoint(std::string_view endpoint) {
  const std::size_t separator = endpoint.rfind(':');
  if (separator == std::string_view::npos || separator == 0 ||
      separator + 1 == endpoint.size()) {
    return false;
  }
  std::uint32_t port = 0;
  return ParseInteger(endpoint.substr(separator + 1), &port) &&
         port != 0 && port <= 65535;
}

bool ParsePdEndpoints(
    std::string_view text, std::vector<std::string>* endpoints) {
  if (endpoints == nullptr || text.empty()) {
    return false;
  }
  std::vector<std::string> parsed;
  std::unordered_set<std::string> unique;
  std::size_t begin = 0;
  while (begin <= text.size()) {
    const std::size_t end = text.find(',', begin);
    const std::string_view item = text.substr(
        begin, end == std::string_view::npos
                   ? std::string_view::npos
                   : end - begin);
    const std::string endpoint(item);
    if (!ValidEndpoint(item) ||
        !unique.insert(endpoint).second) {
      return false;
    }
    parsed.push_back(endpoint);
    if (end == std::string_view::npos) {
      break;
    }
    begin = end + 1;
    if (begin == text.size()) {
      return false;
    }
  }
  if (parsed.empty()) {
    return false;
  }
  *endpoints = std::move(parsed);
  return true;
}

bool ParseRateRefill(std::string_view text, double* output) {
  if (output == nullptr || text.empty()) {
    return false;
  }
  const std::string value(text);
  std::size_t consumed = 0;
  try {
    *output = std::stod(value, &consumed);
  } catch (...) {
    consumed = 0;
  }
  return consumed == value.size() &&
         std::isfinite(*output) && *output >= 0.0;
}

raftkv::Status ApplyConfigValue(
    const std::string& key, std::string_view value,
    ProxyConfig* config) {
  if (config == nullptr || value.empty()) {
    return raftkv::Status::InvalidArgument(
        "raftproxy config is empty");
  }
  if (key == "pd_endpoint") {
    if (!ValidEndpoint(value)) {
      return raftkv::Status::InvalidArgument(
          "raftproxy pd_endpoint is invalid");
    }
    config->pd_endpoint = std::string(value);
    config->pd_endpoints.clear();
    return raftkv::Status::OK();
  }
  if (key == "pd_endpoints") {
    if (!ParsePdEndpoints(value, &config->pd_endpoints)) {
      return raftkv::Status::InvalidArgument(
          "raftproxy pd_endpoints is invalid");
    }
    config->pd_endpoint.clear();
    return raftkv::Status::OK();
  }
  if (key == "listen_ip") {
    config->listen_ip = std::string(value);
    return raftkv::Status::OK();
  }
  if (key == "port") {
    std::uint32_t port = 0;
    if (!ParseInteger(value, &port) || port == 0 ||
        port > 65535) {
      return raftkv::Status::InvalidArgument(
          "raftproxy port is invalid");
    }
    config->port = static_cast<std::uint16_t>(port);
    return raftkv::Status::OK();
  }
  if (key == "rate_capacity") {
    if (!ParseInteger(value, &config->rate_capacity) ||
        config->rate_capacity == 0) {
      return raftkv::Status::InvalidArgument(
          "raftproxy rate_capacity is invalid");
    }
    return raftkv::Status::OK();
  }
  if (key == "rate_refill") {
    if (!ParseRateRefill(value, &config->rate_refill)) {
      return raftkv::Status::InvalidArgument(
          "raftproxy rate_refill is invalid");
    }
    return raftkv::Status::OK();
  }
  if (key == "lock_ttl_ms") {
    if (!ParseInteger(value, &config->lock_ttl_ms) ||
        config->lock_ttl_ms == 0) {
      return raftkv::Status::InvalidArgument(
          "raftproxy lock_ttl_ms is invalid");
    }
    return raftkv::Status::OK();
  }
  if (key == "metrics_bind") {
    config->metrics_bind = std::string(value);
    return raftkv::Status::OK();
  }
  if (key == "metrics_port") {
    std::uint32_t port = 0;
    if (!ParseInteger(value, &port) || port > 65535) {
      return raftkv::Status::InvalidArgument(
          "raftproxy metrics_port is invalid");
    }
    config->metrics_port = static_cast<std::uint16_t>(port);
    return raftkv::Status::OK();
  }
  if (key == "metrics_nice") {
    if (!ParseInteger(value, &config->metrics_nice)) {
      return raftkv::Status::InvalidArgument(
          "raftproxy metrics_nice is invalid");
    }
    return raftkv::Status::OK();
  }
  return raftkv::Status::InvalidArgument(
      "raftproxy config key is unknown: " + key);
}

}  // namespace

void PrintProxyUsage(const char* program) {
  std::cerr
      << "usage: " << program
      << " [--config=PATH] [--pd=HOST:PORT]"
      << " [--pd-endpoints=HOST:PORT,...]"
      << " [--listen-ip=IP] [--port=PORT]"
      << " [--rate-capacity=N] [--rate-refill=N]"
      << " [--lock-ttl-ms=N] [--metrics-bind=ADDR]"
      << " [--metrics-port=PORT] [--metrics-nice=N]\n";
}

raftkv::Status ParseProxyCommandLine(
    int argc, char** argv, ProxyConfig* config,
    bool* help_requested) {
  if (argc < 0 || argv == nullptr || config == nullptr ||
      help_requested == nullptr) {
    return raftkv::Status::InvalidArgument(
        "raftproxy option output is null");
  }
  ProxyConfig parsed;
  *help_requested = false;
  std::string config_path;
  for (int index = 1; index < argc; ++index) {
    if (argv[index] == nullptr) {
      return raftkv::Status::InvalidArgument(
          "raftproxy argument is null");
    }
    const std::string_view argument(argv[index]);
    if (argument == "--help" || argument == "-h") {
      *help_requested = true;
      *config = std::move(parsed);
      return raftkv::Status::OK();
    }
    if (argument == "--config" ||
        argument.rfind("--config=", 0) == 0) {
      if (!config_path.empty()) {
        return raftkv::Status::InvalidArgument(
            "raftproxy option is duplicated: --config");
      }
      if (argument == "--config") {
        if (index + 1 >= argc || argv[index + 1] == nullptr) {
          return raftkv::Status::InvalidArgument(
              "raftproxy --config value is missing");
        }
        config_path = argv[++index];
      } else {
        config_path = std::string(argument.substr(9));
      }
      if (config_path.empty()) {
        return raftkv::Status::InvalidArgument(
            "raftproxy --config path is empty");
      }
    }
  }

  if (!config_path.empty()) {
    raftkv::ConfigValues values;
    raftkv::Status status =
        raftkv::ReadConfigFile(config_path, &values);
    if (!status.ok()) {
      return status;
    }
    if (values.count("pd_endpoint") != 0 &&
        values.count("pd_endpoints") != 0) {
      return raftkv::Status::InvalidArgument(
          "raftproxy pd_endpoint and pd_endpoints conflict");
    }
    for (const auto& [key, value] : values) {
      status = ApplyConfigValue(key, value, &parsed);
      if (!status.ok()) {
        return status;
      }
    }
  }

  std::unordered_set<std::string> seen;
  for (int index = 1; index < argc; ++index) {
    const std::string_view argument(argv[index]);
    if (argument == "--config") {
      ++index;
      continue;
    }
    if (argument.rfind("--config=", 0) == 0) {
      continue;
    }
    if (argument == "--help" || argument == "-h") {
      continue;
    }
    if (argument.size() < 3 || argument.substr(0, 2) != "--") {
      return raftkv::Status::InvalidArgument(
          "raftproxy option must start with --");
    }
    const std::size_t separator = argument.find('=');
    std::string_view name;
    std::string_view value;
    if (separator == std::string_view::npos) {
      if (index + 1 >= argc || argv[index + 1] == nullptr) {
        return raftkv::Status::InvalidArgument(
            "raftproxy option value is missing: " +
            std::string(argument));
      }
      name = argument.substr(2);
      value = argv[++index];
    } else {
      if (separator == 2 || separator + 1 == argument.size()) {
        return raftkv::Status::InvalidArgument(
            "raftproxy option format is invalid");
      }
      name = argument.substr(2, separator - 2);
      value = argument.substr(separator + 1);
    }
    std::string key(name);
    if (key == "pd") {
      key = "pd_endpoint";
    } else if (key == "pd-endpoints") {
      key = "pd_endpoints";
    } else if (key == "listen-ip") {
      key = "listen_ip";
    } else if (key == "rate-capacity") {
      key = "rate_capacity";
    } else if (key == "rate-refill") {
      key = "rate_refill";
    } else if (key == "lock-ttl-ms") {
      key = "lock_ttl_ms";
    } else if (key == "metrics-bind") {
      key = "metrics_bind";
    } else if (key == "metrics-port") {
      key = "metrics_port";
    } else if (key == "metrics-nice") {
      key = "metrics_nice";
    }
    const std::string seen_key =
        key == "pd_endpoint" || key == "pd_endpoints"
            ? std::string("pd")
            : key;
    if (!seen.insert(seen_key).second) {
      return raftkv::Status::InvalidArgument(
          "raftproxy option is duplicated: --" +
          std::string(name));
    }
    const raftkv::Status status =
        ApplyConfigValue(key, value, &parsed);
    if (!status.ok()) {
      return status;
    }
  }

#if !RAFTPROXY_ENABLE_TELEMETRY
  if (parsed.metrics_port > 0) {
    return raftkv::Status::InvalidArgument(
        "--metrics-port requires RAFTPROXY_ENABLE_TELEMETRY=ON");
  }
#endif
  if ((parsed.pd_endpoint.empty() &&
       parsed.pd_endpoints.empty()) ||
      (!parsed.pd_endpoint.empty() &&
       !parsed.pd_endpoints.empty()) ||
      parsed.listen_ip.empty()) {
    return raftkv::Status::InvalidArgument(
        "raftproxy required options are invalid");
  }
  *config = std::move(parsed);
  return raftkv::Status::OK();
}

}  // namespace raftproxy
