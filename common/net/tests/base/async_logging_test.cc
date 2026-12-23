#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "te/net/base/async_logging.h"
#include "te/net/base/countdown_latch.h"
#include "te/net/base/file_util.h"
#include "te/net/base/log_file.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

int failures = 0;

void Check(bool condition, const char* expression, int line) {
  if (!condition) {
    std::cerr << "line " << line << ": check failed: " << expression << '\n';
    ++failures;
  }
}

#define CHECK(expression) Check((expression), #expression, __LINE__)

class TempDir : public te::net::NonCopyable {
 public:
  explicit TempDir(const char* tag) {
    std::string pattern = "/tmp/te_net_f16_test_";
    pattern += tag;
    pattern += "_XXXXXX";
    std::vector<char> writable(pattern.begin(), pattern.end());
    writable.push_back('\0');
    const char* const created = ::mkdtemp(writable.data());
    if (created != nullptr) {
      path_ = created;
    }
  }

  ~TempDir() {
    if (path_.empty()) {
      return;
    }

    DIR* const directory = ::opendir(path_.c_str());
    if (directory != nullptr) {
      while (struct dirent* const entry = ::readdir(directory)) {
        if (std::strcmp(entry->d_name, ".") == 0 ||
            std::strcmp(entry->d_name, "..") == 0) {
          continue;
        }
        const std::string file = path_ + "/" + entry->d_name;
        (void)::unlink(file.c_str());
      }
      (void)::closedir(directory);
    }
    (void)::rmdir(path_.c_str());
  }

  bool Valid() const noexcept { return !path_.empty(); }
  const std::string& Path() const noexcept { return path_; }

 private:
  std::string path_;
};

std::vector<std::string> ListFiles(const std::string& directory_path) {
  std::vector<std::string> files;
  DIR* const directory = ::opendir(directory_path.c_str());
  if (directory == nullptr) {
    return files;
  }

  while (struct dirent* const entry = ::readdir(directory)) {
    if (std::strcmp(entry->d_name, ".") == 0 ||
        std::strcmp(entry->d_name, "..") == 0) {
      continue;
    }
    files.push_back(directory_path + "/" + entry->d_name);
  }
  (void)::closedir(directory);
  std::sort(files.begin(), files.end());
  return files;
}

bool ReadFile(const std::string& path, std::string* content) {
  std::ifstream input(path.c_str(), std::ios::binary);
  if (!input) {
    return false;
  }
  content->assign(std::istreambuf_iterator<char>(input),
                  std::istreambuf_iterator<char>());
  return !input.bad();
}

std::string ReadAllFiles(const std::string& directory_path) {
  std::string combined;
  for (const std::string& file : ListFiles(directory_path)) {
    std::string content;
    if (ReadFile(file, &content)) {
      combined += content;
    }
  }
  return combined;
}

void TestAppendFile() {
  TempDir temp("append");
  CHECK(temp.Valid());
  if (!temp.Valid()) {
    return;
  }

  const std::string missing =
      temp.Path() + "/missing/nested/generated.log";
  {
    te::net::file_util::AppendFile file(missing);
    CHECK(!file.IsOpen());
    CHECK(file.WrittenBytes() == 0);
    file.Append("ignored", 7);
    file.Flush();
    CHECK(!file.IsOpen());
  }
  CHECK(::access(missing.c_str(), F_OK) != 0);

  const std::string path = temp.Path() + "/append.log";
  const std::vector<std::string> chunks = {
      "alpha\n", "beta\n", "gamma\n"};
  std::string expected;
  std::size_t expected_size = 0;
  {
    te::net::file_util::AppendFile file(path);
    CHECK(file.IsOpen());
    CHECK(file.WrittenBytes() == 0);
    for (const std::string& chunk : chunks) {
      file.Append(chunk.data(), chunk.size());
      expected += chunk;
      expected_size += chunk.size();
      CHECK(file.WrittenBytes() == static_cast<off_t>(expected_size));
    }
    file.Flush();
  }

  {
    te::net::file_util::AppendFile file(path);
    CHECK(file.IsOpen());
    const std::string tail = "delta\n";
    file.Append(tail.data(), tail.size());
    expected += tail;
    CHECK(file.WrittenBytes() == static_cast<off_t>(tail.size()));
    file.Flush();
  }

  std::string actual;
  CHECK(ReadFile(path, &actual));
  CHECK(actual == expected);
}

