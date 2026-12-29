#ifndef RAFTPROXY_SERVER_SLOW_LOG_H_
#define RAFTPROXY_SERVER_SLOW_LOG_H_

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "raftproxy/protocol/resp_value.h"

namespace raftproxy {

namespace slow_log_detail {

// ASCII 小写化，避免依赖 locale。
inline char ToLowerAscii(char character) noexcept {
  if (character >= 'A' && character <= 'Z') {
    return static_cast<char>(character - ('A' - 'a'));
  }
  return character;
}

// 仅 BulkString/SimpleString 视为合法字符串参数。
inline bool IsStringElement(const RespValue& value) noexcept {
  return value.type == RespType::kBulkString ||
         value.type == RespType::kSimpleString;
}

// 大小写不敏感比较命令名。
inline bool EqualsIgnoreCase(std::string_view left,
                             std::string_view right) noexcept {
  if (left.size() != right.size()) {
    return false;
  }
  for (std::size_t index = 0; index < left.size(); ++index) {
    if (ToLowerAscii(left[index]) != ToLowerAscii(right[index])) {
      return false;
    }
  }
  return true;
}

// 严格解析非负十进制整数，拒绝空串、符号与溢出。
inline bool ParseNonNegativeInteger(std::string_view text,
                                    std::size_t* value) noexcept {
  if (text.empty() || value == nullptr) {
    return false;
  }
  constexpr std::uint64_t kMax = std::numeric_limits<std::size_t>::max();
  std::uint64_t result = 0;
  for (char character : text) {
    if (character < '0' || character > '9') {
      return false;
    }
    const std::uint64_t digit =
        static_cast<std::uint64_t>(character - '0');
    if (result > (kMax - digit) / 10U) {
      return false;
    }
    result = result * 10U + digit;
  }
  *value = static_cast<std::size_t>(result);
  return true;
}

}  // namespace slow_log_detail

// 单条慢查询记录。
struct SlowLogEntry {
  std::uint64_t id = 0;
  std::int64_t timestamp_us = 0;
  std::uint64_t duration_us = 0;
  std::vector<std::string> args;
};

// 慢查询日志容量与阈值配置。
struct SlowLogOptions {
  std::size_t max_entries = 128;
  std::uint64_t threshold_us = 10000;
};

// 线程安全的定长环形慢查询日志，内存占用 O(1) 有界。
class SlowLog {
 public:
  explicit SlowLog(SlowLogOptions options = {}) : options_(options) {
    entries_.resize(options_.max_entries);
  }

  // 仅记录超过阈值的命令；参数最多 32 个且每个截断至 128 字节。
  void MaybeRecord(std::uint64_t duration_us, const RespValue& command) {
    if (options_.max_entries == 0 ||
        duration_us <= options_.threshold_us) {
      return;
    }
    SlowLogEntry entry;
    entry.timestamp_us =
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count();
    entry.duration_us = duration_us;
    constexpr std::size_t kMaxArgs = 32;
    constexpr std::size_t kMaxArgBytes = 128;
    if (command.type == RespType::kArray) {
      const std::size_t arg_count =
          command.elements.size() < kMaxArgs
              ? command.elements.size()
              : kMaxArgs;
      entry.args.reserve(arg_count);
      // AUTH 的后续参数为明文口令，统一脱敏后再入慢日志。
      const bool is_auth =
          !command.elements.empty() &&
          slow_log_detail::IsStringElement(command.elements[0]) &&
          slow_log_detail::EqualsIgnoreCase(
              command.elements[0].text, "AUTH");
      for (std::size_t index = 0; index < arg_count; ++index) {
        if (is_auth && index >= 1) {
          entry.args.emplace_back("***");
          continue;
        }
        const std::string& arg = command.elements[index].text;
        entry.args.push_back(
            arg.size() > kMaxArgBytes
                ? arg.substr(0, kMaxArgBytes)
                : arg);
      }
    } else if (command.type == RespType::kBulkString) {
      const std::string& arg = command.text;
      entry.args.push_back(
          arg.size() > kMaxArgBytes
              ? arg.substr(0, kMaxArgBytes)
              : arg);
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (entries_.empty()) {
      return;
    }
    entry.id = next_id_++;
    entries_[next_index_] = std::move(entry);
    next_index_ = (next_index_ + 1U) % entries_.size();
    if (size_ < entries_.size()) {
      ++size_;
    }
  }

  // 按最新在前返回记录；limit 为 0 返回全部已存条目。
  std::vector<SlowLogEntry> Get(std::size_t limit = 0) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (size_ == 0 || entries_.empty()) {
      return {};
    }
    const std::size_t count =
        (limit == 0 || limit > size_) ? size_ : limit;
    std::vector<SlowLogEntry> result;
    result.reserve(count);
    const std::size_t capacity = entries_.size();
    for (std::size_t offset = 0; offset < count; ++offset) {
      const std::size_t index =
          (next_index_ + capacity - 1U - offset) % capacity;
      result.push_back(entries_[index]);
    }
    return result;
  }

