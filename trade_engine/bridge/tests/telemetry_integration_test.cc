#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>
#include <duckdb.hpp>

namespace {

using namespace std::chrono_literals;

constexpr std::string_view kExplicitEnable =
    "TRADEENGINE_F41_TELEMETRY_INTEGRATION";
constexpr std::string_view kRaftKvServer =
    "TRADEENGINE_F41_RAFTKV_SERVER";
constexpr std::string_view kRaftPdServer =
    "TRADEENGINE_F41_RAFTPD_SERVER";
constexpr std::string_view kRaftProxy =
    "TRADEENGINE_F41_RAFTPROXY";
constexpr std::string_view kTradeCoreServer =
    "TRADEENGINE_F41_TRADECORE_SERVER";
constexpr std::string_view kTradeCoreCli =
    "TRADEENGINE_F41_TRADECORE_CLI";
constexpr std::string_view kPdKvAgent =
    "TRADEENGINE_F41_PD_KV_AGENT";

std::string EnvironmentValue(std::string_view name) {
  const std::string key(name);
  const char* value = std::getenv(key.c_str());
  return value == nullptr ? std::string{} : std::string(value);
}

bool EnvironmentFlag(std::string_view name) {
  const std::string value = EnvironmentValue(name);
  return value == "1" || value == "ON" || value == "on" ||
         value == "true" || value == "TRUE";
}

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream input(path);
  if (!input) {
    return {};
  }
  std::ostringstream contents;
  contents << input.rdbuf();
  return contents.str();
}

std::string Tail(const std::string& text, std::size_t max_bytes = 4096) {
  if (text.size() <= max_bytes) {
    return text;
  }
  return text.substr(text.size() - max_bytes);
}

class TemporaryDirectory {
 public:
  TemporaryDirectory() {
    std::string pattern =
        (std::filesystem::temp_directory_path() /
         "tradeengine-f41-XXXXXX")
            .string();
    std::vector<char> buffer(pattern.begin(), pattern.end());
    buffer.push_back('\0');
    char* created = ::mkdtemp(buffer.data());
    if (created != nullptr) {
      path_ = created;
    }
  }

  ~TemporaryDirectory() {
    if (path_.empty()) {
      return;
    }
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }

  TemporaryDirectory(const TemporaryDirectory&) = delete;
  TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;

  [[nodiscard]] const std::filesystem::path& path() const noexcept {
    return path_;
  }

 private:
  std::filesystem::path path_;
};

class ChildProcess {
 public:
  ChildProcess() = default;
  ~ChildProcess() { Stop(); }

  ChildProcess(const ChildProcess&) = delete;
  ChildProcess& operator=(const ChildProcess&) = delete;

  bool Start(const std::filesystem::path& executable,
             const std::vector<std::string>& arguments,
             const std::filesystem::path& log_path,
             std::string* error) {
    Stop();
    log_path_ = log_path;
    const int log_fd = ::open(
        log_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (log_fd < 0) {
      if (error != nullptr) {
        *error = "open log failed: " + std::string(std::strerror(errno));
      }
      return false;
    }

    const pid_t child = ::fork();
    if (child < 0) {
      const int saved_errno = errno;
      ::close(log_fd);
      if (error != nullptr) {
        *error = "fork failed: " + std::string(std::strerror(saved_errno));
      }
      return false;
    }
    if (child == 0) {
      if (::dup2(log_fd, STDOUT_FILENO) < 0 ||
          ::dup2(log_fd, STDERR_FILENO) < 0) {
        ::_exit(126);
      }
      ::close(log_fd);
      std::vector<std::string> storage;
      storage.reserve(arguments.size() + 1);
      storage.push_back(executable.string());
      storage.insert(storage.end(), arguments.begin(), arguments.end());
      std::vector<char*> argv;
      argv.reserve(storage.size() + 1);
      for (std::string& argument : storage) {
        argv.push_back(argument.data());
      }
      argv.push_back(nullptr);
      ::execv(executable.c_str(), argv.data());
      ::_exit(127);
    }

    ::close(log_fd);
    pid_ = child;
    return true;
  }

  bool Wait(std::chrono::milliseconds timeout, int* exit_status) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
      if (!Refresh()) {
        if (exit_status != nullptr) {
          *exit_status = exit_status_;
        }
        return true;
      }
      std::this_thread::sleep_for(20ms);
    }
    return false;
  }

  bool Running() {
    return Refresh();
  }

  void Stop() {
    if (pid_ > 0) {
      (void)::kill(pid_, SIGTERM);
    }
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (pid_ > 0 && std::chrono::steady_clock::now() < deadline) {
      if (!Refresh()) {
        break;
      }
      std::this_thread::sleep_for(20ms);
    }
    if (pid_ > 0) {
      (void)::kill(pid_, SIGKILL);
    }
    if (pid_ > 0) {
      int status = 0;
      while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {
      }
      exit_status_ = status;
      pid_ = 0;
    }
  }

  [[nodiscard]] std::string LogTail() const {
    return log_path_.empty() ? std::string{} : Tail(ReadFile(log_path_));
  }

  [[nodiscard]] bool ExitedWith(int expected_status) const {
    return exited_ && WIFEXITED(exit_status_) &&
           WEXITSTATUS(exit_status_) == expected_status;
  }

 private:
  bool Refresh() {
    if (pid_ <= 0) {
      return false;
    }
    int status = 0;
    const pid_t result = ::waitpid(pid_, &status, WNOHANG);
    if (result == pid_) {
      exit_status_ = status;
      exited_ = true;
      pid_ = 0;
      return false;
    }
    if (result < 0 && errno == ECHILD) {
      exited_ = true;
      pid_ = 0;
      return false;
    }
    return true;
  }

  pid_t pid_{0};
  int exit_status_{0};
  bool exited_{false};
  std::filesystem::path log_path_;
};

