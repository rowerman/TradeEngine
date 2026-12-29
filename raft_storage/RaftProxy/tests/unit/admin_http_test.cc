#include "raftproxy/admin/admin_http_server.h"

#if RAFTPROXY_ENABLE_ADMIN_HTTP

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <fstream>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "pd.pb.h"
#include "raftkv/net/event_loop.h"
#include "raftkv/rpc/kv_methods.h"
#include "raftkv/rpc/rpc_server.h"
#include "raftpd/common/pd_methods.h"
#include "raftproxy/admin/admin_endpoints.h"
#include "raftproxy/coro/executor.h"
#include "raftproxy/protocol/resp_value.h"
#include "raftproxy/route/pd_client.h"
#include "raftproxy/route/region_cache.h"
#include "raftproxy/server/proxy_server.h"
#include "raftproxy/server/session_handler.h"
#include "raftproxy/storage_client/circuit_breaker.h"
#include "raftproxy/storage_client/kv_backend_client.h"
#include "raftproxy/txn/lock_resolver.h"
#include "raftproxy/txn/mvcc_codec.h"
#include "rpc_kv.pb.h"

namespace raftproxy {
namespace {

// 建立到 127.0.0.1 的连接；失败返回 -1。
int ConnectTo(std::uint16_t port) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return -1;
  }
  timeval timeout{};
  timeout.tv_sec = 5;
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  ::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
  int result = 0;
  do {
    result = ::connect(fd, reinterpret_cast<sockaddr*>(&address),
                       sizeof(address));
  } while (result != 0 && errno == EINTR);
  if (result != 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

// 全量发送；使用 MSG_NOSIGNAL 避免对端关闭触发 SIGPIPE。
bool WriteAll(int fd, std::string_view data) {
  std::size_t written = 0;
  while (written < data.size()) {
    const ssize_t count = ::send(fd, data.data() + written,
                                 data.size() - written, MSG_NOSIGNAL);
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count <= 0) {
      return false;
    }
    written += static_cast<std::size_t>(count);
  }
  return true;
}

// 读取固定字节数，处理 EINTR 与半包。
bool ReadExact(int fd, std::size_t expected, std::string* output) {
  output->clear();
  output->resize(expected);
  std::size_t read_bytes = 0;
  while (read_bytes < expected) {
    const ssize_t count = ::recv(fd, output->data() + read_bytes,
                                 expected - read_bytes, 0);
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count <= 0) {
      output->resize(read_bytes);
      return false;
    }
    read_bytes += static_cast<std::size_t>(count);
  }
  return true;
}

// 轻量 RAII 文件描述符包装。
class UniqueFd {
 public:
  explicit UniqueFd(int fd = -1) : fd_(fd) {}
  ~UniqueFd() { Reset(); }

  UniqueFd(const UniqueFd&) = delete;
  UniqueFd& operator=(const UniqueFd&) = delete;

  int get() const { return fd_; }
  bool valid() const { return fd_ >= 0; }
  void Reset() {
    if (fd_ >= 0) {
      ::close(fd_);
      fd_ = -1;
    }
  }

 private:
  int fd_ = -1;
};

struct RawResponse {
  int status = -1;
  std::string status_message;
  std::string status_line;
  std::map<std::string, std::string> headers;
  std::string body;
};

std::string Trim(std::string value) {
  std::size_t begin = 0;
  while (begin < value.size() &&
         (value[begin] == ' ' || value[begin] == '\t')) {
    ++begin;
  }
  std::size_t end = value.size();
  while (end > begin && (value[end - 1] == ' ' || value[end - 1] == '\t')) {
    --end;
  }
  return value.substr(begin, end - begin);
}