  std::size_t Size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return size_;
  }

  void Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    // 释放旧参数内存，避免残留潜在敏感命令参数。
    for (SlowLogEntry& entry : entries_) {
      entry.args.clear();
    }
    size_ = 0;
    next_index_ = 0;
  }

  std::uint64_t threshold_us() const noexcept {
    return options_.threshold_us;
  }

  std::size_t max_entries() const noexcept {
    return options_.max_entries;
  }

  // 格式化为 SLOWLOG GET 响应：[[id, timestamp_sec, duration_us, [args...]], ...]。
  RespValue FormatGetResponse(std::size_t limit = 0) const {
    const std::vector<SlowLogEntry> entries = Get(limit);
    RespValue response;
    response.type = RespType::kArray;
    response.elements.reserve(entries.size());
    for (const SlowLogEntry& entry : entries) {
      RespValue item;
      item.type = RespType::kArray;
      item.elements.reserve(4);

      RespValue id_value;
      id_value.type = RespType::kInteger;
      id_value.integer = static_cast<std::int64_t>(entry.id);
      item.elements.push_back(std::move(id_value));

      RespValue timestamp_value;
      timestamp_value.type = RespType::kInteger;
      timestamp_value.integer = entry.timestamp_us / 1000000;
      item.elements.push_back(std::move(timestamp_value));

      RespValue duration_value;
      duration_value.type = RespType::kInteger;
      duration_value.integer = static_cast<std::int64_t>(entry.duration_us);
      item.elements.push_back(std::move(duration_value));

      RespValue args_value;
      args_value.type = RespType::kArray;
      args_value.elements.reserve(entry.args.size());
      for (const std::string& arg : entry.args) {
        RespValue arg_value;
        arg_value.type = RespType::kBulkString;
        arg_value.text = arg;
        args_value.elements.push_back(std::move(arg_value));
      }
      item.elements.push_back(std::move(args_value));
      response.elements.push_back(std::move(item));
    }
    return response;
  }

  // 拦截 SLOWLOG 子命令；非 SLOWLOG 命令返回空。
  std::optional<RespValue> TryHandleSlowLogCommand(
      const RespValue& command) {
    if (command.type != RespType::kArray ||
        command.elements.empty() ||
        !slow_log_detail::IsStringElement(command.elements[0]) ||
        !slow_log_detail::EqualsIgnoreCase(
            command.elements[0].text, "SLOWLOG")) {
      return std::nullopt;
    }
    // 命中 SLOWLOG 后，所有后续参数必须是字符串。
    for (std::size_t index = 1; index < command.elements.size(); ++index) {
      if (!slow_log_detail::IsStringElement(command.elements[index])) {
        return MakeError("ERR SLOWLOG arguments must be strings");
      }
    }
    if (command.elements.size() < 2) {
      return MakeError(
          "ERR wrong number of arguments for 'SLOWLOG' command");
    }
    const std::string& subcommand = command.elements[1].text;
    if (slow_log_detail::EqualsIgnoreCase(subcommand, "GET")) {
      if (command.elements.size() != 2 &&
          command.elements.size() != 3) {
        return MakeError(
            "ERR wrong number of arguments for 'SLOWLOG GET' command");
      }
      std::size_t limit = 0;
      if (command.elements.size() == 3 &&
          !slow_log_detail::ParseNonNegativeInteger(
              command.elements[2].text, &limit)) {
        return MakeError("ERR value is not an integer or out of range");
      }
      return FormatGetResponse(limit);
    }
    if (slow_log_detail::EqualsIgnoreCase(subcommand, "LEN")) {
      if (command.elements.size() != 2) {
        return MakeError(
            "ERR wrong number of arguments for 'SLOWLOG LEN' command");
      }
      RespValue response;
      response.type = RespType::kInteger;
      response.integer = static_cast<std::int64_t>(Size());
      return response;
    }
    if (slow_log_detail::EqualsIgnoreCase(subcommand, "RESET")) {
      if (command.elements.size() != 2) {
        return MakeError(
            "ERR wrong number of arguments for 'SLOWLOG RESET' command");
      }
      Reset();
      return MakeSimpleOk();
    }
    // 不回显非法子命令，避免响应行被注入控制字符。
    return MakeError("ERR unknown subcommand");
  }

 private:
  SlowLogOptions options_;
  mutable std::mutex mutex_;
  std::vector<SlowLogEntry> entries_;
  std::size_t next_index_ = 0;
  std::size_t size_ = 0;
  std::uint64_t next_id_ = 0;
};

}  // namespace raftproxy

#endif  // RAFTPROXY_SERVER_SLOW_LOG_H_