bool BindFreePort(std::uint16_t* port, std::string* error) {
  const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    *error = "socket failed: " + std::string(std::strerror(errno));
    return false;
  }
  int reuse = 1;
  (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(0);
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::bind(fd, reinterpret_cast<const sockaddr*>(&address),
             sizeof(address)) != 0) {
    const int saved_errno = errno;
    ::close(fd);
    *error =
        "bind free port failed: " + std::string(std::strerror(saved_errno));
    return false;
  }
  socklen_t size = sizeof(address);
  if (::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &size) != 0) {
    const int saved_errno = errno;
    ::close(fd);
    *error =
        "getsockname failed: " + std::string(std::strerror(saved_errno));
    return false;
  }
  ::close(fd);
  *port = ntohs(address.sin_port);
  return true;
}

std::optional<std::uint16_t> AllocateFreePort(
    std::set<std::uint16_t>* used, std::string* error) {
  for (int attempt = 0; attempt < 100; ++attempt) {
    std::uint16_t port = 0;
    if (!BindFreePort(&port, error)) {
      return std::nullopt;
    }
    if (port != 0 && used->insert(port).second) {
      return port;
    }
  }
  *error = "could not allocate a unique loopback port";
  return std::nullopt;
}

bool TcpReady(std::uint16_t port) {
  const int fd =
      ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (fd < 0) {
    return false;
  }
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  const int result =
      ::connect(fd, reinterpret_cast<const sockaddr*>(&address),
                sizeof(address));
  if (result == 0) {
    ::close(fd);
    return true;
  }
  if (errno != EINPROGRESS) {
    ::close(fd);
    return false;
  }
  fd_set writable;
  FD_ZERO(&writable);
  FD_SET(fd, &writable);
  timeval timeout{};
  timeout.tv_usec = 100'000;
  const int selected =
      ::select(fd + 1, nullptr, &writable, nullptr, &timeout);
  int socket_error = 0;
  socklen_t length = sizeof(socket_error);
  const bool ready =
      selected > 0 && FD_ISSET(fd, &writable) &&
      ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &socket_error, &length) == 0 &&
      socket_error == 0;
  ::close(fd);
  return ready;
}

bool WaitForPort(ChildProcess& process, std::uint16_t port,
                 std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (TcpReady(port)) {
      return true;
    }
    if (!process.Running()) {
      return false;
    }
    std::this_thread::sleep_for(50ms);
  }
  return false;
}

bool SendAll(int fd, std::string_view data) {
  std::size_t offset = 0;
  while (offset < data.size()) {
    const ssize_t sent =
        ::send(fd, data.data() + offset, data.size() - offset, MSG_NOSIGNAL);
    if (sent > 0) {
      offset += static_cast<std::size_t>(sent);
      continue;
    }
    if (sent < 0 && errno == EINTR) {
      continue;
    }
    return false;
  }
  return true;
}

bool ExecuteProxyTransaction(std::uint16_t port, std::string* error) {
  const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    *error = "socket failed: " + std::string(std::strerror(errno));
    return false;
  }
  timeval timeout{};
  timeout.tv_sec = 5;
  (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::connect(fd, reinterpret_cast<const sockaddr*>(&address),
                sizeof(address)) != 0) {
    *error = "connect failed: " + std::string(std::strerror(errno));
    ::close(fd);
    return false;
  }

  const std::array<std::pair<std::string_view, std::string_view>, 3>
      commands = {{
          {"*1\r\n$5\r\nBEGIN\r\n", "+OK\r\n"},
          {"*3\r\n$3\r\nSET\r\n$13\r\nf41:txn:value\r\n$4\r\ndone\r\n",
           "+QUEUED\r\n"},
          {"*1\r\n$6\r\nCOMMIT\r\n", "*"},
      }};
  for (const auto& [request, expected_prefix] : commands) {
    if (!SendAll(fd, request)) {
      *error = "send failed: " + std::string(std::strerror(errno));
      ::close(fd);
      return false;
    }
    std::string line;
    while (!line.ends_with("\r\n")) {
      char character = 0;
      const ssize_t received = ::recv(fd, &character, 1, 0);
      if (received > 0) {
        line.push_back(character);
        if (line.size() > 4096) {
          *error = "RaftProxy response line is too long";
          ::close(fd);
          return false;
        }
        continue;
      }
      if (received < 0 && errno == EINTR) {
        continue;
      }
      *error =
          "receive failed: " + std::string(std::strerror(errno));
      ::close(fd);
      return false;
    }
    if (!std::string_view(line).starts_with(expected_prefix)) {
      *error = "RaftProxy command failed: " + line;
      ::close(fd);
      return false;
    }
  }
  ::close(fd);
  return true;
}

std::optional<std::string> ReceiveAll(int fd) {
  std::string response;
  std::array<char, 8192> buffer{};
  while (true) {
    const ssize_t received = ::recv(fd, buffer.data(), buffer.size(), 0);
    if (received > 0) {
      response.append(buffer.data(), static_cast<std::size_t>(received));
      continue;
    }
    if (received < 0 && errno == EINTR) {
      continue;
    }
    if (received == 0) {
      return response;
    }
    return std::nullopt;
  }
}