std::string LowerAscii(std::string value) {
  for (char& c : value) {
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  return value;
}

// 带接收缓冲的 HTTP 测试客户端，析构时自动关闭 socket。
class HttpClient {
 public:
  explicit HttpClient(std::uint16_t port) : fd_(ConnectTo(port)) {}
  ~HttpClient() { Close(); }

  HttpClient(const HttpClient&) = delete;
  HttpClient& operator=(const HttpClient&) = delete;

  bool valid() const { return fd_ >= 0; }
  int fd() const { return fd_; }

  bool Send(std::string_view data) {
    return fd_ >= 0 && WriteAll(fd_, data);
  }

  void ShutdownWrite() {
    if (fd_ >= 0) {
      ::shutdown(fd_, SHUT_WR);
    }
  }

  void Close() {
    if (fd_ >= 0) {
      ::close(fd_);
      fd_ = -1;
    }
  }

  RawResponse ReadResponse() {
    RawResponse response;
    std::size_t header_end = std::string::npos;
    while (true) {
      header_end = buffer_.find("\r\n\r\n");
      if (header_end != std::string::npos) {
        break;
      }
      if (!Fill()) {
        return response;
      }
    }

    const std::string head = buffer_.substr(0, header_end);
    buffer_.erase(0, header_end + 4);

    const std::size_t first_line_end = head.find("\r\n");
    const std::string status_line =
        first_line_end == std::string::npos ? head
                                            : head.substr(0, first_line_end);
    response.status_line = status_line;
    const std::size_t space1 = status_line.find(' ');
    if (space1 != std::string::npos) {
      const std::size_t space2 = status_line.find(' ', space1 + 1);
      const std::string code =
          status_line.substr(space1 + 1,
                             space2 == std::string::npos
                                 ? std::string::npos
                                 : space2 - space1 - 1);
      try {
        response.status = std::stoi(code);
      } catch (...) {
        response.status = -1;
      }
      if (space2 != std::string::npos) {
        response.status_message = status_line.substr(space2 + 1);
      }
    }

    std::size_t pos = first_line_end == std::string::npos
                          ? head.size()
                          : first_line_end + 2;
    while (pos < head.size()) {
      const std::size_t line_end = head.find("\r\n", pos);
      const std::string line =
          head.substr(pos, line_end == std::string::npos
                               ? std::string::npos
                               : line_end - pos);
      const std::size_t colon = line.find(':');
      if (colon != std::string::npos) {
        response.headers[LowerAscii(Trim(line.substr(0, colon)))] =
            Trim(line.substr(colon + 1));
      }
      if (line_end == std::string::npos) {
        break;
      }
      pos = line_end + 2;
    }

    std::size_t content_length = 0;
    const auto length_it = response.headers.find("content-length");
    if (length_it != response.headers.end()) {
      try {
        content_length = static_cast<std::size_t>(
            std::stoull(length_it->second));
      } catch (...) {
        content_length = 0;
      }
    }
    while (buffer_.size() < content_length) {
      if (!Fill()) {
        break;
      }
    }
    if (buffer_.size() < content_length) {
      // 半包早断：保留已有部分并清空缓冲区，避免污染后续响应解析。
      response.body = buffer_;
      buffer_.clear();
      return response;
    }
    response.body = buffer_.substr(0, content_length);
    buffer_.erase(0, content_length);
    return response;
  }

 private:
  bool Fill() {
    char data[4096];
    while (true) {
      const ssize_t count = ::recv(fd_, data, sizeof(data), 0);
      if (count < 0 && errno == EINTR) {
        continue;
      }
      if (count <= 0) {
        return false;
      }
      buffer_.append(data, static_cast<std::size_t>(count));
      return true;
    }
  }

  int fd_ = -1;
  std::string buffer_;
};

// 轻量 RFC 8259 JSON 校验器：校验结构、字符串转义、数字与 UTF-8。
class JsonValidator {
 public:
  bool Validate(std::string_view text) {
    text_ = text;
    pos_ = 0;
    if (!ParseValue(0)) {
      return false;
    }
    SkipWhitespace();
    return pos_ == text_.size();
  }

 private:
  void SkipWhitespace() {
    while (pos_ < text_.size()) {
      const char c = text_[pos_];
      if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
        break;
      }
      ++pos_;
    }
  }

  bool ParseValue(int depth) {
    if (depth > 64) {
      return false;
    }
    SkipWhitespace();
    if (pos_ >= text_.size()) {
      return false;
    }
    const char c = text_[pos_];
    if (c == '{') {
      return ParseObject(depth);
    }
    if (c == '[') {
      return ParseArray(depth);
    }
    if (c == '"') {
      return ParseString();
    }
    if (c == 't') {
      return ConsumeLiteral("true");
    }
    if (c == 'f') {
      return ConsumeLiteral("false");
    }
    if (c == 'n') {
      return ConsumeLiteral("null");
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
      return ParseNumber();
    }
    return false;
  }

  bool ParseObject(int depth) {
    ++pos_;
    SkipWhitespace();
    if (pos_ < text_.size() && text_[pos_] == '}') {
      ++pos_;
      return true;
    }
    while (true) {
      SkipWhitespace();
      if (pos_ >= text_.size() || text_[pos_] != '"') {
        return false;
      }
      if (!ParseString()) {
        return false;
      }
      SkipWhitespace();
      if (pos_ >= text_.size() || text_[pos_] != ':') {
        return false;
      }
      ++pos_;
      if (!ParseValue(depth + 1)) {
        return false;
      }
      SkipWhitespace();
      if (pos_ >= text_.size()) {
        return false;
      }
      if (text_[pos_] == ',') {
        ++pos_;
        continue;
      }
      if (text_[pos_] == '}') {
        ++pos_;
        return true;
      }
      return false;
    }
  }

  bool ParseArray(int depth) {
    ++pos_;
    SkipWhitespace();
    if (pos_ < text_.size() && text_[pos_] == ']') {
      ++pos_;
      return true;
    }
    while (true) {
      if (!ParseValue(depth + 1)) {
        return false;
      }
      SkipWhitespace();
      if (pos_ >= text_.size()) {
        return false;
      }
      if (text_[pos_] == ',') {
        ++pos_;
        continue;
      }
      if (text_[pos_] == ']') {
        ++pos_;
        return true;
      }
      return false;
    }
  }

  bool ParseString() {
    if (pos_ >= text_.size() || text_[pos_] != '"') {
      return false;
    }
    ++pos_;
    while (pos_ < text_.size()) {
      const unsigned char c =
          static_cast<unsigned char>(text_[pos_]);
      if (c == '"') {
        ++pos_;
        return true;
      }
      if (c < 0x20U) {
        return false;
      }
      if (c == '\\') {
        ++pos_;
        if (pos_ >= text_.size()) {
          return false;
        }
        const char escape = text_[pos_++];
        switch (escape) {
          case '"':
          case '\\':
          case '/':
          case 'b':
          case 'f':
          case 'n':
          case 'r':
          case 't':
            break;
          case 'u': {
            std::uint16_t cp = 0;
            if (!ReadHex4(&cp)) {
              return false;
            }
            if (cp >= 0xDC00U && cp <= 0xDFFFU) {
              // 孤立低代理不合法。
              return false;
            }
            if (cp >= 0xD800U && cp <= 0xDBFFU) {
              // 高代理必须紧跟合法低代理 \uYYYY。
              if (pos_ + 2 > text_.size() || text_[pos_] != '\\' ||
                  text_[pos_ + 1] != 'u') {
                return false;
              }
              pos_ += 2;
              std::uint16_t low = 0;
              if (!ReadHex4(&low) || low < 0xDC00U || low > 0xDFFFU) {
                return false;
              }
            }
            break;
          }
          default:
            return false;
        }
        continue;
      }
      if (c >= 0x80U) {
        const std::size_t length = Utf8SequenceLength(c);
        if (length == 0 || pos_ + length > text_.size()) {
          return false;
        }
        const unsigned char second =
            static_cast<unsigned char>(text_[pos_ + 1]);
        for (std::size_t i = 1; i < length; ++i) {
          const unsigned char continuation =
              static_cast<unsigned char>(text_[pos_ + i]);
          if ((continuation & 0xC0U) != 0x80U) {
            return false;
          }
        }
        if (length == 3 &&
            ((c == 0xE0U && second < 0xA0U) ||
             (c == 0xEDU && second > 0x9FU))) {
          return false;
        }
        if (length == 4 &&
            ((c == 0xF0U && second < 0x90U) ||
             (c == 0xF4U && second > 0x8FU))) {
          return false;
        }
        pos_ += length;
        continue;
      }
      ++pos_;
    }
    return false;
  }

  bool ParseNumber() {
    if (text_[pos_] == '-') {
      ++pos_;
    }
    if (pos_ >= text_.size()) {
      return false;
    }
    if (text_[pos_] == '0') {
      ++pos_;
    } else if (text_[pos_] >= '1' && text_[pos_] <= '9') {
      ++pos_;
      while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') {
        ++pos_;
      }
    } else {
      return false;
    }
    if (pos_ < text_.size() && text_[pos_] == '.') {
      ++pos_;
      if (pos_ >= text_.size() || text_[pos_] < '0' || text_[pos_] > '9') {
        return false;
      }
      while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') {
        ++pos_;
      }
    }
    if (pos_ < text_.size() &&
        (text_[pos_] == 'e' || text_[pos_] == 'E')) {
      ++pos_;
      if (pos_ < text_.size() &&
          (text_[pos_] == '+' || text_[pos_] == '-')) {
        ++pos_;
      }
      if (pos_ >= text_.size() || text_[pos_] < '0' || text_[pos_] > '9') {
        return false;
      }
      while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') {
        ++pos_;
      }
    }
    return true;
  }

  bool ConsumeLiteral(std::string_view literal) {
    if (text_.substr(pos_, literal.size()) != literal) {
      return false;
    }
    pos_ += literal.size();
    return true;
  }

  static bool IsHex(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
  }

  bool ReadHex4(std::uint16_t* out) {
    if (pos_ + 4 > text_.size()) {
      return false;
    }
    std::uint16_t value = 0;
    for (std::size_t i = 0; i < 4; ++i) {
      const char c = text_[pos_ + i];
      if (!IsHex(c)) {
        return false;
      }
      const std::uint16_t digit =
          c <= '9' ? static_cast<std::uint16_t>(c - '0')
                   : static_cast<std::uint16_t>(
                         (c | 0x20) - 'a' + 10);
      value = static_cast<std::uint16_t>(value * 16 + digit);
    }
    pos_ += 4;
    *out = value;
    return true;
  }

  static std::size_t Utf8SequenceLength(unsigned char lead) {
    if (lead >= 0xC2U && lead <= 0xDFU) {
      return 2;
    }
    if (lead >= 0xE0U && lead <= 0xEFU) {
      return 3;
    }
    if (lead >= 0xF0U && lead <= 0xF4U) {
      return 4;
    }
    return 0;
  }

  std::string_view text_;
  std::size_t pos_ = 0;
};

