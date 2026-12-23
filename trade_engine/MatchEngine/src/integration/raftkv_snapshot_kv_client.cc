#include "matchcore/integration/raftkv_snapshot_kv_client.h"

#include <algorithm>
#include <future>
#include <optional>
#include <stdexcept>
#include <utility>

#include "raftkv/client/kv_client.h"

namespace matchcore {
namespace {

std::optional<std::string> NextKeyAfter(std::string_view key) {
  std::string next(key);
  for (std::size_t index = next.size(); index > 0; --index) {
    const unsigned char byte =
        static_cast<unsigned char>(next[index - 1]);
    if (byte == 0xff) {
      continue;
    }
    next[index - 1] = static_cast<char>(byte + 1);
    next.resize(index);
    return next;
  }
  return std::nullopt;
}

bool WaitForWrite(raftkv::KVClient& client, std::string key,
                  std::optional<std::string> value,
                  bool allow_not_found) {
  std::promise<raftkv::Status> promise;
  std::future<raftkv::Status> future = promise.get_future();
  raftkv::KVClientWriteCallback callback =
      [&promise](raftkv::Status status) {
        promise.set_value(std::move(status));
      };

  raftkv::Status accepted =
      value.has_value()
          ? client.Put(std::move(key), std::move(*value),
                       std::move(callback))
          : client.Delete(std::move(key), std::move(callback));
  if (!accepted.ok()) {
    return false;
  }
  const raftkv::Status status = future.get();
  return status.ok() ||
         (allow_not_found && status.code() == raftkv::Code::kNotFound);
}

}  // namespace

RaftKvSnapshotKvClient::RaftKvSnapshotKvClient(raftkv::KVClient* client)
    : client_(client) {
  if (client_ == nullptr) {
    throw std::invalid_argument("RaftKV KVClient 不能为空");
  }
}

SnapshotKvGetStatus RaftKvSnapshotKvClient::Get(
    std::string_view key, std::string* value) {
  if (value == nullptr) {
    return SnapshotKvGetStatus::kError;
  }

  struct GetResult {
    raftkv::Status status;
    std::string value;
  };
  std::promise<GetResult> promise;
  std::future<GetResult> future = promise.get_future();
  const raftkv::Status accepted = client_->Get(
      std::string(key), raftkv::KVReadMode::kReadIndex,
      [&promise](raftkv::Status status, std::string result) {
        promise.set_value({std::move(status), std::move(result)});
      });
  if (!accepted.ok()) {
    return SnapshotKvGetStatus::kError;
  }

  GetResult result = future.get();
  if (result.status.code() == raftkv::Code::kNotFound) {
    return SnapshotKvGetStatus::kNotFound;
  }
  if (!result.status.ok()) {
    return SnapshotKvGetStatus::kError;
  }
  *value = std::move(result.value);
  return SnapshotKvGetStatus::kOk;
}

bool RaftKvSnapshotKvClient::Apply(
    std::span<const SnapshotKvMutation> mutations) {
  // KVClient 内部串行化写请求；逐项等待可确保 Apply 返回时全部完成。
  for (const SnapshotKvMutation& mutation : mutations) {
    if (mutation.key.empty()) {
      return false;
    }
    if (mutation.type == SnapshotKvMutationType::kPut) {
      if (!WaitForWrite(*client_, mutation.key, mutation.value, false)) {
        return false;
      }
    } else {
      if (!mutation.value.empty() ||
          !WaitForWrite(*client_, mutation.key, std::nullopt, true)) {
        return false;
      }
    }
  }
  return true;
}

bool RaftKvSnapshotKvClient::Scan(
    std::string_view start_key, std::string_view end_key,
    std::vector<SnapshotKvEntry>* entries) {
  if (entries == nullptr) {
    return false;
  }

  std::vector<SnapshotKvEntry> loaded;
  std::string cursor(start_key);
  while (true) {
    struct ScanResult {
      raftkv::Status status;
      raftkv::KVClientScanResult result;
    };
    std::promise<ScanResult> promise;
    std::future<ScanResult> future = promise.get_future();
    const raftkv::Status accepted = client_->Scan(
        cursor, std::string(end_key), raftkv::kKvClientMaxScanLimit,
        [&promise](raftkv::Status status,
                   raftkv::KVClientScanResult result) {
          promise.set_value({std::move(status), std::move(result)});
        });
    if (!accepted.ok()) {
      return false;
    }

    ScanResult result = future.get();
    if (!result.status.ok()) {
      return false;
    }
    std::optional<std::string> next;
    if (result.result.has_more) {
      if (result.result.entries.empty()) {
        return false;
      }
      // 从最后一条 Key 的后继继续扫描，避免重复读取边界 Key。
      next = NextKeyAfter(result.result.entries.back().first);
    }
    for (auto& [key, value] : result.result.entries) {
      loaded.push_back({std::move(key), std::move(value)});
    }
    if (!result.result.has_more) {
      break;
    }
    if (!next.has_value()) {
      return false;
    }
    if (!end_key.empty() && *next >= end_key) {
      break;
    }
    cursor = std::move(*next);
  }

  *entries = std::move(loaded);
  return true;
}

}  // namespace matchcore