bool SendSocketRequest(std::uint16_t port, std::string_view request,
                       std::string* response, std::string* error,
                       bool wait_for_close = true) {
  const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    *error = "socket failed: " + std::string(std::strerror(errno));
    return false;
  }
  timeval timeout{};
  timeout.tv_sec = 5;
  (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::connect(fd, reinterpret_cast<const sockaddr*>(&address),
                sizeof(address)) != 0) {
    *error = "connect failed: " + std::string(std::strerror(errno));
    ::close(fd);
    return false;
  }
  if (!SendAll(fd, request)) {
    *error = "send failed: " + std::string(std::strerror(errno));
    ::close(fd);
    return false;
  }
  if (!wait_for_close) {
    std::array<char, 4096> buffer{};
    const ssize_t received =
        ::recv(fd, buffer.data(), buffer.size(), 0);
    const int saved_errno = errno;
    ::close(fd);
    if (received <= 0) {
      *error =
          "receive failed: " + std::string(std::strerror(saved_errno));
      return false;
    }
    response->assign(buffer.data(), static_cast<std::size_t>(received));
    return true;
  }
  std::optional<std::string> received = ReceiveAll(fd);
  ::close(fd);
  if (!received.has_value()) {
    *error = "receive failed: " + std::string(std::strerror(errno));
    return false;
  }
  *response = std::move(*received);
  return true;
}

bool IsMetricNameStart(char character) {
  return (character >= 'A' && character <= 'Z') ||
         (character >= 'a' && character <= 'z') || character == '_' ||
         character == ':';
}

bool IsMetricNameCharacter(char character) {
  return IsMetricNameStart(character) ||
         (character >= '0' && character <= '9');
}

bool ParseMetricName(std::string_view text, std::size_t* offset) {
  if (text.empty() || !IsMetricNameStart(text.front())) {
    return false;
  }
  std::size_t current = 1;
  while (current < text.size() &&
         IsMetricNameCharacter(text[current])) {
    ++current;
  }
  *offset = current;
  return true;
}

bool ParseSeries(std::string_view line, std::size_t* series_end,
                 std::size_t* value_offset, std::string* error) {
  std::size_t offset = 0;
  if (!ParseMetricName(line, &offset)) {
    *error = "invalid metric name";
    return false;
  }
  if (offset < line.size() && line[offset] == '{') {
    ++offset;
    while (offset < line.size() && line[offset] != '}') {
      if (!IsMetricNameStart(line[offset])) {
        *error = "invalid label name";
        return false;
      }
      while (offset < line.size() && IsMetricNameCharacter(line[offset])) {
        ++offset;
      }
      if (offset + 2 >= line.size() || line[offset] != '=' ||
          line[offset + 1] != '"') {
        *error = "invalid label assignment";
        return false;
      }
      offset += 2;
      bool escaped = false;
      bool closed = false;
      while (offset < line.size()) {
        const char character = line[offset++];
        if (escaped) {
          escaped = false;
          continue;
        }
        if (character == '\\') {
          escaped = true;
          continue;
        }
        if (character == '"') {
          closed = true;
          break;
        }
      }
      if (!closed) {
        *error = "unterminated label value";
        return false;
      }
      if (offset == line.size()) {
        *error = "unterminated label set";
        return false;
      }
      if (line[offset] == ',') {
        ++offset;
        continue;
      }
      if (line[offset] != '}') {
        *error = "invalid label separator";
        return false;
      }
    }
    if (offset >= line.size() || line[offset] != '}') {
      *error = "unterminated label set";
      return false;
    }
    ++offset;
  }
  *series_end = offset;
  if (offset >= line.size() || line[offset] != ' ') {
    *error = "missing metric value";
    return false;
  }
  while (offset < line.size() && line[offset] == ' ') {
    ++offset;
  }
  if (offset >= line.size()) {
    *error = "missing metric value";
    return false;
  }
  *value_offset = offset;
  return true;
}

bool ParseFiniteNumber(std::string_view text, std::size_t* offset,
                       double* value) {
  const std::string token(text.substr(*offset));
  char* end = nullptr;
  errno = 0;
  const double parsed = std::strtod(token.c_str(), &end);
  if (errno == ERANGE || end == token.c_str() || !std::isfinite(parsed)) {
    return false;
  }
  *offset += static_cast<std::size_t>(end - token.c_str());
  *value = parsed;
  return true;
}

enum class MetricType {
  kCounter,
  kGauge,
  kHistogram,
  kSummary,
  kUntyped,
};

struct ParsedMetrics {
  std::map<std::string, MetricType> types;
  std::map<std::string, double> samples;
};

bool ParseMetricType(std::string_view value, MetricType* type) {
  if (value == "counter") {
    *type = MetricType::kCounter;
  } else if (value == "gauge") {
    *type = MetricType::kGauge;
  } else if (value == "histogram") {
    *type = MetricType::kHistogram;
  } else if (value == "summary") {
    *type = MetricType::kSummary;
  } else if (value == "untyped") {
    *type = MetricType::kUntyped;
  } else {
    return false;
  }
  return true;
}