template <typename Predicate>
bool WaitUntil(Predicate predicate, int timeout_ms = 5000) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (!predicate()) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return true;
}

std::size_t CountThreads() {
  std::ifstream in("/proc/self/status");
  std::string line;
  while (std::getline(in, line)) {
    if (line.rfind("Threads:", 0) == 0) {
      try {
        return static_cast<std::size_t>(std::stoul(line.substr(8)));
      } catch (...) {
        return 0;
      }
    }
  }
  return 0;
}

std::size_t CountOpenFds() {
  DIR* dir = ::opendir("/proc/self/fd");
  if (dir == nullptr) {
    return 0;
  }
  std::size_t count = 0;
  while (dirent* entry = ::readdir(dir)) {
    if (std::string_view(entry->d_name) == "." ||
        std::string_view(entry->d_name) == "..") {
      continue;
    }
    ++count;
  }
  ::closedir(dir);
  return count;
}

bool HasJsonContentType(const RawResponse& response) {
  const auto it = response.headers.find("content-type");
  return it != response.headers.end() &&
         it->second.find("application/json") != std::string::npos;
}

RawResponse SendHttpRequest(std::uint16_t port, std::string_view method,
                            std::string_view target) {
  HttpClient client(port);
  if (!client.valid()) {
    return {};
  }
  std::string request;
  request.reserve(method.size() + target.size() + 64);
  request += method;
  request += ' ';
  request += target;
  request += " HTTP/1.1\r\nHost: localhost\r\n";
  if (method == "POST" || method == "PUT") {
    request += "Content-Length: 0\r\n";
  }
  request += "\r\n";
  if (!client.Send(request)) {
    return {};
  }
  return client.ReadResponse();
}

RawResponse SendRawRequest(std::uint16_t port, std::string_view raw) {
  HttpClient client(port);
  if (!client.valid()) {
    return {};
  }
  if (!client.Send(raw)) {
    return {};
  }
  return client.ReadResponse();
}

// 发送超大请求；即使写端提前出错也尝试读回服务端响应。
RawResponse SendRawRequestBestEffort(std::uint16_t port,
                                    std::string_view raw) {
  HttpClient client(port);
  if (!client.valid()) {
    return {};
  }
  (void)client.Send(raw);
  return client.ReadResponse();
}

bool ValidateEndpointResponse(std::string_view target,
                              const RawResponse& response) {
  if (response.status != 200 || response.status_message != "OK" ||
      !HasJsonContentType(response)) {
    return false;
  }
  JsonValidator validator;
  if (!validator.Validate(response.body)) {
    return false;
  }
  if (target.find("/api/v1/cluster") == 0) {
    return response.body.find("\"stores\":") != std::string::npos;
  }
  if (target.find("/api/v1/regions") == 0) {
    return response.body.find("\"regions\":") != std::string::npos;
  }
  if (target.find("/api/v1/locks") == 0) {
    return response.body.find("\"resolve_attempts\":") != std::string::npos;
  }
  if (target.find("/api/v1/tso") == 0) {
    return response.body.find("\"last_tso\":") != std::string::npos;
  }
  return false;
}

// 正常健康检查：GET /api/v1/cluster 必须返回 200 合法 JSON。
void ExpectHealthy(std::uint16_t port) {
  const RawResponse response =
      SendHttpRequest(port, "GET", "/api/v1/cluster");
  EXPECT_EQ(response.status, 200);
  EXPECT_EQ(response.status_message, "OK");
  EXPECT_TRUE(HasJsonContentType(response));
  JsonValidator validator;
  EXPECT_TRUE(validator.Validate(response.body)) << response.body;
}

std::string Endpoint(std::uint16_t port) {
  return "127.0.0.1:" + std::to_string(port);
}

// 生成含引号、反斜杠、换行、控制字符与非法 UTF-8 字节的 Region 边界。
std::pair<std::string, std::string> SpecialKeyVariant(std::size_t index) {
  std::string start = "a";
  std::string end = "z";
  if (index % 3 == 1) {
    start.push_back('\0');
    start += "\x1f\"\\\n";
    end.push_back('\0');
    end += "\x1e\"\\\n";
  } else if (index % 3 == 2) {
    start.push_back(static_cast<char>(0x80));
    start.push_back(static_cast<char>(0xFF));
    start += "\"\\\n\x01";
    end.push_back(static_cast<char>(0x80));
    end.push_back(static_cast<char>(0xFF));
    end += "\"\\\n\x02";
  } else {
    start += "\"b\\c\nd\x01";
    end += "\"b\\c\ne\x02";
  }
  return {start, end};
}

PdClientOptions MakePdOptions(std::string endpoint) {
  PdClientOptions options;
  options.endpoint = std::move(endpoint);
  options.rpc_timeout_ms = 1000;
  options.retry_interval_ms = 2;
  options.max_attempts = 100;
  options.max_redirects = 2;
  return options;
}

KvBackendClientOptions MakeKvOptions() {
  KvBackendClientOptions options;
  options.rpc_timeout_ms = 1000;
  options.max_attempts = 2;
  options.initial_backoff_ms = 1;
  options.max_backoff_ms = 2;
  options.circuit_breaker.failure_threshold = 2;
  options.circuit_breaker.open_duration_ms = 5;
  options.circuit_breaker.half_open_max_calls = 1;
  return options;
}

struct MockState {
  std::string kv_address;
  std::uint64_t region_id = 1;
  std::string start_key;
  std::string end_key = "z";
  std::uint64_t epoch_conf_ver = 0;
  std::uint64_t epoch_version = 1;
  std::uint64_t leader_peer_id = 7;
  std::uint64_t leader_store_id = 9;
  std::string leader_address;
  std::uint64_t tso_physical_ms = 123;
  std::uint64_t tso_logical = 7;
  std::atomic<bool> fail_kv{false};
  std::atomic<std::uint64_t> tso_request_count{0};
  std::atomic<std::uint64_t> region_request_count{0};
  std::atomic<std::uint64_t> get_request_count{0};
};

raftkv::Status RegisterPdHandlers(raftkv::RpcServer* server,
                                  std::shared_ptr<MockState> state) {
  raftkv::Status status = server->RegisterMethod(
      raftpd::kPdGetRegionRpcMethod,
      [state](const raftkv::RpcFrame&, raftkv::RpcReplyCallback done) {
        state->region_request_count.fetch_add(1, std::memory_order_relaxed);
        raftpd::proto::GetRegionResponse response;
        auto* region = response.mutable_region();
        region->set_id(state->region_id);
        region->set_start_key(state->start_key);
        region->set_end_key(state->end_key);
        region->mutable_epoch()->set_conf_ver(state->epoch_conf_ver);
        region->mutable_epoch()->set_version(state->epoch_version);
        response.mutable_leader()->set_id(state->leader_peer_id);
        response.mutable_leader()->set_store_id(state->leader_store_id);
        response.mutable_leader_store()->set_id(state->leader_store_id);
        response.mutable_leader_store()->set_address(
            state->leader_address.empty() ? state->kv_address
                                          : state->leader_address);
        done(raftkv::Status::OK(), &response);
      });
  if (!status.ok()) {
    return status;
  }
  return server->RegisterMethod(
      raftpd::kPdGetTsoRpcMethod,
      [state](const raftkv::RpcFrame&, raftkv::RpcReplyCallback done) {
        state->tso_request_count.fetch_add(1, std::memory_order_relaxed);
        raftpd::proto::TsoResponse response;
        response.set_physical_ms(state->tso_physical_ms);
        response.set_logical(state->tso_logical);
        response.set_count(1);
        done(raftkv::Status::OK(), &response);
      });
}

