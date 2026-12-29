#include "raftproxy/server/scatter_gather.h"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "raftproxy/common/status_or.h"
#include "raftproxy/coro/when_all.h"
#include "raftproxy/storage_client/kv_backend_client.h"

namespace raftproxy {
namespace {

std::string SingleLine(std::string_view text) {
  std::string result(text);
  for (char& character : result) {
    if (character == '\r' || character == '\n') {
      character = ' ';
    }
  }
  return result;
}

RespValue MakeRedisError(std::string_view detail) {
  return MakeError("ERR " + SingleLine(detail));
}

RespValue MakeBulkString(std::string value) {
  RespValue response;
  response.type = RespType::kBulkString;
  response.text = std::move(value);
  return response;
}

RespValue BackendError(const raftkv::Status& status) {
  return MakeRedisError(
      status.message().empty() ? status.ToString() : status.message());
}

RespValue BackendError(const KvResponse& response) {
  return MakeRedisError(
      response.message.empty() ? "RaftKV request failed"
                               : response.message);
}

// 将后端扫描业务状态映射为通用 Status，供非 RESP 调用方使用。
raftkv::Status MapScanFailure(KvResponseStatus status,
                              std::string_view message) {
  std::string detail(message.empty() ? "RaftKV request failed"
                                     : std::string(message));
  switch (status) {
    case KvResponseStatus::kNotFound:
      return raftkv::Status::NotFound(std::move(detail));
    case KvResponseStatus::kNotLeader:
      return raftkv::Status::NotLeader(std::move(detail));
    case KvResponseStatus::kTimeout:
      return raftkv::Status::Timeout(std::move(detail));
    case KvResponseStatus::kInvalidArgument:
      return raftkv::Status::InvalidArgument(std::move(detail));
    case KvResponseStatus::kInternal:
      return raftkv::Status::IOError(std::move(detail));
    case KvResponseStatus::kOk:
      break;
  }
  return raftkv::Status::Corruption("RaftKV 返回了无效业务状态");
}

// 共享分页扫描核心：按页读取 [start_key, end_key)，将每条原始 KV
// 交给 on_entry 消费。调用方负责将返回的 Status 转成各自的错误格式。
template <typename OnEntry>
Task<raftkv::Status> ScanPages(
    KvBackendClient* backend,
    const ScatterGather::ScanPageFetcher* scan_page_fetcher,
    std::string_view start_key,
    std::string_view end_key,
    std::size_t limit,
    OnEntry on_entry) {
  if (limit == 0) {
    co_return raftkv::Status::InvalidArgument(
        "SCAN limit 必须大于 0");
  }
  if (!end_key.empty() && start_key >= end_key) {
    co_return raftkv::Status::InvalidArgument(
        "SCAN 范围为空或反向");
  }

  std::string cursor(start_key);
  std::size_t collected = 0;
  while (collected < limit) {
    const std::size_t remaining = limit - collected;
    const std::size_t page_limit =
        std::min(remaining, kMaxKvScanLimit);
    StatusOr<KvScanResult> page =
        scan_page_fetcher != nullptr && *scan_page_fetcher
            ? co_await (*scan_page_fetcher)(
                  cursor, end_key, page_limit)
            : co_await backend->ExecuteScan(
                  cursor, end_key, page_limit);
    if (!page.ok()) {
      co_return page.status();
    }

    KvScanResult scan = std::move(page).value();
    if (scan.status != KvResponseStatus::kOk) {
      co_return MapScanFailure(scan.status, scan.message);
    }

    for (KvEntry& entry : scan.entries) {
      if (collected >= limit) {
        break;
      }
      if (!end_key.empty() && entry.key >= end_key) {
        co_return raftkv::Status::OK();
      }
      on_entry(std::move(entry));
      ++collected;
    }
    if (collected >= limit || !scan.next_key.has_value()) {
      break;
    }
    // 游标必须严格前进，防止后端异常时死循环。
    if (*scan.next_key <= cursor) {
      co_return raftkv::Status::Corruption("SCAN 未向前推进");
    }
    // 游标越过右边界时立即停止，避免继续发出越界扫描请求。
    if (!end_key.empty() && *scan.next_key >= end_key) {
      break;
    }
    cursor = std::move(*scan.next_key);
  }
  co_return raftkv::Status::OK();
}

}  // namespace

ScatterGather::ScatterGather(KvBackendClient* backend)
    : ScatterGather(backend, ScanPageFetcher()) {}

ScatterGather::ScatterGather(KvBackendClient* backend,
                             ScanPageFetcher scan_page_fetcher)
    : backend_(backend),
      scan_page_fetcher_(std::move(scan_page_fetcher)) {
  if (backend_ == nullptr && !scan_page_fetcher_) {
    throw std::invalid_argument("ScatterGather 的后端不能为空");
  }
}

Task<RespValue> ScatterGather::ExecuteMGet(
    const std::vector<std::string_view>& keys) {
  if (backend_ == nullptr) {
    co_return MakeRedisError("ScatterGather 的后端不能为空");
  }
  try {
    std::vector<Task<StatusOr<KvResponse>>> calls;
    calls.reserve(keys.size());
    for (std::string_view key : keys) {
      calls.push_back(
          backend_->ExecuteOnKey(key, KvOperation::kGet));
    }

    std::vector<StatusOr<KvResponse>> results =
        co_await WhenAll(std::move(calls));
    RespValue response;
    response.type = RespType::kArray;
    response.elements.reserve(results.size());
    for (StatusOr<KvResponse>& result : results) {
      if (!result.ok()) {
        co_return BackendError(result.status());
      }

      KvResponse value = std::move(result).value();
      if (value.status == KvResponseStatus::kOk) {
        response.elements.push_back(
            MakeBulkString(std::move(value.value)));
      } else if (value.status == KvResponseStatus::kNotFound) {
        response.elements.emplace_back();
      } else {
        co_return BackendError(value);
      }
    }
    co_return response;
  } catch (const std::exception& error) {
    co_return MakeRedisError(
        std::string("MGET execution failed: ") + error.what());
  } catch (...) {
    co_return MakeRedisError("MGET execution failed");
  }
}

Task<RespValue> ScatterGather::ExecuteMSet(
    const std::vector<KvKeyValue>& entries) {
  if (backend_ == nullptr) {
    co_return MakeRedisError("ScatterGather 的后端不能为空");
  }
  try {
    // 相同 Key 按最后一次赋值执行，避免并发覆盖顺序不确定。
    std::map<std::string, std::string> latest;
    for (const KvKeyValue& entry : entries) {
      latest[entry.key] = entry.value;
    }

    std::vector<Task<StatusOr<KvResponse>>> calls;
    calls.reserve(latest.size());
    for (const auto& [key, value] : latest) {
      calls.push_back(backend_->ExecuteOnKey(
          key, KvOperation::kPut, value));
    }

    std::vector<StatusOr<KvResponse>> results =
        co_await WhenAll(std::move(calls));
    for (StatusOr<KvResponse>& result : results) {
      if (!result.ok()) {
        co_return BackendError(result.status());
      }
      KvResponse response = std::move(result).value();
      if (response.status != KvResponseStatus::kOk) {
        co_return BackendError(response);
      }
    }
    co_return MakeSimpleOk();
  } catch (const std::exception& error) {
    co_return MakeRedisError(
        std::string("MSET execution failed: ") + error.what());
  } catch (...) {
    co_return MakeRedisError("MSET execution failed");
  }
}

Task<RespValue> ScatterGather::ExecuteScan(
    std::string_view start_key,
    std::string_view end_key,
    std::size_t limit) {
  try {
    RespValue response;
    response.type = RespType::kArray;
    const raftkv::Status status = co_await ScanPages(
        backend_, &scan_page_fetcher_, start_key, end_key, limit,
        [&response](KvEntry&& entry) {
          response.elements.push_back(
              MakeBulkString(std::move(entry.key)));
        });
    if (!status.ok()) {
      co_return BackendError(status);
    }
    co_return response;
  } catch (const std::exception& error) {
    co_return MakeRedisError(
        std::string("SCAN execution failed: ") + error.what());
  } catch (...) {
    co_return MakeRedisError("SCAN execution failed");
  }
}

Task<StatusOr<std::vector<KvKeyValue>>>
ScatterGather::ExecuteScanEntries(std::string_view start_key,
                                  std::string_view end_key,
                                  std::size_t limit) {
  try {
    std::vector<KvKeyValue> entries;
    const raftkv::Status status = co_await ScanPages(
        backend_, &scan_page_fetcher_, start_key, end_key, limit,
        [&entries](KvEntry&& entry) {
          entries.push_back(KvKeyValue{
              std::move(entry.key), std::move(entry.value)});
        });
    if (!status.ok()) {
      co_return status;
    }
    co_return entries;
  } catch (const std::exception& error) {
    co_return raftkv::Status::IOError(
        std::string("SCAN execution failed: ") + error.what());
  } catch (...) {
    co_return raftkv::Status::IOError("SCAN execution failed");
  }
}

}  // namespace raftproxy
