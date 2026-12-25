#include "rolling_file_sink.h"

#include "te/tracing/types.h"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <utility>
#include <vector>

static_assert(__cplusplus == 201703L,
              "rolling file sink tests must use C++17");

namespace {

using te::tracing::TraceRecord;
using te::tracing::internal::RollingFileConfig;
using te::tracing::internal::RollingFileSink;

bool Check(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "%s\n", message);
  }
  return condition;
}

std::string JoinPath(const std::string& directory,
                     const std::string& name) {
  if (!directory.empty() && directory.back() == '/') {
    return directory + name;
  }
  return directory + "/" + name;
}

bool EndsWith(const std::string& value,
              const std::string& suffix) {
  return value.size() >= suffix.size() &&
         value.compare(value.size() - suffix.size(),
                       suffix.size(), suffix) == 0;
}

class TempDirectory final {
 public:
  TempDirectory() {
    char pattern[] = "/tmp/te_tracing_rolling_XXXXXX";
    char* created = ::mkdtemp(pattern);
    if (created != nullptr) {
      path_ = created;
    }
  }

  ~TempDirectory() {
    Remove();
  }

  TempDirectory(const TempDirectory&) = delete;
  TempDirectory& operator=(const TempDirectory&) = delete;

  const std::string& path() const noexcept {
    return path_;
  }

 private:
  void Remove() noexcept {
    if (path_.empty()) {
      return;
    }
    DIR* directory = ::opendir(path_.c_str());
    if (directory != nullptr) {
      while (struct dirent* entry = ::readdir(directory)) {
        const std::string name(entry->d_name);
        if (name == "." || name == "..") {
          continue;
        }
        (void)::unlink(JoinPath(path_, name).c_str());
      }
      (void)::closedir(directory);
    }
    (void)::rmdir(path_.c_str());
  }

  std::string path_;
};

class TempFile final {
 public:
  TempFile() {
    char pattern[] = "/tmp/te_tracing_rolling_file_XXXXXX";
    const int fd = ::mkstemp(pattern);
    if (fd >= 0) {
      (void)::close(fd);
      path_ = pattern;
    }
  }

  ~TempFile() {
    if (!path_.empty()) {
      (void)::unlink(path_.c_str());
    }
  }

  TempFile(const TempFile&) = delete;
  TempFile& operator=(const TempFile&) = delete;

  const std::string& path() const noexcept {
    return path_;
  }

 private:
  std::string path_;
};

struct DirectorySnapshot {
  bool ok = false;
  std::size_t count = 0;
  std::size_t total_bytes = 0;
  std::vector<std::string> paths;
};

DirectorySnapshot SnapshotDirectory(
    const std::string& directory_path) {
  DirectorySnapshot snapshot;
  DIR* directory = ::opendir(directory_path.c_str());
  if (directory == nullptr) {
    return snapshot;
  }

  bool ok = true;
  while (struct dirent* entry = ::readdir(directory)) {
    const std::string name(entry->d_name);
    if (name == "." || name == "..") {
      continue;
    }
    const std::string path = JoinPath(directory_path, name);
    struct stat information {};
    if (::lstat(path.c_str(), &information) != 0 ||
        !S_ISREG(information.st_mode) ||
        information.st_size < 0) {
      ok = false;
      break;
    }
    const std::size_t bytes =
        static_cast<std::size_t>(information.st_size);
    if (bytes > static_cast<std::size_t>(-1) -
                    snapshot.total_bytes) {
      ok = false;
      break;
    }
    snapshot.total_bytes += bytes;
    snapshot.paths.push_back(path);
  }
  if (::closedir(directory) != 0) {
    ok = false;
  }
  std::sort(snapshot.paths.begin(), snapshot.paths.end());
  snapshot.count = snapshot.paths.size();
  snapshot.ok = ok;
  return snapshot;
}

bool ReadFile(const std::string& path,
              std::vector<std::uint8_t>& bytes) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return false;
  }
  struct stat information {};
  if (::fstat(fd, &information) != 0 ||
      information.st_size < 0) {
    (void)::close(fd);
    return false;
  }

  bytes.resize(static_cast<std::size_t>(information.st_size));
  std::size_t offset = 0;
  while (offset < bytes.size()) {
    const ssize_t result =
        ::read(fd, bytes.data() + offset,
               bytes.size() - offset);
    if (result > 0) {
      offset += static_cast<std::size_t>(result);
      continue;
    }
    if (result < 0 && errno == EINTR) {
      continue;
    }
    break;
  }
  const bool ok = offset == bytes.size();
  if (::close(fd) != 0) {
    return false;
  }
  return ok;
}