raftkv::Status RegisterKvHandler(raftkv::RpcServer* server,
                                 std::shared_ptr<MockState> state) {
  return server->RegisterMethod(
      raftkv::kKvGetRpcMethod,
      [state](const raftkv::RpcFrame& frame,
              raftkv::RpcReplyCallback done) {
        raftkv::proto::KvGetRequest request;
        if (!request.ParseFromString(frame.payload)) {
          done(raftkv::Status::InvalidArgument("invalid get request"),
               nullptr);
          return;
        }
        state->get_request_count.fetch_add(1, std::memory_order_relaxed);
        raftkv::proto::KvGetResponse response;
        if (state->fail_kv.load(std::memory_order_relaxed)) {
          response.set_status(raftkv::proto::STATUS_CODE_TIMEOUT);
          response.set_message("injected timeout");
        } else {
          response.set_status(raftkv::proto::STATUS_CODE_OK);
          response.set_value("value");
        }
        done(raftkv::Status::OK(), &response);
      });
}

class NullLockBackend final : public LockResolverBackend {
 public:
  Task<StatusOr<KvResponse>> Get(std::string_view,
                                 std::string_view) override {
    co_return StatusOr<KvResponse>(KvResponse{});
  }
  Task<StatusOr<KvScanResult>> Scan(std::string_view, std::string_view,
                                    std::string_view, std::size_t) override {
    co_return StatusOr<KvScanResult>(KvScanResult{});
  }
  Task<raftkv::Status> AtomicBatch(std::string_view,
                                   std::vector<KvWriteEntry>,
                                   std::vector<KvCondition>) override {
    co_return raftkv::Status::OK();
  }
};

class TestEnvironment {
 public:
  TestEnvironment() : state_(std::make_shared<MockState>()) {
    pd_server_ =
        std::make_unique<raftkv::RpcServer>(&loop_, "admin-http-pd", 0);
    kv_server_ =
        std::make_unique<raftkv::RpcServer>(&loop_, "admin-http-kv", 0);
    if (!RegisterPdHandlers(pd_server_.get(), state_).ok() ||
        !RegisterKvHandler(kv_server_.get(), state_).ok()) {
      throw std::runtime_error("mock rpc register failed");
    }
    if (!pd_server_->Start().ok() || !kv_server_->Start().ok()) {
      throw std::runtime_error("mock rpc start failed");
    }
    state_->kv_address = Endpoint(kv_server_->Port());
    pd_client_ = std::make_unique<PdClient>(
        &loop_, MakePdOptions(Endpoint(pd_server_->Port())));
    cache_ = std::make_unique<RegionCache>(&loop_, pd_client_.get());
    kv_client_ = std::make_unique<KvBackendClient>(
        &loop_, cache_.get(), MakeKvOptions());
    tso_client_ = std::make_unique<TsoClient>(
        &loop_, MakePdOptions(Endpoint(pd_server_->Port())));
    resolver_ = std::make_unique<LockResolver>(&lock_backend_);
  }

  raftkv::EventLoop* loop() { return &loop_; }
  MockState& state() { return *state_; }
  const KvBackendClient* kv_client() const { return kv_client_.get(); }
  const RegionCache* region_cache() const { return cache_.get(); }
  const LockResolver* lock_resolver() const { return resolver_.get(); }
  const TsoClient* tso_client() const { return tso_client_.get(); }

  TsoClient* mutable_tso_client() { return tso_client_.get(); }
  RegionCache* mutable_region_cache() { return cache_.get(); }
  KvBackendClient* mutable_kv_client() { return kv_client_.get(); }
  LockResolver* mutable_lock_resolver() { return resolver_.get(); }

 private:
  raftkv::EventLoop loop_;
  std::shared_ptr<MockState> state_;
  std::unique_ptr<raftkv::RpcServer> pd_server_;
  std::unique_ptr<raftkv::RpcServer> kv_server_;
  std::unique_ptr<PdClient> pd_client_;
  std::unique_ptr<RegionCache> cache_;
  std::unique_ptr<KvBackendClient> kv_client_;
  std::unique_ptr<TsoClient> tso_client_;
  NullLockBackend lock_backend_;
  std::unique_ptr<LockResolver> resolver_;
};

template <typename T>
Task<T> RunAndQuit(raftkv::EventLoop* loop, Task<T> task) {
  try {
    T value = co_await std::move(task);
    loop->Quit();
    co_return value;
  } catch (...) {
    loop->Quit();
    throw;
  }
}

template <typename T>
T RunTaskOnLoop(raftkv::EventLoop* loop, Task<T> task,
                std::uint64_t timeout_ms = 3000) {
  auto driver = DriveTask(RunAndQuit(loop, std::move(task)));
  bool timed_out = false;
  const auto timer_id = loop->RunAfter(timeout_ms, [&] {
    timed_out = true;
    loop->Quit();
  });
  loop->QueueInLoop([&driver] { driver.Resume(); });
  loop->Loop();
  loop->CancelTimer(timer_id);
  if (timed_out) {
    throw std::runtime_error("coroutine timed out on event loop");
  }
  return std::move(driver).Result();
}

MvccLockRecord MakeFutureLock() {
  MvccLockRecord lock;
  lock.primary_key = "primary";
  lock.start_ts = 300;
  lock.ttl_ms = 3000;
  lock.expire_at_ms = 100000;
  return lock;
}

// 初始化所有数据源：带特殊字符的 Region、TSO 缓存、熔断成功计数与锁计数。
Task<bool> PrepareSources(TestEnvironment* env) {
  MockState& state = env->state();
  const auto keys = SpecialKeyVariant(0);
  state.region_id = 1;
  state.start_key = keys.first;
  state.end_key = keys.second;
  state.epoch_conf_ver = 1;
  state.epoch_version = 2;
  bool ok = true;
  ok = ok && (co_await env->mutable_region_cache()->LocateKey("key")).ok();
  ok = ok && (co_await env->mutable_tso_client()->GetTimestamp()).ok();
  ok = ok &&
       (co_await env->mutable_kv_client()->ExecuteOnKey(
            "key", KvOperation::kGet, "", true))
           .ok();
  const MvccLockRecord lock = MakeFutureLock();
  ok = ok &&
       (co_await env->mutable_lock_resolver()->Resolve("secondary", lock,
                                                       "lock", 200))
           .ok();
  co_return ok;
}

AdminEndpointsSources MakeSources(const TestEnvironment& env) {
  AdminEndpointsSources sources;
  sources.kv_client = env.kv_client();
  sources.region_cache = env.region_cache();
  sources.lock_resolver = env.lock_resolver();
  sources.tso_client = env.tso_client();
  return sources;
}

