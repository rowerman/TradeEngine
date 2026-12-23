#pragma once

#include <cstdint>

#include "feedhub/storage/kv_market_store.h"

namespace raftkv {
class KVClient;
}

namespace feedhub {

// 将 RaftKV 异步 KVClient 适配为行情存储的同步 KV 端口。
class RaftKvMarketKvClient final : public MarketKvClient {
 public:
  explicit RaftKvMarketKvClient(
      raftkv::KVClient* client,
      std::uint32_t scan_page_size = 10'000);

  MarketKvGetStatus Get(
      std::string_view key,
      std::string* value) override;
  bool Apply(
      std::span<const MarketKvMutation> mutations) override;
  bool Scan(
      std::string_view start_key,
      std::string_view end_key,
      std::vector<MarketKvEntry>* entries) override;

 private:
  raftkv::KVClient* client_;
  std::uint32_t scan_page_size_;
};

}  // namespace feedhub