bool ParsePrometheus(std::string_view text, ParsedMetrics* parsed,
                     std::string* error) {
  bool saw_help = false;
  bool saw_type = false;
  std::size_t line_number = 0;
  std::size_t begin = 0;
  while (begin <= text.size()) {
    const std::size_t end = text.find('\n', begin);
    std::string_view line = text.substr(
        begin, end == std::string_view::npos ? std::string_view::npos
                                            : end - begin);
    ++line_number;
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    if (line.empty()) {
      if (end == std::string_view::npos) {
        break;
      }
      begin = end + 1;
      continue;
    }
    if (line.front() == '#') {
      constexpr std::string_view kHelp = "# HELP ";
      constexpr std::string_view kType = "# TYPE ";
      if (line.starts_with(kHelp)) {
        std::size_t offset = 0;
        if (!ParseMetricName(line.substr(kHelp.size()), &offset)) {
          *error = "line " + std::to_string(line_number) +
                   ": invalid HELP metric name";
          return false;
        }
        saw_help = true;
      } else if (line.starts_with(kType)) {
        const std::string_view declaration = line.substr(kType.size());
        const std::size_t separator = declaration.find(' ');
        std::size_t name_end = 0;
        MetricType type = MetricType::kUntyped;
        if (separator == std::string_view::npos ||
            !ParseMetricName(declaration.substr(0, separator), &name_end) ||
            name_end != separator ||
            !ParseMetricType(declaration.substr(separator + 1), &type)) {
          *error = "line " + std::to_string(line_number) +
                   ": invalid TYPE declaration";
          return false;
        }
        parsed->types[std::string(declaration.substr(0, separator))] = type;
        saw_type = true;
      }
    } else {
      std::size_t series_end = 0;
      std::size_t value_offset = 0;
      if (!ParseSeries(line, &series_end, &value_offset, error)) {
        *error = "line " + std::to_string(line_number) + ": " + *error;
        return false;
      }
      double value = 0;
      if (!ParseFiniteNumber(line, &value_offset, &value)) {
        *error = "line " + std::to_string(line_number) +
                 ": invalid metric value";
        return false;
      }
      while (value_offset < line.size() && line[value_offset] == ' ') {
        ++value_offset;
      }
      if (value_offset < line.size()) {
        const std::string timestamp(line.substr(value_offset));
        std::int64_t ignored = 0;
        const auto [position, conversion_error] =
            std::from_chars(timestamp.data(),
                            timestamp.data() + timestamp.size(), ignored);
        if (conversion_error != std::errc{} ||
            position != timestamp.data() + timestamp.size()) {
          *error = "line " + std::to_string(line_number) +
                   ": invalid timestamp";
          return false;
        }
      }
      parsed->samples[std::string(line.substr(0, series_end))] = value;
    }
    if (end == std::string_view::npos) {
      break;
    }
    begin = end + 1;
  }
  if (!saw_help || !saw_type) {
    *error = "Prometheus text is missing HELP or TYPE metadata";
    return false;
  }
  if (parsed->samples.empty()) {
    *error = "Prometheus text has no metric samples";
    return false;
  }
  return true;
}

struct ScrapeResult {
  std::uint16_t port{0};
  std::string body;
  ParsedMetrics metrics;
};

struct ScrapeFailure {
  std::uint16_t port{0};
  std::string message;
};

using ScrapeOutcome =
    std::variant<ScrapeResult, ScrapeFailure>;

ScrapeOutcome ScrapeEndpoint(std::uint16_t port) {
  std::string headers_and_body;
  std::string error;
  const std::string request =
      "GET /metrics HTTP/1.1\r\nHost: 127.0.0.1:" +
      std::to_string(port) +
      "\r\nConnection: close\r\n\r\n";
  if (!SendSocketRequest(port, request, &headers_and_body, &error)) {
    return ScrapeFailure{port, std::move(error)};
  }
  const std::size_t header_end = headers_and_body.find("\r\n\r\n");
  if (header_end == std::string::npos) {
    return ScrapeFailure{port, "HTTP response has no header terminator"};
  }
  const std::string_view headers(headers_and_body.data(), header_end);
  if (!headers.starts_with("HTTP/1.1 200 OK\r\n")) {
    return ScrapeFailure{port, "HTTP status is not 200 OK"};
  }
  const std::string lower_headers =
      [&headers] {
        std::string value(headers);
        for (char& character : value) {
          if (character >= 'A' && character <= 'Z') {
            character = static_cast<char>(
                character - 'A' + 'a');
          }
        }
        return value;
      }();
  if (lower_headers.find("content-type: text/plain; version=0.0.4") ==
      std::string::npos) {
    return ScrapeFailure{port,
                         "HTTP response is not Prometheus text 0.0.4"};
  }
  const std::size_t content_length_offset =
      lower_headers.find("content-length:");
  if (content_length_offset == std::string::npos) {
    return ScrapeFailure{port, "HTTP response has no Content-Length"};
  }
  const std::size_t length_begin =
      lower_headers.find(':', content_length_offset) + 1;
  const std::size_t length_end = lower_headers.find("\r\n", length_begin);
  std::string length_text =
      lower_headers.substr(length_begin, length_end - length_begin);
  while (!length_text.empty() && length_text.front() == ' ') {
    length_text.erase(length_text.begin());
  }
  std::size_t expected_length = 0;
  const auto [position, conversion_error] =
      std::from_chars(length_text.data(),
                      length_text.data() + length_text.size(),
                      expected_length);
  if (conversion_error != std::errc{} ||
      position != length_text.data() + length_text.size()) {
    return ScrapeFailure{port, "HTTP Content-Length is invalid"};
  }
  std::string body = headers_and_body.substr(header_end + 4);
  if (body.size() != expected_length) {
    return ScrapeFailure{port, "HTTP body length does not match Content-Length"};
  }
  ParsedMetrics parsed;
  if (!ParsePrometheus(body, &parsed, &error)) {
    return ScrapeFailure{port, std::move(error)};
  }
  return ScrapeResult{port, std::move(body), std::move(parsed)};
}

