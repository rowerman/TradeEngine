#include "raftproxy/server/command_dispatcher.h"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "raftproxy/common/status_or.h"
#include "raftproxy/storage_client/kv_backend_client.h"

namespace raftproxy {
namespace {

bool IsString(const RespValue& value) {
  return value.type == RespType::kBulkString ||
         value.type == RespType::kSimpleString;
}

std::string UpperAscii(std::string_view text) {
  std::string result(text);
  for (char& character : result) {
    if (character >= 'a' && character <= 'z') {
      character = static_cast<char>(character - 'a' + 'A');
    }
  }
  return result;
}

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

RespValue MakeProtocolError(std::string_view detail) {
  return MakeError("ERR Protocol error: " + SingleLine(detail));
}

RespValue MakeSimpleString(std::string value) {
  RespValue response;
  response.type = RespType::kSimpleString;
  response.text = std::move(value);
  return response;
}

RespValue MakeBulkString(std::string value) {
  RespValue response;
  response.type = RespType::kBulkString;
  response.text = std::move(value);
  return response;
}

RespValue MakeInteger(std::int64_t value) {
  RespValue response;
  response.type = RespType::kInteger;
  response.integer = value;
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

constexpr std::size_t kDefaultRScanCount = 10U;
constexpr std::size_t kMaxRScanCount = 1000U;

// 将二进制安全 Key 编码为小写十六进制文本。
std::string HexEncode(std::string_view data) {
  static constexpr char kHexDigits[] = "0123456789abcdef";
  std::string result;
  result.reserve(data.size() * 2);
  for (const char character : data) {
    const unsigned char byte = static_cast<unsigned char>(character);
    result.push_back(kHexDigits[byte >> 4]);
    result.push_back(kHexDigits[byte & 0x0FU]);
  }
  return result;
}

int HexNibble(char character) {
  if (character >= '0' && character <= '9') {
    return character - '0';
  }
  if (character >= 'a' && character <= 'f') {
    return character - 'a' + 10;
  }
  if (character >= 'A' && character <= 'F') {
    return character - 'A' + 10;
  }
  return -1;
}

// 解析 RSCAN 游标：仅接受 "0" 或 "1:<偶数位十六进制>"。
bool ParseRScanCursor(std::string_view cursor, bool* from_start,
                      std::string* resume_key) {
  if (cursor == "0") {
    *from_start = true;
    resume_key->clear();
    return true;
  }
  if (cursor.size() < 3 || cursor[0] != '1' || cursor[1] != ':') {
    return false;
  }
  const std::string_view hex = cursor.substr(2);
  if (hex.empty() || hex.size() % 2 != 0) {
    return false;
  }
  std::string decoded;
  decoded.reserve(hex.size() / 2);
  for (std::size_t index = 0; index < hex.size(); index += 2) {
    const int high = HexNibble(hex[index]);
    const int low = HexNibble(hex[index + 1]);
    if (high < 0 || low < 0) {
      return false;
    }
    decoded.push_back(static_cast<char>((high << 4) | low));
  }
  *from_start = false;
  *resume_key = std::move(decoded);
  return true;
}

// 计算前缀扫描的字典序最小开区间上界；全 0xFF 前缀返回空串表示无上界。
std::string PrefixUpperBound(std::string_view prefix) {
  std::string upper(prefix);
  for (std::size_t index = upper.size(); index > 0; --index) {
    const unsigned char byte =
        static_cast<unsigned char>(upper[index - 1]);
    if (byte == 0xFFU) {
      continue;
    }
    upper[index - 1] = static_cast<char>(byte + 1U);
    upper.resize(index);
    return upper;
  }
  return std::string();
}

// 解析严格正整数 COUNT 并裁剪到上限；非法返回 false。
bool ParseRScanCount(std::string_view text, std::size_t* count) {
  if (text.empty()) {
    return false;
  }
  for (const char character : text) {
    if (character < '0' || character > '9') {
      return false;
    }
  }
  std::uint64_t parsed = 0;
  const auto [end, error] = std::from_chars(
      text.data(), text.data() + text.size(), parsed);
  if (error != std::errc{} ||
      end != text.data() + text.size() || parsed == 0) {
    return false;
  }
  *count = parsed > kMaxRScanCount
               ? kMaxRScanCount
               : static_cast<std::size_t>(parsed);
  return true;
}

bool StartsWith(std::string_view text, std::string_view prefix) {
  return text.size() >= prefix.size() &&
         text.compare(0, prefix.size(), prefix) == 0;
}

RespValue WrongArity(std::string_view command_name) {
  return MakeRedisError(
      "wrong number of arguments for '" +
      SingleLine(command_name) + "' command");
}

constexpr std::string_view kDefaultServerInfo =
    "# Server\r\nraftproxy_version:0.1.0\r\n";
constexpr std::string_view kDefaultClientsInfo =
    "# Clients\r\nconnected_clients:0\r\n";
constexpr std::string_view kDefaultStatsInfo =
    "# Stats\r\ntotal_commands_processed:0\r\n";

std::string DefaultInfoSection(std::string_view section) {
  if (section == "SERVER") {
    return std::string(kDefaultServerInfo);
  }
  if (section == "CLIENTS") {
    return std::string(kDefaultClientsInfo);
  }
  if (section == "STATS") {
    return std::string(kDefaultStatsInfo);
  }
  return std::string(kDefaultServerInfo) +
         std::string(kDefaultClientsInfo) +
         std::string(kDefaultStatsInfo);
}

// 从完整 INFO 文本中提取指定 "# <Section>" 段落。
std::string FilterInfoSection(const std::string& info,
                              std::string_view section) {
  const std::string target = "# " + UpperAscii(section);
  std::string result;
  bool matching = false;
  std::size_t start = 0;
  while (start < info.size()) {
    std::size_t end = info.find('\n', start);
    const bool has_newline = end != std::string::npos;
    if (!has_newline) {
      end = info.size();
    }
    const std::string_view line(info.data() + start, end - start);
    std::string trimmed(line);
    while (!trimmed.empty() &&
           (trimmed.back() == '\r' || trimmed.back() == ' ')) {
      trimmed.pop_back();
    }
    if (!trimmed.empty() && trimmed.front() == '#') {
      matching = UpperAscii(trimmed) == target;
    }
    if (matching) {
      result.append(line.data(), line.size());
      if (has_newline) {
        result.push_back('\n');
      }
    }
    start = end + 1;
  }
  return result;
}

}  // namespace

CommandDispatcher::CommandDispatcher(KvBackendClient* backend)
    : backend_(backend), scatter_gather_(backend) {
  if (backend_ == nullptr) {
    throw std::invalid_argument("CommandDispatcher 的后端不能为空");
  }
}

void CommandDispatcher::SetDiagnosticsProvider(
    DiagnosticsProvider provider) {
  diagnostics_ = std::move(provider);
}

Task<RespValue> CommandDispatcher::Execute(
    const RespValue& command) {
  try {
    if (command.type != RespType::kArray ||
        command.elements.empty()) {
      co_return MakeProtocolError(
          "expected a non-empty command array");
    }
    for (const RespValue& element : command.elements) {
      if (!IsString(element)) {
        co_return MakeProtocolError(
            "command arguments must be strings");
      }
    }

    const std::string command_name =
        UpperAscii(command.elements[0].text);

    if (command_name == "GET") {
      if (command.elements.size() != 2) {
        co_return WrongArity(command_name);
      }
      StatusOr<KvResponse> result = co_await backend_->ExecuteOnKey(
          command.elements[1].text, KvOperation::kGet);
      if (!result.ok()) {
        co_return BackendError(result.status());
      }

      KvResponse response = std::move(result).value();
      if (response.status == KvResponseStatus::kOk) {
        co_return MakeBulkString(std::move(response.value));
      }
      if (response.status == KvResponseStatus::kNotFound) {
        co_return RespValue{};
      }
      co_return BackendError(response);
    }

    if (command_name == "SET") {
      if (command.elements.size() != 3) {
        co_return WrongArity(command_name);
      }
      StatusOr<KvResponse> result = co_await backend_->ExecuteOnKey(
          command.elements[1].text, KvOperation::kPut,
          command.elements[2].text);
      if (!result.ok()) {
        co_return BackendError(result.status());
      }

      KvResponse response = std::move(result).value();
      if (response.status == KvResponseStatus::kOk) {
        co_return MakeSimpleOk();
      }
      co_return BackendError(response);
    }

    if (command_name == "DEL") {
      if (command.elements.size() != 2) {
        co_return WrongArity(command_name);
      }
      StatusOr<KvResponse> result = co_await backend_->ExecuteOnKey(
          command.elements[1].text, KvOperation::kDelete);
      if (!result.ok()) {
        co_return BackendError(result.status());
      }

      KvResponse response = std::move(result).value();
      if (response.status == KvResponseStatus::kOk) {
        co_return MakeInteger(1);
      }
      if (response.status == KvResponseStatus::kNotFound) {
        co_return MakeInteger(0);
      }
      co_return BackendError(response);
    }

    if (command_name == "MGET") {
      if (command.elements.size() < 2) {
        co_return WrongArity(command_name);
      }
      std::vector<std::string_view> keys;
      keys.reserve(command.elements.size() - 1);
      for (std::size_t index = 1;
           index < command.elements.size(); ++index) {
        keys.push_back(command.elements[index].text);
      }
      co_return co_await scatter_gather_.ExecuteMGet(keys);
    }

    if (command_name == "MSET") {
      if (command.elements.size() < 3 ||
          command.elements.size() % 2 == 0) {
        co_return WrongArity(command_name);
      }
      std::vector<KvKeyValue> entries;
      entries.reserve((command.elements.size() - 1) / 2);
      for (std::size_t index = 1;
           index < command.elements.size(); index += 2) {
        entries.push_back(KvKeyValue{
            command.elements[index].text,
            command.elements[index + 1].text});
      }
      co_return co_await scatter_gather_.ExecuteMSet(entries);
    }

    if (command_name == "SCAN") {
      if (command.elements.size() != 4) {
        co_return WrongArity(command_name);
      }
      std::size_t parsed_limit = 0;
      const std::string_view limit_text = command.elements[3].text;
      const auto [end, error] = std::from_chars(
          limit_text.data(), limit_text.data() + limit_text.size(),
          parsed_limit);
      if (error != std::errc{} ||
          end != limit_text.data() + limit_text.size() ||
          parsed_limit == 0) {
        co_return MakeRedisError("SCAN limit 无效");
      }
      co_return co_await scatter_gather_.ExecuteScan(
          command.elements[1].text, command.elements[2].text,
          parsed_limit);
    }

    if (command_name == "RSCAN") {
      if (command.elements.size() < 2) {
        co_return WrongArity(command_name);
      }

      // 校验游标格式，避免 "1:" 前缀与用户 Key 内容产生歧义。
      bool from_start = false;
      std::string resume_key;
      if (!ParseRScanCursor(command.elements[1].text, &from_start,
                            &resume_key)) {
        co_return MakeRedisError("invalid cursor");
      }

      // 解析可选参数 MATCH/COUNT，均大小写不敏感且不可重复。
      bool has_match = false;
      std::string prefix;
      bool has_count = false;
      std::size_t count = kDefaultRScanCount;
      std::size_t index = 2;
      while (index < command.elements.size()) {
        const std::string option =
            UpperAscii(command.elements[index].text);
        if (option != "MATCH" && option != "COUNT") {
          co_return MakeRedisError("syntax error");
        }
        if (index + 1 >= command.elements.size()) {
          co_return MakeRedisError("syntax error");
        }
        if (option == "MATCH") {
          if (has_match) {
            co_return MakeRedisError("syntax error");
          }
          has_match = true;
          prefix = command.elements[index + 1].text;
        } else {
          if (has_count) {
            co_return MakeRedisError("syntax error");
          }
          has_count = true;
          if (!ParseRScanCount(command.elements[index + 1].text,
                               &count)) {
            co_return MakeRedisError(
                "value is not an integer or out of range");
          }
        }
        index += 2;
      }

      // 由游标与 MATCH 前缀推导本轮扫描起点及开区间上界。
      std::string start_key =
          from_start ? (has_match ? prefix : std::string())
                     : resume_key;
      std::string end_key;
      if (has_match && !prefix.empty()) {
        end_key = PrefixUpperBound(prefix);
        if (start_key < prefix) {
          start_key = prefix;
        }
      }

      // 范围为空时直接返回标准空页，避免后端报错。
      if (!end_key.empty() && start_key >= end_key) {
        RespValue empty_page;
        empty_page.type = RespType::kArray;
        empty_page.elements.push_back(MakeBulkString("0"));
        RespValue empty_keys;
        empty_keys.type = RespType::kArray;
        empty_page.elements.push_back(std::move(empty_keys));
        co_return empty_page;
      }

      // 多取 1 条用于判断是否还有下一页，并作为下一轮续扫游标。
      RespValue scan_result = co_await scatter_gather_.ExecuteScan(
          start_key, end_key, count + 1);
      if (scan_result.type != RespType::kArray) {
        co_return scan_result;
      }

      // 全 0xFF 前缀无开区间上界，需要在本地按前缀过滤。
      const bool need_prefix_filter =
          has_match && !prefix.empty() && end_key.empty();
      std::vector<RespValue> entries;
      entries.reserve(scan_result.elements.size());
      for (RespValue& element : scan_result.elements) {
        if (need_prefix_filter &&
            !StartsWith(element.text, prefix)) {
          continue;
        }
        entries.push_back(std::move(element));
      }

      std::string next_cursor = "0";
      std::size_t return_count = entries.size();
      if (entries.size() > count) {
        // 多余的那条即下一轮起点，保证严格无重复、无遗漏。
        next_cursor = "1:" + HexEncode(entries[count].text);
        return_count = count;
      }

      RespValue response;
      response.type = RespType::kArray;
      response.elements.push_back(
          MakeBulkString(std::move(next_cursor)));
      RespValue keys;
      keys.type = RespType::kArray;
      keys.elements.reserve(return_count);
      for (std::size_t entry_index = 0; entry_index < return_count;
           ++entry_index) {
        keys.elements.push_back(std::move(entries[entry_index]));
      }
      response.elements.push_back(std::move(keys));
      co_return response;
    }

    if (command_name == "PING") {
      if (command.elements.size() == 1) {
        co_return MakeSimpleString("PONG");
      }
      if (command.elements.size() == 2) {
        // 带参时以 BulkString 原样回显，保持二进制安全。
        co_return MakeBulkString(command.elements[1].text);
      }
      co_return WrongArity(command_name);
    }

    if (command_name == "INFO") {
      if (command.elements.size() > 2) {
        co_return WrongArity(command_name);
      }
      std::string section = "ALL";
      if (command.elements.size() == 2) {
        section = UpperAscii(command.elements[1].text);
        if (section != "DEFAULT" && section != "ALL" &&
            section != "SERVER" && section != "CLIENTS" &&
            section != "STATS" && section != "EVERYTHING") {
          co_return MakeRedisError(
              "unknown INFO section '" +
              SingleLine(command.elements[1].text) + "'");
        }
      }
      const bool single_section = section == "SERVER" ||
                                  section == "CLIENTS" ||
                                  section == "STATS";
      if (diagnostics_.info_provider) {
        std::string info = diagnostics_.info_provider();
        if (single_section) {
          info = FilterInfoSection(info, section);
        }
        co_return MakeBulkString(std::move(info));
      }
      co_return MakeBulkString(
          DefaultInfoSection(single_section ? section : "ALL"));
    }

    if (command_name == "CLIENT") {
      if (command.elements.size() < 2) {
        co_return WrongArity(command_name);
      }
      const std::string subcommand =
          UpperAscii(command.elements[1].text);
      if (subcommand == "LIST") {
        if (command.elements.size() != 2) {
          co_return WrongArity("CLIENT LIST");
        }
        co_return MakeBulkString(
            diagnostics_.client_list_provider
                ? diagnostics_.client_list_provider()
                : std::string());
      }
      co_return MakeRedisError(
          "unknown subcommand '" +
          SingleLine(command.elements[1].text) + "' for 'CLIENT'");
    }

    co_return MakeRedisError(
        "unknown command '" +
        SingleLine(command.elements[0].text) + "'");
  } catch (const std::exception& error) {
    co_return MakeRedisError(
        std::string("command execution failed: ") + error.what());
  } catch (...) {
    co_return MakeRedisError("command execution failed");
  }
}

}  // namespace raftproxy