AdminHttpServerOptions DefaultOptions() {
  AdminHttpServerOptions options;
  options.listen_ip = "127.0.0.1";
  options.port = 0;
  return options;
}

struct BackgroundSummary {
  bool exception = false;
  bool all_ok = true;
  std::size_t iterations = 0;
  std::uint64_t kv_successes = 0;
  std::uint64_t kv_failures = 0;
};

// 在 EventLoop 线程持续更新快照数据源并周期性触发熔断打开/恢复。
Task<void> RunSnapshotUpdates(TestEnvironment* env,
                              std::atomic<bool>* start_clients,
                              std::atomic<bool>* stop_clients,
                              BackgroundSummary* summary) {
  try {
    if (!co_await PrepareSources(env)) {
      summary->all_ok = false;
    }
    start_clients->store(true, std::memory_order_release);
    for (std::size_t round = 0; round < 120; ++round) {
      MockState& state = env->state();
      const auto keys = SpecialKeyVariant(round);
      state.region_id = 1;
      state.start_key = keys.first;
      state.end_key = keys.second;
      state.epoch_conf_ver = 1;
      state.epoch_version = 2 + round;
      if (!(co_await env->mutable_region_cache()->InvalidateAndRefresh(1, "key"))
               .ok()) {
        summary->all_ok = false;
      }
      if (!(co_await env->mutable_tso_client()->GetTimestamp()).ok()) {
        summary->all_ok = false;
      }
      const MvccLockRecord lock = MakeFutureLock();
      if (!(co_await env->mutable_lock_resolver()->Resolve(
                "secondary", lock, "lock", 200))
               .ok()) {
        summary->all_ok = false;
      }
      const bool inject_failure = (round % 16 == 0);
      if (inject_failure) {
        state.fail_kv.store(true, std::memory_order_relaxed);
      }
      StatusOr<KvResponse> kv = co_await env->mutable_kv_client()->ExecuteOnKey(
          "key", KvOperation::kGet, "", true);
      if (inject_failure) {
        state.fail_kv.store(false, std::memory_order_relaxed);
      }
      if (kv.ok()) {
        ++summary->kv_successes;
      } else {
        ++summary->kv_failures;
      }
      ++summary->iterations;
      co_await AsyncSleep(env->loop(), 1);
    }
  } catch (...) {
    summary->exception = true;
  }
  start_clients->store(true, std::memory_order_release);
  stop_clients->store(true, std::memory_order_release);
  env->loop()->Quit();
}

