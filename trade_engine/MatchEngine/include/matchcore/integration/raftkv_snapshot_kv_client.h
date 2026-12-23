#pragma once

#include <string_view>
#include <vector>

#include "matchcore/persist/kv_snapshot_store.h"

namespace raftkv {
class KVClient;
}

namespace matchcore {

// 将 RaftKV 的异步 KVClient 适配为同步快照 KV 端口。
class RaftKvSnapshotKvClient final : public SnapshotKvClient {
 public:
  explicit RaftKvSnapshotKvClient(raftkv::KVClient* client);

  SnapshotKvGetStatus Get(std::string_view key,
                          std::string* value) override;
  bool Apply(std::span<const SnapshotKvMutation> mutations) override;
  bool Scan(std::string_view start_key, std::string_view end_key,
            std::vector<SnapshotKvEntry>* entries) override;

 private:
  raftkv::KVClient* client_;
};

}  // namespace matchcore