void TestLogFileSameSecondRolling() {
  TempDir temp("logfile");
  CHECK(temp.Valid());
  if (!temp.Valid()) {
    return;
  }

  const std::string basename = temp.Path() + "/roll";
  std::vector<std::string> records;
  for (int i = 0; i < 6; ++i) {
    char buffer[64];
    const int length =
        ::snprintf(buffer, sizeof(buffer), "record-%02d-payload\n", i);
    CHECK(length > 0);
    if (length > 0) {
      records.emplace_back(buffer, static_cast<std::size_t>(length));
    }
  }

  std::size_t expected_bytes = 0;
  for (const std::string& record : records) {
    expected_bytes += record.size();
  }

  {
    te::net::LogFile log_file(basename, 8, true, 1, 1);
    for (const std::string& record : records) {
      log_file.Append(record.data(), static_cast<int>(record.size()));
    }
    log_file.Flush();
  }

  const std::vector<std::string> files = ListFiles(temp.Path());
  CHECK(files.size() >= 3);

  std::map<std::string, int> timestamp_counts;
  std::set<std::string> written_lines;
  std::size_t total_bytes = 0;
  std::size_t total_lines = 0;
  for (const std::string& file : files) {
    CHECK(file.rfind(basename + ".", 0) == 0);
    CHECK(file.size() >= 4 &&
          file.compare(file.size() - 4, 4, ".log") == 0);

    const std::string stem = file.substr(basename.size() + 1);
    CHECK(stem.size() > 15 && stem[15] == '.');
    if (stem.size() > 15) {
      ++timestamp_counts[stem.substr(0, 15)];
    }

    std::string content;
    CHECK(ReadFile(file, &content));
    total_bytes += content.size();

    std::string line;
    for (char value : content) {
      if (value == '\n') {
        CHECK(written_lines.insert(line).second);
        line.clear();
        ++total_lines;
      } else {
        line += value;
      }
    }
    CHECK(line.empty());
  }

  CHECK(total_lines == records.size());
  CHECK(total_bytes == expected_bytes);
  CHECK(written_lines.size() == records.size());
  for (const std::string& record : records) {
    CHECK(written_lines.count(record.substr(0, record.size() - 1)) == 1);
  }

  bool rolled_twice_in_same_second = false;
  for (const auto& entry : timestamp_counts) {
    if (entry.second >= 2) {
      rolled_twice_in_same_second = true;
    }
  }
  CHECK(rolled_twice_in_same_second);
}

void TestAsyncLoggingTimeoutFlush() {
  TempDir temp("timeout");
  CHECK(temp.Valid());
  if (!temp.Valid()) {
    return;
  }

  const std::string basename = temp.Path() + "/timeout";
  const std::string line = "flushed-by-timeout\n";
  {
    te::net::AsyncLogging logging(basename, 256 * 1024, 1);
    logging.Start();
    logging.Append(line.data(), static_cast<int>(line.size()));
    std::this_thread::sleep_for(std::chrono::milliseconds(1300));
    CHECK(ReadAllFiles(temp.Path()) == line);
  }
  CHECK(ReadAllFiles(temp.Path()) == line);
}

void TestAsyncLoggingDestroyedWithoutStart() {
  TempDir temp("unstarted");
  CHECK(temp.Valid());
  if (!temp.Valid()) {
    return;
  }

  const std::string basename = temp.Path() + "/unstarted";
  {
    te::net::AsyncLogging logging(basename, 256 * 1024, 1);
  }
  CHECK(ListFiles(temp.Path()).empty());
}

void TestAsyncLoggingInvalidAppend() {
  TempDir temp("invalid");
  CHECK(temp.Valid());
  if (!temp.Valid()) {
    return;
  }

  const std::string basename = temp.Path() + "/invalid";
  const std::string large(static_cast<std::size_t>(te::net::kLargeBuffer) + 1,
                          'x');
  const std::string tail = "\n";
  {
    te::net::AsyncLogging logging(basename, 8 * 1024 * 1024, 1, 0);
    logging.Start();
    logging.Append(nullptr, 1);
    logging.Append("ignored", 0);
    logging.Append("ignored", -1);
    logging.Append(large.data(), static_cast<int>(large.size()));
    logging.Append(tail.data(), static_cast<int>(tail.size()));
    logging.Stop();
  }

  const std::string content = ReadAllFiles(temp.Path());
  CHECK(content.size() == large.size() + tail.size());
  CHECK(content.compare(0, large.size(), large) == 0);
  CHECK(content.compare(large.size(), tail.size(), tail) == 0);
}

void TestAsyncLoggingAppendBeforeStart() {
  TempDir temp("before");
  CHECK(temp.Valid());
  if (!temp.Valid()) {
    return;
  }

  const std::string basename = temp.Path() + "/before";
  const std::string line = "before-start\n";
  {
    te::net::AsyncLogging logging(basename, 256 * 1024, 1, 0);
    logging.Append(line.data(), static_cast<int>(line.size()));
    logging.Start();
    logging.Stop();
  }
  CHECK(ReadAllFiles(temp.Path()) == line);
}

void TestAsyncLoggingAppendAfterStop() {
  TempDir temp("after");
  CHECK(temp.Valid());
  if (!temp.Valid()) {
    return;
  }

  const std::string basename = temp.Path() + "/after";
  const std::string line = "after-stop\n";
  {
    te::net::AsyncLogging logging(basename, 256 * 1024, 1, 0);
    logging.Start();
    logging.Stop();
    logging.Append(line.data(), static_cast<int>(line.size()));
  }
  CHECK(ReadAllFiles(temp.Path()).empty());
}