TEST(AdminHttpTest, ConcurrentSnapshotsDuringBackgroundUpdatesStayValidJson) {
  TestEnvironment env;
  AdminHttpServerOptions options = DefaultOptions();
  options.io_threads = 2;
  AdminHttpServer server(options);
  ASSERT_TRUE(RegisterAdminEndpoints(&server, MakeSources(env)));
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  constexpr int kClientThreads = 6;
  const char* const targets[] = {
      "/api/v1/cluster",
      "/api/v1/regions?offset=0&limit=10",
      "/api/v1/locks",
      "/api/v1/tso?refresh=1",
  };

  std::atomic<bool> start_clients{false};
  std::atomic<bool> stop_clients{false};
  std::atomic<int> failures{0};
  std::atomic<std::uint64_t> total_requests{0};
  std::vector<std::jthread> clients;
  clients.reserve(kClientThreads);
  for (int i = 0; i < kClientThreads; ++i) {
    clients.emplace_back([&, i, port = server.Port()] {
      while (!start_clients.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      HttpClient client(port);
      if (!client.valid()) {
        failures.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      std::size_t request_index = 0;
      while (!stop_clients.load(std::memory_order_acquire)) {
        const std::string_view target =
            targets[(static_cast<std::size_t>(i) + request_index) % 4];
        std::string request = "GET ";
        request.append(target);
        request += " HTTP/1.1\r\nHost: localhost\r\n\r\n";
        if (!client.Send(request)) {
          failures.fetch_add(1, std::memory_order_relaxed);
          break;
        }
        const RawResponse response = client.ReadResponse();
        if (!ValidateEndpointResponse(target, response)) {
          failures.fetch_add(1, std::memory_order_relaxed);
          break;
        }
        total_requests.fetch_add(1, std::memory_order_relaxed);
        ++request_index;
      }
    });
  }

  BackgroundSummary summary;
  auto driver = DriveTask(RunSnapshotUpdates(
      &env, &start_clients, &stop_clients, &summary));
  bool timed_out = false;
  const auto timer_id = env.loop()->RunAfter(30000, [&] {
    timed_out = true;
    env.loop()->Quit();
  });
  env.loop()->QueueInLoop([&driver] { driver.Resume(); });
  env.loop()->Loop();
  env.loop()->CancelTimer(timer_id);
  stop_clients.store(true, std::memory_order_release);
  for (auto& client : clients) {
    client.join();
  }
  server.Stop();

  EXPECT_FALSE(timed_out);
  EXPECT_FALSE(summary.exception);
  EXPECT_TRUE(summary.all_ok);
  EXPECT_EQ(failures.load(), 0);
  EXPECT_GE(summary.iterations, 100U);
  EXPECT_GT(summary.kv_failures, 0U);
  EXPECT_GT(summary.kv_successes, 0U);
  EXPECT_GT(total_requests.load(), 0U);

  EXPECT_GT(env.tso_client()->GetCachedTsoSnapshot().fetch_successes, 10U);
  EXPECT_GT(env.lock_resolver()->GetStatsSnapshot().resolve_attempts, 10U);
  const std::vector<StoreSnapshot> stores =
      env.kv_client()->GetStoreSnapshots();
  ASSERT_EQ(stores.size(), 1U);
  EXPECT_GT(stores[0].circuit_breaker.total_successes, 0U);
  EXPECT_GT(stores[0].circuit_breaker.total_failures, 0U);
  EXPECT_GT(stores[0].circuit_breaker.open_transitions, 0U);
  const RegionSnapshotPage regions =
      env.region_cache()->GetRegionSnapshots(0, 10);
  EXPECT_EQ(regions.total_regions, 1U);
}

TEST(AdminHttpTest, MalformedHttpRequestsAndOversizedQueriesAreRejected) {
  TestEnvironment env;
  ASSERT_TRUE(RunTaskOnLoop(env.loop(), PrepareSources(&env)));
  AdminHttpServer server(DefaultOptions());
  ASSERT_TRUE(RegisterAdminEndpoints(&server, MakeSources(env)));
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;
  const std::uint16_t port = server.Port();

  // 畸形请求行、缺失版本、非法 CRLF 与非法头。
  const std::vector<std::string> malformed_requests = {
      "BADREQUEST\r\n\r\n",
      "GET\r\n\r\n",
      " / HTTP/1.1\r\nHost: localhost\r\n\r\n",
      "GET /api/v1/cluster\r\nHost: localhost\r\n\r\n",
      "GET /api/v1/cluster HTTP/9.9\r\nHost: localhost\r\n\r\n",
      "GET /api/v1/cluster HTTP/1.1\r\nHost: localhost\r\n"
      "BadHeaderWithoutColon\r\n\r\n",
      "GET /api/v1/cluster HTTP/1.1\r\nHost: localhost\n\r\n\r\n",
      "POST /api/v1/cluster HTTP/1.1\r\nHost: localhost\r\n"
      "Content-Length: abc\r\n\r\n",
      "GET /api/v1/cluster HTTP/1.1\r\nHost: localhost\r\n"
      "Transfer-Encoding: chunked\r\n\r\n",
  };
  for (const std::string& raw : malformed_requests) {
    const RawResponse response = SendRawRequest(port, raw);
    EXPECT_EQ(response.status, 400) << raw;
    EXPECT_EQ(response.status_message, "Bad Request") << raw;
    EXPECT_TRUE(response.body.empty()) << raw;
    ExpectHealthy(port);
  }

  // 截断半包后直接断连，服务端必须保持可用。
  for (const char* partial : {
           "GET /api/v1/cluster HTTP/1.1\r\nHost: local",
           "GET /api/v1/regions?offset=0 HTTP/1.1\r\n",
           "POST /api/v1/cluster HTTP/1.1\r\nHost: localhost\r\n"
           "Content-Length: 10\r\n\r\nabc",
           "GET /api/v1/cluster HTTP/1.1\r\nHost: localhost\r\nX-Test: ",
       }) {
    HttpClient client(port);
    ASSERT_TRUE(client.valid());
    (void)client.Send(partial);
    client.ShutdownWrite();
    ExpectHealthy(port);
  }

  // 畸形 URL 与特殊字节。
  struct UrlCase {
    std::string target;
    int expected_status;
    bool expect_json;
  };
  std::vector<UrlCase> url_cases;
  // offset=%ZZ、limit=%2、limit=%00 返回 400：ParseRegionQuery 只接受十进制数字，
  // 不做 percent-decoding。
  url_cases.push_back({"/api/v1/regions?offset=%ZZ", 400, true});
  url_cases.push_back({"/api/v1/regions?limit=%2", 400, true});
  url_cases.push_back({"/api/v1/regions?limit=%00", 400, true});
  std::string raw_nul = "/api/v1/regions?offset=0";
  raw_nul.push_back('\0');
  url_cases.push_back({raw_nul, 400, false});
  url_cases.push_back({"/api/v1/../api/v1/cluster", 404, true});
  url_cases.push_back({"/api/v1/regions/../../etc/passwd", 404, true});
  url_cases.push_back({"/api/v1/regions??offset=1&limit=1", 200, true});
  url_cases.push_back({"/api/v1/regions?offset=1?limit=1", 400, true});
  url_cases.push_back({"/api/v1/regions?offset", 400, true});
  url_cases.push_back({"/api/v1/regions?limit", 400, true});
  url_cases.push_back({"/api/v1/regions?=1&=2&limit=1", 200, true});
  url_cases.push_back({"/api/v1/regions?\xc3\xa9=1&offset=0", 200, true});
  url_cases.push_back({"/api/v1/regions?offset=1\xff", 400, true});
  url_cases.push_back({"/api/v1/regions\xff", 404, true});
  for (const UrlCase& test_case : url_cases) {
    std::string raw = "GET ";
    raw += test_case.target;
    raw += " HTTP/1.1\r\nHost: localhost\r\n\r\n";
    const RawResponse response = SendRawRequest(port, raw);
    EXPECT_EQ(response.status, test_case.expected_status)
        << test_case.target;
    if (test_case.expected_status == 400) {
      EXPECT_EQ(response.status_message, "Bad Request") << test_case.target;
    } else if (test_case.expected_status == 404) {
      EXPECT_EQ(response.status_message, "Not Found") << test_case.target;
    }
    if (!response.body.empty()) {
      JsonValidator validator;
      EXPECT_TRUE(validator.Validate(response.body))
          << test_case.target << " body=" << response.body;
    }
    if (!test_case.expect_json) {
      EXPECT_TRUE(response.body.empty()) << test_case.target;
    }
    ExpectHealthy(port);
  }

  // 超过 4096 字节但未超请求行上限，由端点返回 JSON 错误。
  std::string query_4200 = "offset=0&pad=";
  query_4200 += std::string(4200 - query_4200.size(), 'a');
  RawResponse response =
      SendHttpRequest(port, "GET", "/api/v1/regions?" + query_4200);
  EXPECT_EQ(response.status, 400);
  EXPECT_EQ(response.status_message, "Bad Request");
  EXPECT_EQ(response.body, "{\"error\":\"query too long\"}");
  JsonValidator validator;
  EXPECT_TRUE(validator.Validate(response.body));
  ExpectHealthy(port);

  // 16 KiB / 64 KiB query 超过 HttpParser 请求行上限，返回 400。
  for (const std::size_t query_size :
       {std::size_t{16} * 1024, std::size_t{64} * 1024}) {
    const std::string target =
        "/api/v1/regions?pad=" + std::string(query_size, 'a');
    const std::string raw = "GET " + target +
                            " HTTP/1.1\r\nHost: localhost\r\n\r\n";
    const RawResponse huge = SendRawRequestBestEffort(port, raw);
    EXPECT_EQ(huge.status, 400) << query_size;
    EXPECT_EQ(huge.status_message, "Bad Request") << query_size;
    if (!huge.body.empty()) {
      EXPECT_TRUE(validator.Validate(huge.body));
    }
    ExpectHealthy(port);
  }

  // 超大 / 非法 offset 与 limit 数值。
  for (const char* target : {
           "/api/v1/regions?offset=999999999999999999999",
           "/api/v1/regions?offset=-1",
           "/api/v1/regions?offset=abc",
           "/api/v1/regions?limit=999999999999999999999",
           "/api/v1/regions?limit=-1",
           "/api/v1/regions?limit=abc",
       }) {
    response = SendHttpRequest(port, "GET", target);
    EXPECT_EQ(response.status, 400) << target;
    EXPECT_EQ(response.status_message, "Bad Request") << target;
    EXPECT_TRUE(HasJsonContentType(response)) << target;
    EXPECT_TRUE(validator.Validate(response.body)) << target;
    ExpectHealthy(port);
  }

  server.Stop();
}

TEST(AdminHttpTest, MethodRestrictionsDistinguish400And405And404) {
  TestEnvironment env;
  ASSERT_TRUE(RunTaskOnLoop(env.loop(), PrepareSources(&env)));
  AdminHttpServer server(DefaultOptions());
  ASSERT_TRUE(RegisterAdminEndpoints(&server, MakeSources(env)));
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;
  const std::uint16_t port = server.Port();

  const char* const paths[] = {
      "/api/v1/cluster",
      "/api/v1/regions",
      "/api/v1/locks",
      "/api/v1/tso",
  };
  for (const char* path : paths) {
    for (const char* method : {"PATCH", "TRACE", "OPTIONS", "FOO"}) {
      const std::string raw = std::string(method) + " " + path +
                              " HTTP/1.1\r\nHost: localhost\r\n"
                              "Content-Length: 0\r\n\r\n";
      const RawResponse response = SendRawRequest(port, raw);
      EXPECT_EQ(response.status, 400) << method << " " << path;
      EXPECT_EQ(response.status_message, "Bad Request")
          << method << " " << path;
      EXPECT_TRUE(response.body.empty()) << method << " " << path;
    }
    for (const char* method : {"POST", "PUT", "DELETE"}) {
      const RawResponse response =
          SendHttpRequest(port, method, path);
      EXPECT_EQ(response.status, 405) << method << " " << path;
      EXPECT_EQ(response.status_message, "Method Not Allowed")
          << method << " " << path;
      EXPECT_TRUE(HasJsonContentType(response)) << method << " " << path;
      const auto allow = response.headers.find("allow");
      ASSERT_NE(allow, response.headers.end()) << method << " " << path;
      EXPECT_EQ(allow->second, "GET") << method << " " << path;
      EXPECT_EQ(response.body, "{\"error\":\"method not allowed\"}")
          << method << " " << path;
      JsonValidator validator;
      EXPECT_TRUE(validator.Validate(response.body)) << method << " " << path;
    }
    const RawResponse ok = SendHttpRequest(port, "GET", path);
    EXPECT_TRUE(ValidateEndpointResponse(path, ok)) << path;
  }

  const RawResponse unknown =
      SendHttpRequest(port, "GET", "/api/v1/unknown");
  EXPECT_EQ(unknown.status, 404);
  EXPECT_EQ(unknown.status_message, "Not Found");
  EXPECT_TRUE(HasJsonContentType(unknown));
  EXPECT_EQ(unknown.body, "{\"error\":\"not found\"}");
  JsonValidator validator;
  EXPECT_TRUE(validator.Validate(unknown.body));
  ExpectHealthy(port);
  server.Stop();
}

// 测试用内存 KV 会话，支持 PING / SET / GET。
class RespTestSession final : public SessionHandler {
 public:
  Task<RespValue> Execute(const RespValue& command) override {
    RespValue response;
    if (command.elements.empty() ||
        (command.elements[0].type != RespType::kBulkString &&
         command.elements[0].type != RespType::kSimpleString)) {
      response.type = RespType::kError;
      response.text = "ERR invalid command";
      co_return response;
    }
    const std::string& name = command.elements[0].text;
    if (name == "PING") {
      response.type = RespType::kSimpleString;
      response.text = "PONG";
    } else if (name == "SET") {
      if (command.elements.size() != 3) {
        response.type = RespType::kError;
        response.text = "ERR wrong number of arguments";
        co_return response;
      }
      values_[command.elements[1].text] = command.elements[2].text;
      response.type = RespType::kSimpleString;
      response.text = "OK";
    } else if (name == "GET") {
      if (command.elements.size() != 2) {
        response.type = RespType::kError;
        response.text = "ERR wrong number of arguments";
        co_return response;
      }
      const auto it = values_.find(command.elements[1].text);
      if (it == values_.end()) {
        response.type = RespType::kNull;
      } else {
        response.type = RespType::kBulkString;
        response.text = it->second;
      }
    } else {
      response.type = RespType::kError;
      response.text = "ERR unknown command";
    }
    co_return response;
  }

 private:
  std::map<std::string, std::string> values_;
};

std::string MakeRespCommand(std::initializer_list<std::string_view> args) {
  std::string command = "*" + std::to_string(args.size()) + "\r\n";
  for (std::string_view arg : args) {
    command += "$" + std::to_string(arg.size()) + "\r\n";
    command.append(arg.data(), arg.size());
    command += "\r\n";
  }
  return command;
}

// 在独立线程运行默认 ProxyServer（legacy_net），供 RESP 流量测试使用。
class RunningProxy {
 public:
  RunningProxy() = default;
  ~RunningProxy() { Stop(); }

  RunningProxy(const RunningProxy&) = delete;
  RunningProxy& operator=(const RunningProxy&) = delete;

  bool Start() {
    loop_thread_ = std::thread([this] { RunLoop(); });
    std::unique_lock<std::mutex> lock(mutex_);
    cv_.wait(lock, [this] { return start_finished_; });
    return start_ok_;
  }

  void Stop() {
    if (stopped_) {
      return;
    }
    stopped_ = true;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (server_) {
        server_->RequestStop();
      }
    }
    if (loop_thread_.joinable()) {
      loop_thread_.join();
    }
  }

  std::uint16_t Port() const {
    return port_.load(std::memory_order_acquire);
  }

 private:
  // 在线程内的 EventLoop 生命周期中创建、启动并销毁 ProxyServer。
  void RunLoop() {
    bool start_ok = false;
    {
      raftkv::EventLoop loop;
      try {
        ProxyServerOptions options;
        options.listen_ip = "127.0.0.1";
        options.port = 0;
        auto server = std::make_unique<ProxyServer>(
            &loop, std::move(options),
            [] {
              return std::unique_ptr<SessionHandler>(
                  std::make_unique<RespTestSession>());
            },
            nullptr);
        const raftkv::Status status = server->Start();
        start_ok = status.ok();
        if (start_ok) {
          {
            std::lock_guard<std::mutex> lock(mutex_);
            port_.store(server->Port(), std::memory_order_release);
            server_ = std::move(server);
            start_ok_ = true;
            start_finished_ = true;
          }
          cv_.notify_all();
          loop.Loop();
        }
      } catch (...) {
        start_ok = false;
      }
      // 确保 server_ 在 loop 析构前释放，并唤醒可能等待的 Start()。
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (server_) {
          server_->RequestStop();
          server_.reset();
        }
        port_.store(0, std::memory_order_release);
        start_ok_ = start_ok;
        start_finished_ = true;
      }
      cv_.notify_all();
    }
  }

  std::unique_ptr<ProxyServer> server_;
  std::thread loop_thread_;
  std::atomic<std::uint16_t> port_{0};
  bool stopped_ = false;
  std::mutex mutex_;
  std::condition_variable cv_;
  bool start_finished_ = false;
  bool start_ok_ = false;
};