bool CreateEmptyFile(const std::string& path) {
  const int fd =
      ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
             0600);
  if (fd < 0) {
    return false;
  }
  return ::close(fd) == 0;
}

TraceRecord MakeRecord(std::uint64_t sequence) {
  TraceRecord record{};
  record.timestamp_ns = sequence * 101u + 7u;
  record.trace_id =
      sequence ^ UINT64_C(0xA5A5A5A55A5A5A5A);
  record.span_id = sequence * 17u + 3u;
  record.parent_span_id = sequence * 19u + 5u;
  record.arg0 = sequence ^ UINT64_C(0x123456789ABCDEF0);
  record.arg1 = sequence * UINT64_C(0x9E3779B97F4A7C15);
  record.thread_id =
      static_cast<std::uint32_t>(sequence * 31u + 11u);
  record.event_id =
      static_cast<std::uint16_t>(sequence * 13u + 1u);
  record.phase =
      static_cast<std::uint8_t>(sequence % 3u);
  record.module_id =
      static_cast<std::uint8_t>(sequence % 251u);
  record.sequence = sequence;
  return record;
}

bool SameRecordBytes(const std::vector<std::uint8_t>& bytes,
                     std::size_t offset,
                     const TraceRecord& expected) {
  if (offset > bytes.size() ||
      bytes.size() - offset < sizeof(TraceRecord)) {
    return false;
  }
  return std::memcmp(bytes.data() + offset, &expected,
                     sizeof(TraceRecord)) == 0;
}

RollingFileConfig MakeConfig(const std::string& directory) {
  RollingFileConfig config;
  config.directory = directory;
  config.max_segment_bytes = 64;
  config.max_files = 4;
  config.max_total_bytes = 256;
  return config;
}

bool TestFiveSegmentQuotaAndRoundTrip() {
  TempDirectory directory;
  if (!Check(!directory.path().empty(),
             "failed to create quota test directory")) {
    return false;
  }

  RollingFileConfig config = MakeConfig(directory.path());
  RollingFileSink sink(config);
  bool ok = Check(sink.Open(), "failed to open quota sink");
  constexpr std::size_t kRecords = 20;
  for (std::size_t index = 0;
       ok && index < kRecords; ++index) {
    ok = Check(sink.Write(MakeRecord(index),
                          index * 100u),
               "quota test write failed");
  }

  const DirectorySnapshot snapshot =
      SnapshotDirectory(directory.path());
  ok = Check(snapshot.ok, "failed to inspect quota directory") && ok;
  ok = Check(snapshot.count <= config.max_files,
             "retained file count exceeded max_files") &&
       ok;
  ok = Check(snapshot.total_bytes <= config.max_total_bytes,
             "retained bytes exceeded max_total_bytes") &&
       ok;
  ok = Check(snapshot.count == 4 && snapshot.total_bytes == 256,
             "quota test did not retain the expected tail") &&
       ok;
  ok = Check(sink.SegmentCount() == snapshot.count,
             "SegmentCount disagrees with the directory") &&
       ok;
  ok = Check(sink.TotalBytes() == snapshot.total_bytes,
             "TotalBytes disagrees with the directory") &&
       ok;
  ok = Check(sink.WrittenRecords() == kRecords,
             "WrittenRecords did not count every accepted write") &&
       ok;
  ok = Check(sink.DeletedSegments() == 16,
             "DeletedSegments does not match evicted files") &&
       ok;
  ok = Check(sink.ListSegmentFiles() == snapshot.paths,
             "ListSegmentFiles disagrees with the directory") &&
       ok;

  for (std::size_t index = 0U;
       ok && index < snapshot.paths.size(); ++index) {
    struct stat information {};
    ok = Check(::stat(snapshot.paths[index].c_str(),
                      &information) == 0 &&
                   information.st_size == 64 &&
                   (information.st_mode & 0777) == 0600,
               "retained record file has wrong size or permissions") &&
         ok;

    std::vector<std::uint8_t> bytes;
    ok = Check(ReadFile(snapshot.paths[index], bytes),
               "failed to read retained record file") &&
         ok;
    ok = Check(SameRecordBytes(
                   bytes, 0,
                   MakeRecord(16 + index)),
               "retained record did not round-trip as exact bytes") &&
         ok;
  }

  ok = Check(sink.Close(), "quota test close failed") && ok;
  return ok;
}

