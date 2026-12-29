#include "raftproxy/query/kvql_executor.h"

#include <cstddef>
#include <exception>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "raftproxy/query/kvql_parser.h"
#include "raftproxy/server/scatter_gather.h"
#include "raftproxy/storage_client/kv_backend_client.h"

namespace raftproxy {

static_assert(kMaxKvqlScanLimit == kMaxKvScanLimit,
              "KVQL 解析器与后端 Scan 上限必须保持一致");

namespace {

// 将 GET 后端业务状态映射为通用 Status。
raftkv::Status MapGetFailure(KvResponseStatus status,
                             std::string_view message) {
  std::string detail(message.empty()
                         ? std::string_view("RaftKV request failed")
                         : message);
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

// 计算前缀扫描的半开区间右边界 [prefix, next)。
// 从末尾找到首个非 0xFF 字节加 1 并截断；全 0xFF 返回空串表示无上界。
std::string NextPrefix(std::string_view prefix) {
  std::string end(prefix);
  for (std::size_t index = end.size(); index > 0; --index) {
    const unsigned char byte =
        static_cast<unsigned char>(end[index - 1]);
    if (byte != 0xff) {
      end[index - 1] = static_cast<char>(byte + 1);
      end.resize(index);
      return end;
    }
  }
  return std::string();
}

}  // namespace

KvqlExecutor::KvqlExecutor(KvBackendClient* backend,
                           ScatterGather* scatter_gather)
    : backend_(backend), scatter_gather_(scatter_gather) {
  if (backend_ == nullptr) {
    throw std::invalid_argument("KvqlExecutor 的后端不能为空");
  }
  if (scatter_gather_ == nullptr) {
    throw std::invalid_argument(
        "KvqlExecutor 的 ScatterGather 不能为空");
  }
}

KvqlExecutor::~KvqlExecutor() = default;

Task<StatusOr<KvqlResult>> KvqlExecutor::Execute(
    std::string_view query,
    KvqlParserOptions options) {
  try {
    StatusOr<KvqlStatement> parsed = ParseKvql(query, options);
    if (!parsed.ok()) {
      co_return parsed.status();
    }
    co_return co_await ExecuteStatement(std::move(parsed).value());
  } catch (const std::exception& error) {
    co_return raftkv::Status::IOError(
        std::string("KVQL execution failed: ") + error.what());
  } catch (...) {
    co_return raftkv::Status::IOError("KVQL execution failed");
  }
}

Task<StatusOr<KvqlResult>> KvqlExecutor::ExecuteStatement(
    KvqlStatement statement) {
  try {
    switch (statement.type) {
      case KvqlStatementType::kGet: {
        if (statement.key.empty()) {
          co_return raftkv::Status::InvalidArgument(
              "GET key 不能为空");
        }
        // statement 按值存放于协程帧，co_await 挂起后仍保持有效。
        StatusOr<KvResponse> response_result =
            co_await backend_->ExecuteOnKey(
                statement.key, KvOperation::kGet);
        if (!response_result.ok()) {
          co_return response_result.status();
        }
        KvResponse response = std::move(response_result).value();
        if (response.status == KvResponseStatus::kNotFound) {
          co_return KvqlResult{};
        }
        if (response.status != KvResponseStatus::kOk) {
          co_return MapGetFailure(response.status, response.message);
        }
        KvqlResult result;
        result.entries.push_back(KvKeyValue{
            std::move(statement.key), std::move(response.value)});
        co_return result;
      }

      case KvqlStatementType::kScan: {
        if (statement.key.empty() || statement.limit == 0 ||
            statement.limit > kMaxKvqlScanLimit) {
          co_return raftkv::Status::InvalidArgument(
              "SCAN 需要非空前缀与合法 LIMIT");
        }
        // 将前缀转换为半开区间 [prefix, next_prefix)。
        const std::string end_key = NextPrefix(statement.key);
        StatusOr<std::vector<KvKeyValue>> scanned =
            co_await scatter_gather_->ExecuteScanEntries(
                statement.key, end_key, statement.limit);
        if (!scanned.ok()) {
          co_return scanned.status();
        }
        KvqlResult result;
        std::vector<KvKeyValue> entries = std::move(scanned).value();
        result.entries.reserve(entries.size());
        // 有序结果中遇到首个非前缀 Key 即停止，防御异常后端与无上界场景；
        // 正常有序后端不会出现非前缀 Key，若后端异常返回脏数据则在
        // ExecuteScanEntries 完成后再截断。
        for (KvKeyValue& entry : entries) {
          if (!entry.key.starts_with(statement.key)) {
            break;
          }
          result.entries.push_back(std::move(entry));
        }
        co_return result;
      }

      case KvqlStatementType::kSelect: {
        if (statement.key.empty() || statement.end_key.empty() ||
            statement.key >= statement.end_key || statement.limit == 0 ||
            statement.limit > kMaxKvqlScanLimit) {
          co_return raftkv::Status::InvalidArgument(
              "SELECT 需要非空区间且 start < end 与合法 LIMIT");
        }
        // SELECT BETWEEN 与 ExecuteScanEntries 一致，为半开区间 [start, end)。
        StatusOr<std::vector<KvKeyValue>> scanned =
            co_await scatter_gather_->ExecuteScanEntries(
                statement.key, statement.end_key, statement.limit);
        if (!scanned.ok()) {
          co_return scanned.status();
        }
        co_return KvqlResult{std::move(scanned).value()};
      }
    }
    co_return raftkv::Status::InvalidArgument("未知的 KVQL 语句类型");
  } catch (const std::exception& error) {
    co_return raftkv::Status::IOError(
        std::string("KVQL execution failed: ") + error.what());
  } catch (...) {
    co_return raftkv::Status::IOError("KVQL execution failed");
  }
}

}  // namespace raftproxy