TEST(AdminHttpTest, AdminFaultLoadDoesNotAffectRespTraffic) {
  TestEnvironment env;
  ASSERT_TRUE(RunTaskOnLoop(env.loop(), PrepareSources(&env)));
  AdminHttpServerOptions options = DefaultOptions();
  options.io_threads = 2;
  AdminHttpServer admin(options);
  ASSERT_TRUE(RegisterAdminEndpoints(&admin, MakeSources(env)));
  std::string error;
  ASSERT_TRUE(admin.Start(&error)) << error;
  const std::uint16_t admin_port = admin.Port();

  RunningProxy proxy;
  ASSERT_TRUE(proxy.Start());
  const std::uint16_t resp_port = proxy.Port();

  std::atomic<bool> start{false};
  std::atomic<bool> stop{false};
  std::atomic<int> failures{0};
  std::atomic<std::uint64_t> admin_requests{0};
  std::atomic<std::uint64_t> resp_cycles{0};

  constexpr int kAdminThreads = 4;
  constexpr int kAdminRounds = 40;
  const char* const targets[] = {
      "/api/v1/cluster",
      "/api/v1/regions?offset=0&limit=10",
      "/api/v1/locks",
      "/api/v1/tso",
  };
  std::vector<std::jthread> admin_threads;
  admin_threads.reserve(kAdminThreads);
  for (int t = 0; t < kAdminThreads; ++t) {
    admin_threads.emplace_back([&, t] {
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      HttpClient client(admin_port);
      if (!client.valid()) {
        failures.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      for (int round = 0; round < kAdminRounds; ++round) {
        const std::string path =
            targets[(static_cast<std::size_t>(t) +
                     static_cast<std::size_t>(round)) %
                    4];
        std::string request = "GET " + path +
                              " HTTP/1.1\r\nHost: localhost\r\n\r\n";
        if (!client.Send(request)) {
          failures.fetch_add(1, std::memory_order_relaxed);
          return;
        }
        const RawResponse ok = client.ReadResponse();
        if (!ValidateEndpointResponse(path, ok)) {
          failures.fetch_add(1, std::memory_order_relaxed);
          return;
        }
        admin_requests.fetch_add(1, std::memory_order_relaxed);

        if (!client.Send(
                "POST /api/v1/locks HTTP/1.1\r\nHost: localhost\r\n"
                "Content-Length: 0\r\n\r\n")) {
          failures.fetch_add(1, std::memory_order_relaxed);
          return;
        }
        const RawResponse post = client.ReadResponse();
        if (post.status != 405 || post.status_message != "Method Not Allowed") {
          failures.fetch_add(1, std::memory_order_relaxed);
          return;
        }
        admin_requests.fetch_add(1, std::memory_order_relaxed);

        const std::string patch_raw =
            "PATCH " + path +
            " HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n";
        const RawResponse patch = SendRawRequest(admin_port, patch_raw);
        if (patch.status != 400 ||
            patch.status_message != "Bad Request") {
          failures.fetch_add(1, std::memory_order_relaxed);
          return;
        }
        admin_requests.fetch_add(1, std::memory_order_relaxed);

        if (round % 4 == 0) {
          const std::string huge_target =
              "/api/v1/regions?pad=" + std::string(16 * 1024, 'a');
          const std::string huge_raw =
              "GET " + huge_target +
              " HTTP/1.1\r\nHost: localhost\r\n\r\n";
          const RawResponse huge =
              SendRawRequestBestEffort(admin_port, huge_raw);
          if (huge.status != 400) {
            failures.fetch_add(1, std::memory_order_relaxed);
            return;
          }
          admin_requests.fetch_add(1, std::memory_order_relaxed);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    });
  }

  constexpr int kRespThreads = 4;
  std::vector<std::jthread> resp_threads;
  resp_threads.reserve(kRespThreads);
  for (int t = 0; t < kRespThreads; ++t) {
    resp_threads.emplace_back([&, t] {
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      UniqueFd socket(ConnectTo(resp_port));
      if (!socket.valid()) {
        failures.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      std::uint64_t cycle = 0;
      while (!stop.load(std::memory_order_acquire)) {
        const std::string key =
            "k" + std::to_string(t) + "_" + std::to_string(cycle % 8);
        const std::string value =
            "v" + std::to_string(t) + "_" + std::to_string(cycle);
        const std::string request =
            MakeRespCommand({"PING"}) +
            MakeRespCommand({"SET", key, value}) +
            MakeRespCommand({"GET", key}) +
            MakeRespCommand({"PING"});
        const std::string expected = "+PONG\r\n+OK\r\n$" +
                                     std::to_string(value.size()) + "\r\n" +
                                     value + "\r\n+PONG\r\n";
        if (!WriteAll(socket.get(), request)) {
          failures.fetch_add(1, std::memory_order_relaxed);
          return;
        }
        std::string actual;
        if (!ReadExact(socket.get(), expected.size(), &actual) ||
            actual != expected) {
          failures.fetch_add(1, std::memory_order_relaxed);
          return;
        }
        ++cycle;
        resp_cycles.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }

  start.store(true, std::memory_order_release);
  for (auto& thread : admin_threads) {
    thread.join();
  }
  stop.store(true, std::memory_order_release);
  for (auto& thread : resp_threads) {
    thread.join();
  }
  admin.Stop();
  proxy.Stop();

  EXPECT_EQ(failures.load(), 0);
  EXPECT_GE(admin_requests.load(), std::uint64_t{kAdminThreads * kAdminRounds});
  EXPECT_GT(resp_cycles.load(), 0U);
}

TEST(AdminHttpTest, StopUnderLoadLeavesNoThreadsOrFileDescriptorLeaks) {
  const std::size_t baseline_threads = CountThreads();
  const std::size_t baseline_fds = CountOpenFds();
  ASSERT_GT(baseline_threads, 0U);
  ASSERT_GT(baseline_fds, 0U);

  for (int round = 0; round < 3; ++round) {
    AdminHttpServerOptions options = DefaultOptions();
    options.io_threads = 2;
    AdminHttpServer server(options);
    ASSERT_TRUE(server.RegisterGetRoute(
        "/api/v1/health", [](const AdminHttpRequest&) {
          AdminHttpResponse response;
          response.status_code = 200;
          response.status_message = "OK";
          response.body = "{\"ok\":true}";
          return response;
        }));
    std::string error;
    ASSERT_TRUE(server.Start(&error)) << error;
    const std::uint16_t port = server.Port();

    std::atomic<int> failures{0};
    std::vector<std::jthread> clients;
    for (int i = 0; i < 4; ++i) {
      clients.emplace_back([&, i] {
        HttpClient client(port);
        if (!client.valid()) {
          failures.fetch_add(1, std::memory_order_relaxed);
          return;
        }
        for (int j = 0; j < 8; ++j) {
          if ((i + j) % 3 == 0) {
            const RawResponse bad =
                SendRawRequest(port, "PATCH /api/v1/health HTTP/1.1\r\n"
                                     "Host: localhost\r\n\r\n");
            if (bad.status != 400) {
              failures.fetch_add(1, std::memory_order_relaxed);
              return;
            }
            continue;
          }
          if (!client.Send(
                  "GET /api/v1/health HTTP/1.1\r\nHost: localhost\r\n\r\n")) {
            failures.fetch_add(1, std::memory_order_relaxed);
            return;
          }
          const RawResponse response = client.ReadResponse();
          if (response.status != 200 ||
              response.body != "{\"ok\":true}") {
            failures.fetch_add(1, std::memory_order_relaxed);
            return;
          }
        }
      });
    }
    for (auto& client : clients) {
      client.join();
    }
    EXPECT_EQ(failures.load(), 0);

    // 保留一个活跃 Keep-Alive 连接时停机，验证服务端正确回收连接。
    HttpClient lingering(port);
    ASSERT_TRUE(lingering.valid());
    ASSERT_TRUE(lingering.Send(
        "GET /api/v1/health HTTP/1.1\r\nHost: localhost\r\n"
        "Connection: keep-alive\r\n\r\n"));
    EXPECT_EQ(lingering.ReadResponse().status, 200);
    server.Stop();
    EXPECT_FALSE(server.IsRunning());
    EXPECT_EQ(server.Port(), 0);
    UniqueFd probe(ConnectTo(port));
    EXPECT_FALSE(probe.valid());
    lingering.Close();

    EXPECT_TRUE(WaitUntil([&] {
      return CountThreads() <= baseline_threads &&
             CountOpenFds() <= baseline_fds;
    }));
  }
}

}  // namespace
}  // namespace raftproxy

#endif  // RAFTPROXY_ENABLE_ADMIN_HTTP