bool TestTimeWindowRolling() {
  TempDirectory directory;
  if (!Check(!directory.path().empty(),
             "failed to create time-window test directory")) {
    return false;
  }

  RollingFileConfig config = MakeConfig(directory.path());
  config.max_segment_bytes = 512;
  config.max_total_bytes = 2048;
  config.max_segment_age_ns = 100;
  RollingFileSink sink(config);

  bool ok = Check(sink.Open(), "failed to open time-window sink");
  ok = Check(sink.Write(MakeRecord(1), 1000),
             "first time-window write failed") &&
       ok;
  ok = Check(sink.Write(MakeRecord(2), 1099),
             "second time-window write failed") &&
       ok;
  ok = Check(EndsWith(sink.CurrentSegmentPath(), "trace_0001.bin"),
             "time-window rotated prematurely") &&
       ok;
  ok = Check(sink.Write(MakeRecord(3), 1100),
             "rotation-edge write failed") &&
       ok;
  ok = Check(EndsWith(sink.CurrentSegmentPath(), "trace_0002.bin"),
             "time-window did not rotate at the exact age") &&
       ok;

  TraceRecord convenience_record = MakeRecord(4);
  convenience_record.timestamp_ns = 1200;
  ok = Check(sink.Write(convenience_record),
             "convenience write failed") &&
       ok;
  ok = Check(EndsWith(sink.CurrentSegmentPath(), "trace_0003.bin"),
             "convenience overload did not use record.timestamp_ns") &&
       ok;

  const DirectorySnapshot snapshot =
      SnapshotDirectory(directory.path());
  ok = Check(snapshot.ok && snapshot.count == 3 &&
                 snapshot.total_bytes == 256,
             "time-window segment sizes are incorrect") &&
       ok;
  ok = Check(sink.SegmentCount() == 3 &&
                 sink.TotalBytes() == 256 &&
                 sink.WrittenRecords() == 4,
             "time-window diagnostics are incorrect") &&
       ok;
  ok = Check(sink.Close(), "time-window close failed") && ok;
  return ok;
}

bool TestReopenContinuityAndQuota() {
  TempDirectory directory;
  if (!Check(!directory.path().empty(),
             "failed to create reopen test directory")) {
    return false;
  }

  RollingFileConfig config = MakeConfig(directory.path());
  config.max_files = 3;
  config.max_total_bytes = 192;

  bool ok = true;
  {
    RollingFileSink first(config);
    ok = Check(first.Open(), "failed to open first sink") && ok;
    for (std::size_t index = 0; ok && index < 5; ++index) {
      ok = Check(first.Write(MakeRecord(index),
                             index * 100u),
                 "first sink write failed") &&
           ok;
    }
    ok = Check(first.DeletedSegments() == 2,
               "first sink deletion count is incorrect") &&
         ok;
    ok = Check(first.Close(), "first sink close failed") && ok;
  }

  {
    RollingFileSink reopened(config);
    ok = Check(reopened.Open(), "failed to reopen sink") && ok;
    ok = Check(EndsWith(reopened.CurrentSegmentPath(),
                        "trace_0006.bin"),
               "reopen did not continue past the highest index") &&
         ok;
    ok = Check(reopened.SegmentCount() == 3 &&
                   reopened.TotalBytes() == 128 &&
                   reopened.DeletedSegments() == 1,
               "reopen did not enforce file and byte quotas") &&
         ok;
    ok = Check(reopened.Write(MakeRecord(5), 500) &&
                   reopened.Write(MakeRecord(6), 600),
               "reopened sink write failed") &&
         ok;
    ok = Check(EndsWith(reopened.CurrentSegmentPath(),
                        "trace_0007.bin") &&
                   reopened.DeletedSegments() == 2 &&
                   reopened.SegmentCount() == 3 &&
                   reopened.TotalBytes() == 192,
               "continued rolling did not preserve the quotas") &&
         ok;
    ok = Check(reopened.Close(), "reopened sink close failed") &&
         ok;
  }

  const DirectorySnapshot snapshot =
      SnapshotDirectory(directory.path());
  ok = Check(snapshot.ok && snapshot.count == 3,
             "reopen retained the wrong number of files") &&
       ok;
  if (snapshot.paths.size() == 3) {
    ok = Check(EndsWith(snapshot.paths[0], "trace_0005.bin") &&
                   EndsWith(snapshot.paths[1], "trace_0006.bin") &&
                   EndsWith(snapshot.paths[2], "trace_0007.bin"),
               "reopen segment numbering is not monotonic") &&
         ok;
  }
  return ok;
}