using ScrapeSet = std::array<ScrapeOutcome, 4>;

ScrapeSet ScrapeAll(
    const std::array<std::uint16_t, 4>& ports) {
  ScrapeSet outcomes;
  std::array<std::thread, 4> workers;
  for (std::size_t index = 0; index < ports.size(); ++index) {
    workers[index] = std::thread([&outcomes, &ports, index] {
      outcomes[index] = ScrapeEndpoint(ports[index]);
    });
  }
  for (std::thread& worker : workers) {
    worker.join();
  }
  return outcomes;
}

std::optional<double> EndpointMetric(
    const ScrapeSet& outcomes, std::size_t endpoint,
    std::string_view series) {
  if (endpoint >= outcomes.size() ||
      !std::holds_alternative<ScrapeResult>(outcomes[endpoint])) {
    return std::nullopt;
  }
  const ParsedMetrics& metrics =
      std::get<ScrapeResult>(outcomes[endpoint]).metrics;
  const auto found = metrics.samples.find(std::string(series));
  return found == metrics.samples.end()
             ? std::nullopt
             : std::optional<double>(found->second);
}

bool CounterNonDecreasing(const ScrapeSet& before,
                          const ScrapeSet& after,
                          std::string* error) {
  for (std::size_t endpoint = 0; endpoint < before.size(); ++endpoint) {
    if (!std::holds_alternative<ScrapeResult>(before[endpoint]) ||
        !std::holds_alternative<ScrapeResult>(after[endpoint])) {
      *error = "a scrape failed while comparing counters";
      return false;
    }
    const ParsedMetrics& first =
        std::get<ScrapeResult>(before[endpoint]).metrics;
    const ParsedMetrics& second =
        std::get<ScrapeResult>(after[endpoint]).metrics;
    for (const auto& [series, value] : first.samples) {
      const std::string family =
          series.substr(0, series.find_first_of("{ "));
      const auto type = first.types.find(family);
      if (type == first.types.end() ||
          type->second != MetricType::kCounter) {
        continue;
      }
      const auto next = second.samples.find(series);
      if (next == second.samples.end() || next->second < value) {
        *error = "counter decreased at endpoint port " +
                 std::to_string(std::get<ScrapeResult>(before[endpoint]).port) +
                 ": " + series;
        return false;
      }
    }
  }
  return true;
}

struct BinaryPaths {
  std::filesystem::path raftkv_server;
  std::filesystem::path raftpd_server;
  std::filesystem::path raftproxy;
  std::filesystem::path tradecore_server;
  std::filesystem::path tradecore_cli;
  std::filesystem::path pd_kv_agent;
};

std::optional<BinaryPaths> ResolveBinaryPaths() {
  BinaryPaths paths{
      .raftkv_server = EnvironmentValue(kRaftKvServer),
      .raftpd_server = EnvironmentValue(kRaftPdServer),
      .raftproxy = EnvironmentValue(kRaftProxy),
      .tradecore_server = EnvironmentValue(kTradeCoreServer),
      .tradecore_cli = EnvironmentValue(kTradeCoreCli),
      .pd_kv_agent = EnvironmentValue(kPdKvAgent),
  };
  const std::array<std::pair<std::string_view,
                             const std::filesystem::path*>, 6>
      required = {{
          {kRaftKvServer, &paths.raftkv_server},
          {kRaftPdServer, &paths.raftpd_server},
          {kRaftProxy, &paths.raftproxy},
          {kTradeCoreServer, &paths.tradecore_server},
          {kTradeCoreCli, &paths.tradecore_cli},
          {kPdKvAgent, &paths.pd_kv_agent},
      }};
  std::vector<std::string> missing;
  for (const auto& [name, path] : required) {
    if (path->empty() || !std::filesystem::is_regular_file(*path) ||
        ::access(path->c_str(), X_OK) != 0) {
      missing.push_back(std::string(name));
    }
  }
  if (missing.empty()) {
    return paths;
  }
  if (!EnvironmentFlag(kExplicitEnable)) {
    return std::nullopt;
  }
  std::ostringstream message;
  message << "F4.1 explicitly enabled, but executable paths are missing or "
             "not executable:";
  for (const std::string& name : missing) {
    message << ' ' << name;
  }
  throw std::runtime_error(message.str());
}

bool WriteTextFile(const std::filesystem::path& path,
                   std::string_view contents, std::string* error) {
  std::ofstream output(path, std::ios::trunc);
  output << contents;
  if (!output) {
    *error = "failed to write " + path.string();
    return false;
  }
  return true;
}

