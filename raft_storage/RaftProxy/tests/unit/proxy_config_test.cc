#include "raftproxy/server/proxy_config.h"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace raftproxy {
namespace {

class TempConfig {
 public:
  explicit TempConfig(const std::string& contents) {
    char pattern[] = "/tmp/raftproxy-config-XXXXXX";
    const char* created = ::mkdtemp(pattern);
    if (created == nullptr) {
      throw std::runtime_error("mkdtemp failed");
    }
    directory_ = created;
    path_ = directory_ + "/proxy.conf";
    std::ofstream output(path_);
    output << contents;
  }

  ~TempConfig() {
    std::error_code error;
    std::filesystem::remove_all(directory_, error);
  }

  const std::string& path() const { return path_; }

 private:
  std::string directory_;
  std::string path_;
};

std::vector<char*> Arguments(
    const std::vector<std::string>& values,
    std::vector<std::string>* storage) {
  *storage = values;
  std::vector<char*> arguments;
  for (std::string& value : *storage) {
    arguments.push_back(value.data());
  }
  return arguments;
}

TEST(ProxyConfigTest, LoadsFileThenAppliesCommandLine) {
  TempConfig file(
      "pd_endpoints=127.0.0.1:19001,127.0.0.1:19002\n"
      "listen_ip=127.0.0.1\n"
      "port=16379\n"
      "rate_capacity=2000\n"
      "rate_refill=1000.5\n"
      "lock_ttl_ms=4000\n");
  std::vector<std::string> storage;
  std::vector<char*> arguments = Arguments(
      {"raftproxy", "--config=" + file.path(), "--port=26379"},
      &storage);
  ProxyConfig config;
  bool help = false;
  const raftkv::Status status =
      ParseProxyCommandLine(
          static_cast<int>(arguments.size()),
          arguments.data(), &config, &help);
  ASSERT_TRUE(status.ok()) << status.ToString();
  EXPECT_FALSE(help);
  ASSERT_EQ(config.pd_endpoints.size(), 2U);
  EXPECT_EQ(config.port, 26379U);
  EXPECT_EQ(config.rate_capacity, 2000U);
  EXPECT_DOUBLE_EQ(config.rate_refill, 1000.5);
  EXPECT_EQ(config.lock_ttl_ms, 4000U);
}

TEST(ProxyConfigTest, RejectsConflictingEndpointSources) {
  TempConfig file(
      "pd_endpoint=127.0.0.1:19001\n"
      "pd_endpoints=127.0.0.1:19002\n");
  std::vector<std::string> storage;
  std::vector<char*> arguments =
      Arguments({"raftproxy", "--config", file.path()}, &storage);
  ProxyConfig config;
  bool help = false;
  EXPECT_EQ(ParseProxyCommandLine(
                static_cast<int>(arguments.size()),
                arguments.data(), &config, &help)
                .code(),
            raftkv::Code::kInvalidArgument);

  arguments = Arguments(
      {"raftproxy", "--pd=127.0.0.1:19001",
       "--pd-endpoints=127.0.0.1:19002"},
      &storage);
  EXPECT_EQ(ParseProxyCommandLine(
                static_cast<int>(arguments.size()),
                arguments.data(), &config, &help)
                .code(),
            raftkv::Code::kInvalidArgument);
}

#if RAFTPROXY_ENABLE_TELEMETRY
TEST(ProxyConfigTest, ParsesMetricsOptionsInBothForms) {
  std::vector<std::string> storage;
  std::vector<char*> arguments = Arguments(
      {"raftproxy", "--pd=127.0.0.1:19001", "--metrics-bind",
       "0.0.0.0", "--metrics-port", "9103", "--metrics-nice=10"},
      &storage);
  ProxyConfig config;
  bool help = false;
  const raftkv::Status status =
      ParseProxyCommandLine(
          static_cast<int>(arguments.size()),
          arguments.data(), &config, &help);
  ASSERT_TRUE(status.ok()) << status.ToString();
  EXPECT_EQ(config.metrics_bind, "0.0.0.0");
  EXPECT_EQ(config.metrics_port, 9103U);
  EXPECT_EQ(config.metrics_nice, 10);
}
#else
TEST(ProxyConfigTest, RejectsMetricsPortWhenTelemetryIsDisabled) {
  std::vector<std::string> storage;
  std::vector<char*> arguments = Arguments(
      {"raftproxy", "--pd=127.0.0.1:19001", "--metrics-port",
       "9103"},
      &storage);
  ProxyConfig config;
  bool help = false;
  const raftkv::Status status =
      ParseProxyCommandLine(
          static_cast<int>(arguments.size()),
          arguments.data(), &config, &help);
  EXPECT_EQ(status.code(), raftkv::Code::kInvalidArgument);
  EXPECT_NE(
      status.ToString().find("RAFTPROXY_ENABLE_TELEMETRY"),
      std::string::npos);
}
#endif

}  // namespace
}  // namespace raftproxy