void TestAsyncLoggingLossless() {
  TempDir temp("async");
  CHECK(temp.Valid());
  if (!temp.Valid()) {
    return;
  }

  constexpr int kThreadCount = 4;
  constexpr int kLinesPerThread = 250000;
  constexpr int kTotalLines = kThreadCount * kLinesPerThread;
  constexpr std::size_t kLineLength = 9;
  const std::string basename = temp.Path() + "/async";

  {
    te::net::AsyncLogging logging(basename, 256 * 1024, 1, 0);
    logging.Start();
    logging.Start();

    te::net::CountDownLatch ready(kThreadCount);
    te::net::CountDownLatch start(1);
    std::vector<std::thread> writers;
    writers.reserve(kThreadCount);
    for (int thread_id = 0; thread_id < kThreadCount; ++thread_id) {
      writers.emplace_back([&, thread_id]() {
        ready.CountDown();
        start.Wait();
        char line[32];
        for (int sequence = 0; sequence < kLinesPerThread; ++sequence) {
          const int length = ::snprintf(
              line, sizeof(line), "T%d%06d\n", thread_id, sequence);
          logging.Append(line, length);
        }
      });
    }

    ready.Wait();
    start.CountDown();
    for (std::thread& writer : writers) {
      writer.join();
    }

    logging.Stop();
    logging.Stop();
  }

  std::vector<std::string> files = ListFiles(temp.Path());
  CHECK(!files.empty());

  char hostname[256] = {};
  CHECK(::gethostname(hostname, sizeof(hostname) - 1) == 0);
  const std::string host_and_pid =
      std::string(".") + hostname + "." + std::to_string(::getpid());
  const auto roll_key = [&](const std::string& file) {
    const std::string stem = file.substr(basename.size() + 1);
    const std::string timestamp = stem.substr(0, 15);
    unsigned int sequence = 0;
    const std::size_t marker = stem.find(host_and_pid, 15);
    if (marker != std::string::npos) {
      const std::size_t sequence_position =
          marker + host_and_pid.size();
      const std::size_t log_position = stem.rfind(".log");
      if (log_position != std::string::npos &&
          sequence_position < log_position &&
          sequence_position + 1 < log_position) {
        bool numeric = true;
        for (std::size_t i = sequence_position + 1; i < log_position; ++i) {
          if (stem[i] < '0' || stem[i] > '9') {
            numeric = false;
            break;
          }
          sequence = sequence * 10U +
                     static_cast<unsigned int>(stem[i] - '0');
        }
        if (!numeric) {
          sequence = 0;
        }
      }
    }
    return std::make_pair(timestamp, sequence);
  };
  std::sort(files.begin(), files.end(),
            [&](const std::string& lhs, const std::string& rhs) {
              return roll_key(lhs) < roll_key(rhs);
            });

  std::string combined;
  combined.reserve(static_cast<std::size_t>(kTotalLines) * kLineLength);
  for (const std::string& file : files) {
    std::string content;
    CHECK(ReadFile(file, &content));
    combined += content;
  }
  CHECK(combined.size() ==
        static_cast<std::size_t>(kTotalLines) * kLineLength);

  std::vector<unsigned char> seen(static_cast<std::size_t>(kTotalLines), 0);
  std::size_t total_lines = 0;
  for (std::size_t line = 0;
       line < static_cast<std::size_t>(kTotalLines) &&
       line * kLineLength < combined.size();
       ++line) {
    const std::size_t position = line * kLineLength;
    if (combined.size() - position < kLineLength ||
        combined[position] != 'T' ||
        combined[position + kLineLength - 1] != '\n') {
      CHECK(false);
      break;
    }

    const int thread_id = combined[position + 1] - '0';
    bool valid = thread_id >= 0 && thread_id < kThreadCount;
    int sequence = 0;
    for (std::size_t digit_index = 0; digit_index < 6; ++digit_index) {
      const char digit = combined[position + 2 + digit_index];
      if (digit < '0' || digit > '9') {
        valid = false;
        break;
      }
      sequence = sequence * 10 + (digit - '0');
    }
    if (!valid || sequence >= kLinesPerThread) {
      CHECK(false);
      break;
    }

    const std::size_t index =
        static_cast<std::size_t>(thread_id * kLinesPerThread + sequence);
    if (seen[index] != 0) {
      CHECK(false);
    }
    seen[index] = 1;
    ++total_lines;
  }

  CHECK(total_lines == static_cast<std::size_t>(kTotalLines));
  CHECK(std::all_of(seen.begin(), seen.end(),
                    [](unsigned char value) { return value == 1; }));
}

}  // namespace

int main() {
  TestAppendFile();
  TestLogFileSameSecondRolling();
  TestAsyncLoggingTimeoutFlush();
  TestAsyncLoggingDestroyedWithoutStart();
  TestAsyncLoggingInvalidAppend();
  TestAsyncLoggingAppendBeforeStart();
  TestAsyncLoggingAppendAfterStop();
  TestAsyncLoggingLossless();

  if (failures != 0) {
    std::cerr << failures << " check(s) failed\n";
    return 1;
  }
  return 0;
}