bool CreateDailyBarFixture(const std::filesystem::path& path,
                           std::string* error) {
  try {
    duckdb::DuckDB database(path.string());
    duckdb::Connection connection(database);
    const std::array<std::string_view, 3> statements = {
        "CREATE SCHEMA md",
        "CREATE TABLE md.daily_bar("
        "stock_code VARCHAR, trade_date DATE, open DOUBLE, high DOUBLE, "
        "low DOUBLE, close DOUBLE, volume_share DOUBLE, vwap DOUBLE)",
        "INSERT INTO md.daily_bar VALUES('SH600000', DATE '2026-09-21', "
        "10.0, 11.0, 9.5, 10.5, 1000.0, 10.25), "
        "('SH600000', DATE '2026-09-22', 10.5, 11.5, 10.25, 11.0, "
        "1000.0, 10.8)",
    };
    for (std::string_view statement : statements) {
      std::unique_ptr<duckdb::MaterializedQueryResult> result =
          connection.Query(std::string(statement));
      if (!result || result->HasError()) {
        *error = "failed to create DuckDB fixture: " +
                 (result ? result->GetError() : std::string("no result"));
        return false;
      }
    }
    return true;
  } catch (const std::exception& exception) {
    *error =
        "failed to create DuckDB fixture: " + std::string(exception.what());
    return false;
  }
}

bool RunCommand(ChildProcess* process,
                const std::filesystem::path& executable,
                const std::vector<std::string>& arguments,
                const std::filesystem::path& log_path,
                std::chrono::milliseconds timeout,
                std::string* error) {
  if (!process->Start(executable, arguments, log_path, error)) {
    return false;
  }
  int exit_status = 0;
  if (!process->Wait(timeout, &exit_status)) {
    *error = "command timed out: " + executable.string() +
             "\n" + process->LogTail();
    process->Stop();
    return false;
  }
  if (!process->ExitedWith(0)) {
    *error = "command failed: " + executable.string() +
             "\n" + process->LogTail();
    return false;
  }
  return true;
}

bool WaitForTradeCore(const BinaryPaths& paths, ChildProcess* process,
                      std::uint16_t port,
                      const TemporaryDirectory& directory,
                      std::string* error) {
  const auto deadline = std::chrono::steady_clock::now() + 90s;
  std::size_t attempt = 0;
  while (std::chrono::steady_clock::now() < deadline) {
    ChildProcess command;
    std::string command_error;
    const auto log =
        directory.path() / ("tradecore-status-" +
                            std::to_string(attempt++) + ".log");
    if (RunCommand(
            &command, paths.tradecore_cli,
            {"--endpoint=127.0.0.1:" + std::to_string(port), "status"}, log,
            10s, &command_error)) {
      const std::string output = ReadFile(log);
      if (output.find("state=RUNNING") != std::string::npos &&
          output.find("accepting_orders=true") != std::string::npos &&
          output.find("storage_ready=true") != std::string::npos) {
        return true;
      }
    }
    if (process != nullptr && !process->Running()) {
      *error = "TradeCore exited during startup";
      return false;
    }
    std::this_thread::sleep_for(250ms);
  }
  *error = "TradeCore did not become ready";
  return false;
}

bool SubmitOrder(const BinaryPaths& paths, std::uint16_t service_port,
                 const TemporaryDirectory& directory,
                 std::size_t sequence, bool buy,
                 std::string* error) {
  const auto log =
      directory.path() / ("submit-" + std::to_string(sequence) + ".log");
  ChildProcess command;
  return RunCommand(
      &command, paths.tradecore_cli,
      {"--endpoint=127.0.0.1:" + std::to_string(service_port), "submit",
       "--client-order-id=f41-" + std::to_string(sequence),
       "--req-id=" + std::to_string(sequence),
       "--account-id=" + std::string(buy ? "1" : "2"),
       "--symbol-id=7", "--side=" + std::string(buy ? "BUY" : "SELL"),
       "--order-type=LIMIT", "--price=110000",
       "--qty=10"},
      log, 15s, error);
}

}  // namespace