bool TestReopenWithFullTotalQuota() {
  TempDirectory directory;
  if (!Check(!directory.path().empty(),
             "failed to create full-quota directory")) {
    return false;
  }

  RollingFileConfig config = MakeConfig(directory.path());
  config.max_segment_bytes = 256;
  config.max_total_bytes = 2 * sizeof(TraceRecord);

  bool ok = true;
  {
    RollingFileSink first(config);
    ok = Check(first.Open(), "failed to open full-quota sink") && ok;
    ok = Check(first.Write(MakeRecord(0)) &&
                   first.Write(MakeRecord(1)),
               "failed to fill full-quota sink") &&
         ok;
    ok = Check(first.Close(), "failed to close full-quota sink") &&
         ok;
  }

  RollingFileSink reopened(config);
  ok = Check(reopened.Open(), "failed to reopen full-quota sink") &&
       ok;
  ok = Check(EndsWith(reopened.CurrentSegmentPath(),
                      "trace_0002.bin"),
             "full-quota reopen created the wrong segment") &&
       ok;
  ok = Check(reopened.Write(MakeRecord(2)),
             "full-quota reopen write failed") &&
       ok;
  ok = Check(EndsWith(reopened.CurrentSegmentPath(),
                      "trace_0002.bin") &&
                 reopened.SegmentCount() == 1 &&
                 reopened.TotalBytes() == sizeof(TraceRecord),
             "full-quota reopen left an empty orphan segment") &&
       ok;
  ok = Check(reopened.Close(), "full-quota reopen close failed") &&
       ok;

  const DirectorySnapshot snapshot =
      SnapshotDirectory(directory.path());
  if (snapshot.count == 1 && snapshot.paths.size() == 1) {
    ok = Check(EndsWith(snapshot.paths.front(),
                        "trace_0002.bin") &&
                   snapshot.total_bytes == sizeof(TraceRecord),
               "full-quota reopen did not replace the oldest segment") &&
         ok;
  } else {
    ok = Check(false, "full-quota reopen retained the wrong files") &&
         ok;
  }
  return ok;
}

bool TestInvalidConfigurations() {
  bool ok = true;
  RollingFileConfig empty_directory;
  RollingFileSink empty_sink(empty_directory);
  ok = Check(!empty_sink.Open(),
             "empty directory was accepted") &&
       ok;

  TempDirectory directory;
  if (!Check(!directory.path().empty(),
             "failed to create invalid-config directory")) {
    return false;
  }

  RollingFileConfig zero_files = MakeConfig(directory.path());
  zero_files.max_files = 0;
  RollingFileSink zero_files_sink(zero_files);
  ok = Check(!zero_files_sink.Open(),
             "zero max_files was accepted") &&
       ok;

  RollingFileConfig small_segment = MakeConfig(directory.path());
  small_segment.max_segment_bytes = sizeof(TraceRecord) - 1;
  RollingFileSink small_segment_sink(small_segment);
  ok = Check(!small_segment_sink.Open(),
             "undersized max_segment_bytes was accepted") &&
       ok;

  RollingFileConfig small_total = MakeConfig(directory.path());
  small_total.max_total_bytes = sizeof(TraceRecord) - 1;
  RollingFileSink small_total_sink(small_total);
  ok = Check(!small_total_sink.Open(),
             "undersized max_total_bytes was accepted") &&
       ok;

  RollingFileConfig slash_prefix = MakeConfig(directory.path());
  slash_prefix.file_prefix = "bad/prefix";
  RollingFileSink slash_prefix_sink(slash_prefix);
  ok = Check(!slash_prefix_sink.Open(),
             "file_prefix containing '/' was accepted") &&
       ok;

  RollingFileConfig slash_suffix = MakeConfig(directory.path());
  slash_suffix.file_suffix = "bad/suffix";
  RollingFileSink slash_suffix_sink(slash_suffix);
  ok = Check(!slash_suffix_sink.Open(),
             "file_suffix containing '/' was accepted") &&
       ok;

  const DirectorySnapshot empty_snapshot =
      SnapshotDirectory(directory.path());
  ok = Check(empty_snapshot.ok && empty_snapshot.count == 0,
             "rejected configurations left files behind") &&
       ok;

  TempFile regular_file;
  if (!Check(!regular_file.path().empty(),
             "failed to create non-directory test path")) {
    return false;
  }
  RollingFileConfig non_directory =
      MakeConfig(regular_file.path());
  RollingFileSink non_directory_sink(non_directory);
  ok = Check(!non_directory_sink.Open(),
             "non-directory path was accepted") &&
       ok;
  return ok;
}

