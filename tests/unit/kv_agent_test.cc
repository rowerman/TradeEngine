#include "raftpd/integration/kv_agent.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "raftkv/common/status.h"

namespace raftpd {
namespace {

std::vector<char*> Arguments(
    const std::vector<std::string>& values,
    std::vector<std::string>* storage) {
  *storage = values;
  std::vector<char*> arguments;
  arguments.reserve(storage->size());
  for (std::string& value : *storage) {
    arguments.push_back(value.data());
  }
  return arguments;
}

class TempAgentConfig {
 public:
  explicit TempAgentConfig(const std::string& contents) {
    char pattern[] = "/tmp/raftpd-agent-config-XXXXXX";
    const char* created = ::mkdtemp(pattern);
    if (created == nullptr) {
      throw std::runtime_error("mkdtemp failed");
    }
    directory_ = created;
    path_ = directory_ + "/agent.conf";
    std::ofstream output(path_);
    output << contents;
  }

  ~TempAgentConfig() {
    std::error_code error;
    std::filesystem::remove_all(directory_, error);
  }

  const std::string& path() const { return path_; }

 private:
  std::string directory_;
  std::string path_;
};

TEST(KvAgentTest, ParsesEndpointsAndRuntimeOptions) {
  std::vector<std::string> storage;
  std::vector<char*> arguments = Arguments(
      {"pd_kv_agent",
       "--pd-endpoints=127.0.0.1:19001,127.0.0.1:19002",
       "--kv-nodes=1@127.0.0.1:20001,2@127.0.0.1:20002",
       "--region-id", "7", "--interval-ms=250",
       "--timeout-ms=750", "--capacity-bytes=4096"},
      &storage);
  integration::KvAgentConfig config;
  bool help = false;
  ASSERT_TRUE(integration::ParseKvAgentCommandLine(
                  static_cast<int>(arguments.size()),
                  arguments.data(), &config, &help)
                  .ok());
  EXPECT_FALSE(help);
  ASSERT_EQ(config.pd_endpoints.size(), 2U);
  EXPECT_EQ(config.pd_endpoints[1].port, 19002U);
  ASSERT_EQ(config.kv_nodes.size(), 2U);
  EXPECT_EQ(config.kv_nodes[0].node_id, 1U);
  EXPECT_EQ(config.kv_nodes[1].endpoint.host, "127.0.0.1");
  EXPECT_EQ(config.region_id, 7U);
  EXPECT_EQ(config.interval_ms, 250U);
  EXPECT_EQ(config.timeout_ms, 750U);
  EXPECT_EQ(config.store_capacity_bytes, 4096U);
}

TEST(KvAgentTest, HandlesHelpAndRejectsInvalidInput) {
  std::vector<std::string> storage;
  std::vector<char*> arguments =
      Arguments({"pd_kv_agent", "--help"}, &storage);
  integration::KvAgentConfig config;
  bool help = false;
  ASSERT_TRUE(integration::ParseKvAgentCommandLine(
                  static_cast<int>(arguments.size()),
                  arguments.data(), &config, &help)
                  .ok());
  EXPECT_TRUE(help);

  arguments = Arguments(
      {"pd_kv_agent", "--pd-endpoints=127.0.0.1:19001"},
      &storage);
  EXPECT_EQ(integration::ParseKvAgentCommandLine(
                static_cast<int>(arguments.size()),
                arguments.data(), &config, &help)
                .code(),
            raftkv::Code::kInvalidArgument);

  arguments = Arguments(
      {"pd_kv_agent",
       "--pd-endpoints=127.0.0.1:19001",
       "--kv-nodes=1@127.0.0.1:20001,1@127.0.0.1:20002"},
      &storage);
  EXPECT_EQ(integration::ParseKvAgentCommandLine(
                static_cast<int>(arguments.size()),
                arguments.data(), &config, &help)
                .code(),
            raftkv::Code::kInvalidArgument);
}

TEST(KvAgentTest, RejectsInvalidRuntimeArguments) {
  integration::KvAgentConfig config;
  std::atomic<bool> stop{false};
  EXPECT_EQ(integration::RunKvAgent(config, nullptr).code(),
            raftkv::Code::kInvalidArgument);
  EXPECT_EQ(integration::RunKvAgent(config, &stop).code(),
            raftkv::Code::kInvalidArgument);
}

TEST(KvAgentTest, LoadsConfigThenAppliesCommandLineOverrides) {
  TempAgentConfig file(
      "pd_endpoints=127.0.0.1:19001,127.0.0.1:19002\n"
      "kv_nodes=1@127.0.0.1:20001,2@127.0.0.1:20002\n"
      "region_id=7\n"
      "interval_ms=200\n"
      "timeout_ms=1000\n"
      "capacity_bytes=4096\n");
  std::vector<std::string> storage;
  std::vector<char*> arguments = Arguments(
      {"pd_kv_agent", "--config=" + file.path(),
       "--interval-ms=350"},
      &storage);
  integration::KvAgentConfig config;
  bool help = false;
  const raftkv::Status status =
      integration::ParseKvAgentCommandLine(
          static_cast<int>(arguments.size()),
          arguments.data(), &config, &help);
  ASSERT_TRUE(status.ok()) << status.ToString();
  EXPECT_EQ(config.pd_endpoints.size(), 2U);
  EXPECT_EQ(config.region_id, 7U);
  EXPECT_EQ(config.interval_ms, 350U);
}

TEST(KvAgentTest, RejectsUnknownConfigKeys) {
  TempAgentConfig file(
      "pd_endpoints=127.0.0.1:19001\n"
      "kv_nodes=1@127.0.0.1:20001\n"
      "unknown=1\n");
  std::vector<std::string> storage;
  std::vector<char*> arguments =
      Arguments({"pd_kv_agent", "--config", file.path()}, &storage);
  integration::KvAgentConfig config;
  bool help = false;
  EXPECT_EQ(integration::ParseKvAgentCommandLine(
                static_cast<int>(arguments.size()),
                arguments.data(), &config, &help)
                .code(),
            raftkv::Code::kInvalidArgument);
}

}  // namespace
}  // namespace raftpd