TEST(TelemetryIntegrationTest, ScrapesAllFourProcessesConcurrently) {
  const std::optional<BinaryPaths> resolved = ResolveBinaryPaths();
  if (!resolved.has_value()) {
    GTEST_SKIP()
        << "Set TRADEENGINE_F41_* executable variables to run the real "
           "four-process telemetry integration test";
  }
  const BinaryPaths& paths = *resolved;

  TemporaryDirectory directory;
  ASSERT_FALSE(directory.path().empty())
      << "failed to create temporary directory";
  std::string error;
  std::set<std::uint16_t> used_ports;
  std::array<std::optional<std::uint16_t>, 8> allocated;
  for (std::optional<std::uint16_t>& port : allocated) {
    port = AllocateFreePort(&used_ports, &error);
    ASSERT_TRUE(port.has_value()) << error;
  }
  const std::uint16_t pd_port = *allocated[0];
  const std::uint16_t kv_port = *allocated[1];
  const std::uint16_t proxy_port = *allocated[2];
  const std::uint16_t service_port = *allocated[3];
  const std::array<std::uint16_t, 4> metrics_ports = {
      *allocated[4], *allocated[5], *allocated[6], *allocated[7]};

  const std::string loopback = "127.0.0.1";
  const std::string pd_endpoint =
      loopback + ":" + std::to_string(pd_port);
  const std::string kv_endpoint =
      loopback + ":" + std::to_string(kv_port);
  const std::string proxy_endpoint =
      loopback + ":" + std::to_string(proxy_port);
  const auto pd_data = directory.path() / "pd";
  const auto kv_data = directory.path() / "kv";
  const auto pd_log = directory.path() / "pd.log";
  const auto kv_log = directory.path() / "kv.log";
  const auto agent_log = directory.path() / "agent.log";
  const auto proxy_log = directory.path() / "proxy.log";
  const auto tradecore_log = directory.path() / "tradecore.log";

  const auto interface_path = directory.path() / "interfaces.conf";
  ASSERT_TRUE(WriteTextFile(
      interface_path,
      "schema_version=1\n"
      "cluster_id=f41-telemetry\n"
      "interface_revision=1\n"
      "pd_endpoints=" + pd_endpoint + "\n"
      "kv_endpoints=" + kv_endpoint + "\n"
      "proxy_endpoint=" + proxy_endpoint + "\n",
      &error))
      << error;
  const auto database_path = directory.path() / "daily-bars.duckdb";
  ASSERT_TRUE(CreateDailyBarFixture(database_path, &error)) << error;
  const auto service_config = directory.path() / "tradecore.conf";
  ASSERT_TRUE(WriteTextFile(
      service_config,
      "storage_interface=" + interface_path.string() + "\n"
      "listen_ip=127.0.0.1\n"
      "listen_port=" + std::to_string(service_port) + "\n"
      "database=" + database_path.string() + "\n"
      "start_date=2026-09-21\n"
      "end_date=2026-09-30\n"
      "stock_code=SH600000\n"
      "symbol_id=7\n"
      "buyer_cash=1000000000000\n"
      "seller_qty=1000\n"
      "snapshot_interval=1024\n",
      &error))
      << error;

  ChildProcess pd;
  ASSERT_TRUE(pd.Start(
      paths.raftpd_server,
      {"--node-id=1", "--listen=" + pd_endpoint,
       "--peers=1@" + pd_endpoint,
       "--data-dir=" + pd_data.string(),
       "--max-replicas=1", "--schedule-interval-ms=50",
       "--store-heartbeat-timeout-ms=1000",
       "--max-pending-operators=64", "--tso-lease-window-ms=3000",
       "--balance-tolerance=0",
       "--max-region-size-bytes=1073741824",
       "--max-region-write-qps=0", "--metrics-bind=127.0.0.1",
       "--metrics-port=" + std::to_string(metrics_ports[1]),
       "--metrics-nice=19"},
      pd_log, &error))
      << error;
  ASSERT_TRUE(WaitForPort(pd, pd_port, 30s))
      << "RaftPD did not listen\n" << pd.LogTail();

  ChildProcess kv;
  ASSERT_TRUE(kv.Start(
      paths.raftkv_server,
      {"--id=1", "--addr=" + kv_endpoint, "--listen-ip=127.0.0.1",
       "--peers=1@" + kv_endpoint, "--voters=1",
       "--data-dir=" + kv_data.string(), "--rpc-io-threads=2",
       "--metrics-bind=127.0.0.1",
       "--metrics-port=" + std::to_string(metrics_ports[0]),
       "--metrics-nice=19"},
      kv_log, &error))
      << error;
  ASSERT_TRUE(WaitForPort(kv, kv_port, 30s))
      << "RaftKV did not listen\n" << kv.LogTail();

  ChildProcess agent;
  ASSERT_TRUE(agent.Start(
      paths.pd_kv_agent,
      {"--pd-endpoints=" + pd_endpoint, "--kv-nodes=1@" + kv_endpoint,
       "--region-id=1", "--interval-ms=50", "--timeout-ms=1000",
       "--capacity-bytes=1073741824"},
      agent_log, &error))
      << error;

  ChildProcess proxy;
  ASSERT_TRUE(proxy.Start(
      paths.raftproxy,
      {"--pd=" + pd_endpoint, "--listen-ip=127.0.0.1",
       "--port=" + std::to_string(proxy_port),
       "--rate-capacity=10000000", "--rate-refill=10000000",
       "--lock-ttl-ms=5000", "--metrics-bind=127.0.0.1",
       "--metrics-port=" + std::to_string(metrics_ports[3]),
       "--metrics-nice=19"},
      proxy_log, &error))
      << error;
  ASSERT_TRUE(WaitForPort(proxy, proxy_port, 30s))
      << "RaftProxy did not listen\n" << proxy.LogTail();

  bool proxy_ready = false;
  std::string last_proxy_response;
  std::string last_proxy_error;
  const auto proxy_deadline = std::chrono::steady_clock::now() + 30s;
  while (std::chrono::steady_clock::now() < proxy_deadline) {
    std::string response;
    std::string socket_error;
    if (SendSocketRequest(
            proxy_port,
            "*3\r\n$3\r\nSET\r\n$15\r\nf41:proxy:ready\r\n$5\r\nready\r\n",
            &response, &socket_error, false) &&
        response == "+OK\r\n") {
      proxy_ready = true;
      break;
    }
    last_proxy_response = response;
    last_proxy_error = socket_error;
    if (!proxy.Running() || !agent.Running()) {
      break;
    }
    std::this_thread::sleep_for(100ms);
  }
  ASSERT_TRUE(proxy_ready)
      << "RaftProxy did not receive a routed region\n"
      << "last response: " << last_proxy_response
      << "\nlast socket error: " << last_proxy_error << '\n'
      << "proxy:\n" << proxy.LogTail() << "\nagent:\n" << agent.LogTail();

  std::string transaction_error;
  ASSERT_TRUE(ExecuteProxyTransaction(proxy_port, &transaction_error))
      << transaction_error;

  ChildProcess tradecore;
  ASSERT_TRUE(tradecore.Start(
      paths.tradecore_server,
      {"--service-config=" + service_config.string(),
       "--metrics-bind=127.0.0.1",
       "--metrics-port=" + std::to_string(metrics_ports[2]),
       "--metrics-nice=19", "--enable-telemetry"},
      tradecore_log, &error))
      << error;
  ASSERT_TRUE(WaitForTradeCore(
      paths, &tradecore, service_port, directory, &error))
      << error << "\nTradeCore output:\n" << tradecore.LogTail();

  for (std::size_t sequence = 1; sequence <= 8; ++sequence) {
    ASSERT_TRUE(SubmitOrder(paths, service_port, directory, sequence,
                            sequence % 2 == 1, &error))
        << error;
  }
  std::this_thread::sleep_for(250ms);

  const ScrapeSet first = ScrapeAll(metrics_ports);
  for (const ScrapeOutcome& outcome : first) {
    ASSERT_TRUE(std::holds_alternative<ScrapeResult>(outcome))
        << "scrape failed: "
        << (std::holds_alternative<ScrapeFailure>(outcome)
                ? std::to_string(
                      std::get<ScrapeFailure>(outcome).port) +
                      ": " + std::get<ScrapeFailure>(outcome).message
                : std::string{});
  }

  for (std::size_t sequence = 9; sequence <= 12; ++sequence) {
    ASSERT_TRUE(SubmitOrder(paths, service_port, directory, sequence,
                            sequence % 2 == 1, &error))
        << error;
  }
  std::this_thread::sleep_for(250ms);
  const ScrapeSet second = ScrapeAll(metrics_ports);
  for (const ScrapeOutcome& outcome : second) {
    ASSERT_TRUE(std::holds_alternative<ScrapeResult>(outcome))
        << "second scrape failed: "
        << (std::holds_alternative<ScrapeFailure>(outcome)
                ? std::get<ScrapeFailure>(outcome).message
                : std::string{});
  }

  constexpr std::size_t kRaftKvEndpoint = 0;
  constexpr std::size_t kRaftPdEndpoint = 1;
  constexpr std::size_t kTradeCoreEndpoint = 2;
  constexpr std::size_t kRaftProxyEndpoint = 3;
  const std::array<std::pair<std::size_t, std::string_view>, 7>
      module_endpoints = {{
          {kTradeCoreEndpoint, "oms"},
          {kTradeCoreEndpoint, "riskgate"},
          {kTradeCoreEndpoint, "matchcore"},
          {kTradeCoreEndpoint, "feedhub"},
          {kRaftKvEndpoint, "raftkv"},
          {kRaftPdEndpoint, "raftpd"},
          {kRaftProxyEndpoint, "raftproxy"},
      }};
  for (const auto& [endpoint, module] : module_endpoints) {
    const std::string series =
        "tradeengine_module_events_total{module=\"" +
        std::string(module) + "\"}";
    const std::optional<double> value =
        EndpointMetric(second, endpoint, series);
    ASSERT_TRUE(value.has_value())
        << "module counter is missing: " << module;
    EXPECT_GT(*value, 0) << module;
    std::cout << "[ F41 ] module=" << module
              << " endpoint=" << endpoint << " value=" << *value
              << '\n';
  }

  const std::array<std::pair<std::size_t, std::string_view>, 6>
      latency_endpoints = {{
          {kTradeCoreEndpoint, "risk"},
          {kTradeCoreEndpoint, "match"},
          {kTradeCoreEndpoint, "e2e"},
          {kRaftKvEndpoint, "raft_commit"},
          {kRaftKvEndpoint, "raft_apply"},
          {kRaftProxyEndpoint, "storage_txn"},
      }};
  for (const auto& [endpoint, stage] : latency_endpoints) {
    const std::string series =
        "tradeengine_latency_window_samples{stage=\"" +
        std::string(stage) + "\"}";
    const std::optional<double> samples =
        EndpointMetric(second, endpoint, series);
    ASSERT_TRUE(samples.has_value())
        << "latency window is missing: " << stage;
    EXPECT_GT(*samples, 0) << stage;
    const std::string p99_series =
        "tradeengine_latency_p99_nanoseconds{stage=\"" +
        std::string(stage) + "\"}";
    const std::optional<double> p99 =
        EndpointMetric(second, endpoint, p99_series);
    ASSERT_TRUE(p99.has_value())
        << "latency P99 is missing: " << stage;
    EXPECT_GT(*p99, 0) << stage;
    std::cout << "[ F41 ] latency=" << stage
              << " endpoint=" << endpoint << " samples=" << *samples
              << " p99_ns=" << *p99 << '\n';
  }
  std::string counter_error;
  EXPECT_TRUE(CounterNonDecreasing(first, second, &counter_error))
      << counter_error;

  const std::array<std::string_view, 4> endpoint_names = {
      "RaftKV", "RaftPD", "TradeCore", "RaftProxy"};
  for (std::size_t endpoint = 0; endpoint < second.size(); ++endpoint) {
    const ScrapeResult& result =
        std::get<ScrapeResult>(second[endpoint]);
    std::cout << "[ F41 ] endpoint=" << endpoint_names[endpoint]
              << " http_status=200 format=prometheus-0.0.4 port="
              << result.port << " body_bytes=" << result.body.size()
              << '\n';
  }
}