bool TestMalformedSegmentNamesIgnored() {
  TempDirectory directory;
  if (!Check(!directory.path().empty(),
             "failed to create malformed-name directory")) {
    return false;
  }

  bool ok = true;
  for (const char* name :
       {"trace_0000.bin", "trace_00001.bin", "trace_abcd.bin"}) {
    ok = Check(CreateEmptyFile(JoinPath(directory.path(), name)),
               "failed to create malformed segment file") &&
         ok;
  }

  RollingFileSink sink(MakeConfig(directory.path()));
  ok = Check(sink.Open(),
             "failed to open sink with malformed segment names") &&
       ok;
  ok = Check(EndsWith(sink.CurrentSegmentPath(),
                      "trace_0001.bin") &&
                 sink.SegmentCount() == 1 &&
                 sink.TotalBytes() == 0,
             "malformed segment filenames were not ignored") &&
       ok;
  ok = Check(sink.Close(), "malformed-name sink close failed") &&
       ok;
  return ok;
}

bool TestExactRecordBytesAndRotate() {
  TempDirectory directory;
  if (!Check(!directory.path().empty(),
             "failed to create byte round-trip directory")) {
    return false;
  }

  RollingFileConfig config = MakeConfig(directory.path());
  config.max_segment_bytes = 256;
  config.max_total_bytes = 1024;
  config.fsync_on_rotate = true;
  RollingFileSink sink(config);

  std::vector<TraceRecord> records;
  for (std::size_t index = 0; index < 7; ++index) {
    records.push_back(MakeRecord(index));
  }

  bool ok = Check(sink.Open(), "failed to open round-trip sink");
  for (std::size_t index = 0; ok && index < records.size(); ++index) {
    ok = Check(sink.Write(records[index]),
               "round-trip write failed") &&
         ok;
  }
  ok = Check(sink.Flush(), "explicit flush failed") && ok;
  ok = Check(sink.SegmentCount() == 2 &&
                 sink.TotalBytes() == 7 * sizeof(TraceRecord),
             "round-trip rolling sizes are incorrect") &&
       ok;
  ok = Check(sink.Rotate(), "explicit rotate failed") && ok;
  ok = Check(EndsWith(sink.CurrentSegmentPath(),
                      "trace_0003.bin") &&
                 sink.SegmentCount() == 3,
             "explicit rotate did not create the next segment") &&
       ok;
  ok = Check(sink.Close(), "round-trip close failed") && ok;
  ok = Check(sink.Close(), "close was not idempotent") && ok;
  ok = Check(!sink.Flush(), "flush succeeded after close") && ok;
  ok = Check(sink.CurrentSegmentPath().empty(),
             "closed sink still reports an active path") &&
       ok;

  const DirectorySnapshot snapshot =
      SnapshotDirectory(directory.path());
  ok = Check(snapshot.ok && snapshot.count == 3 &&
                 snapshot.total_bytes == 7 * sizeof(TraceRecord),
             "round-trip directory does not contain exact records") &&
       ok;
  std::size_t record_index = 0;
  for (const std::string& path : snapshot.paths) {
    std::vector<std::uint8_t> bytes;
    ok = Check(ReadFile(path, bytes),
               "failed to read round-trip segment") &&
         ok;
    ok = Check(bytes.size() % sizeof(TraceRecord) == 0,
               "round-trip segment has trailing partial bytes") &&
         ok;
    for (std::size_t offset = 0;
         ok && offset < bytes.size();
         offset += sizeof(TraceRecord)) {
      ok = Check(record_index < records.size() &&
                     SameRecordBytes(bytes, offset,
                                     records[record_index]),
                 "round-trip record bytes changed") &&
           ok;
      ++record_index;
    }
  }
  ok = Check(record_index == records.size(),
             "round-trip did not read every record") &&
       ok;
  return ok;
}

bool TestExpandedSegmentNumber() {
  TempDirectory directory;
  if (!Check(!directory.path().empty(),
             "failed to create expanded-index directory")) {
    return false;
  }

  const std::string existing =
      JoinPath(directory.path(), "trace_9999.bin");
  bool ok = Check(CreateEmptyFile(existing),
                  "failed to prepare index 9999");

  RollingFileConfig config = MakeConfig(directory.path());
  config.max_files = 2;
  config.max_total_bytes = 128;
  RollingFileSink sink(config);
  ok = Check(sink.Open(),
             "failed to continue beyond segment 9999") &&
       ok;
  ok = Check(EndsWith(sink.CurrentSegmentPath(),
                      "trace_10000.bin") &&
                 sink.SegmentCount() == 2,
             "segment numbering did not expand past 9999") &&
       ok;
  ok = Check(sink.Write(MakeRecord(0)),
             "write to expanded segment failed") &&
       ok;
  ok = Check(sink.Close(), "expanded segment close failed") &&
       ok;

  const DirectorySnapshot snapshot =
      SnapshotDirectory(directory.path());
  ok = Check(snapshot.ok && snapshot.count == 2,
             "expanded segment retention is incorrect") &&
       ok;
  return ok;
}

bool TestTotalQuotaReservation() {
  TempDirectory directory;
  if (!Check(!directory.path().empty(),
             "failed to create total-quota directory")) {
    return false;
  }

  RollingFileConfig config = MakeConfig(directory.path());
  config.max_segment_bytes = 256;
  config.max_files = 4;
  config.max_total_bytes = 128;
  RollingFileSink sink(config);

  bool ok = Check(sink.Open(), "failed to open total-quota sink");
  for (std::size_t index = 0; ok && index < 10; ++index) {
    ok = Check(sink.Write(MakeRecord(index),
                          index * 100u),
               "total-quota write failed") &&
         ok;
  }
  const DirectorySnapshot snapshot =
      SnapshotDirectory(directory.path());
  ok = Check(snapshot.ok && snapshot.count <= config.max_files &&
                 snapshot.total_bytes <= config.max_total_bytes,
             "a write exceeded the total-byte quota") &&
       ok;
  ok = Check(snapshot.count == 1 && snapshot.total_bytes == 128 &&
                 sink.DeletedSegments() == 4,
             "total-quota reservation retained the wrong files") &&
       ok;
  ok = Check(sink.Close(), "total-quota close failed") && ok;
  return ok;
}

bool TestTemporaryDirectoryCleanup() {
  std::string path;
  {
    TempDirectory directory;
    path = directory.path();
    if (!Check(!path.empty(),
               "failed to create cleanup test directory")) {
      return false;
    }
    RollingFileSink sink(MakeConfig(path));
    if (!Check(sink.Open() && sink.Write(MakeRecord(0)) &&
                   sink.Close(),
               "failed to prepare cleanup test directory")) {
      return false;
    }
  }

  errno = 0;
  return Check(::access(path.c_str(), F_OK) != 0 &&
                   errno == ENOENT,
               "temporary test directory was not removed completely");
}

}  // namespace

int main() {
  bool ok = true;
  ok = TestFiveSegmentQuotaAndRoundTrip() && ok;
  ok = TestTimeWindowRolling() && ok;
  ok = TestReopenContinuityAndQuota() && ok;
  ok = TestReopenWithFullTotalQuota() && ok;
  ok = TestInvalidConfigurations() && ok;
  ok = TestMalformedSegmentNamesIgnored() && ok;
  ok = TestExactRecordBytesAndRotate() && ok;
  ok = TestExpandedSegmentNumber() && ok;
  ok = TestTotalQuotaReservation() && ok;
  ok = TestTemporaryDirectoryCleanup() && ok;
  return ok ? 0 : 1;
}
