#include "mmap_ring_file.h"

#include "te/tracing/types.h"

#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fcntl.h>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

static_assert(__cplusplus == 201703L,
              "F2.2 tests must use C++17");

namespace {

using te::tracing::RingSlot;
using te::tracing::TraceRecord;
using te::tracing::internal::FileHeader;
using te::tracing::internal::MmapRingFile;

bool Check(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "%s\n", message);
  }
  return condition;
}

TraceRecord MakeRecord(std::uint64_t sequence) {
  TraceRecord record{};
  record.timestamp_ns = sequence * 101u + 7u;
  record.trace_id =
      sequence ^ UINT64_C(0x5A5A5A5A0F0F0F0F);
  record.span_id = sequence * 17u + 3u;
  record.parent_span_id = sequence * 19u + 5u;
  record.arg0 = sequence ^ UINT64_C(0x123456789ABCDEF0);
  record.arg1 = sequence * UINT64_C(0x9E3779B97F4A7C15);
  record.thread_id =
      static_cast<std::uint32_t>(sequence * 31u + 11u);
  record.event_id =
      static_cast<std::uint16_t>(sequence * 13u + 1u);
  record.phase = static_cast<std::uint8_t>(sequence % 3u);
  record.module_id = static_cast<std::uint8_t>(sequence % 251u);
  record.sequence = sequence;
  return record;
}

bool Matches(const TraceRecord& actual, std::uint64_t sequence) {
  const TraceRecord expected = MakeRecord(sequence);
  return actual.timestamp_ns == expected.timestamp_ns &&
         actual.trace_id == expected.trace_id &&
         actual.span_id == expected.span_id &&
         actual.parent_span_id == expected.parent_span_id &&
         actual.arg0 == expected.arg0 &&
         actual.arg1 == expected.arg1 &&
         actual.thread_id == expected.thread_id &&
         actual.event_id == expected.event_id &&
         actual.phase == expected.phase &&
         actual.module_id == expected.module_id &&
         actual.sequence == expected.sequence;
}

bool PatchFile(const std::string& path,
               std::uint64_t offset,
               const void* data,
               std::size_t size) {
  const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
  if (fd < 0) {
    return false;
  }
  bool ok = false;
  std::size_t completed = 0;
  const auto* bytes = static_cast<const std::uint8_t*>(data);
  while (completed < size) {
    const ssize_t result =
        ::pwrite(fd,
                 bytes + completed,
                 size - completed,
                 static_cast<off_t>(offset + completed));
    if (result > 0) {
      completed += static_cast<std::size_t>(result);
    } else if (result < 0 && errno == EINTR) {
      continue;
    } else {
      break;
    }
  }
  ok = completed == size;
  ::close(fd);
  return ok;
}

class TempPath final {
 public:
  TempPath() : path_("/tmp/te_tracing_f22_XXXXXX") {
    const int fd = ::mkstemp(path_.data());
    if (fd >= 0) {
      ::close(fd);
      ::unlink(path_.c_str());
    } else {
      path_.clear();
    }
  }

  ~TempPath() {
    if (!path_.empty()) {
      ::unlink(path_.c_str());
    }
  }

  TempPath(const TempPath&) = delete;
  TempPath& operator=(const TempPath&) = delete;

  const std::string& path() const noexcept { return path_; }

 private:
  std::string path_;
};

bool TestForkAndSigkillRecovery() {
  TempPath path;
  if (!Check(!path.path().empty(),
             "temporary path creation failed")) {
    return false;
  }

  constexpr std::uint64_t kCapacity = 256;
  constexpr std::uint64_t kRecordCount = 128;
  auto parent_writer =
      MmapRingFile::CreateOrOpen(path.path(), kCapacity);
  if (!Check(parent_writer != nullptr,
             "parent ring file creation failed")) {
    return false;
  }

  int pipe_fds[2] = {-1, -1};
  if (!Check(::pipe(pipe_fds) == 0, "signal pipe creation failed")) {
    return false;
  }

  parent_writer.reset();
  const pid_t child = ::fork();
  if (child < 0) {
    ::close(pipe_fds[0]);
    ::close(pipe_fds[1]);
    return Check(false, "fork failed");
  }

  if (child == 0) {
    ::close(pipe_fds[0]);
    auto child_writer =
        MmapRingFile::CreateOrOpen(path.path(), kCapacity);
    if (child_writer == nullptr) {
      ::_exit(2);
    }
    for (std::uint64_t sequence = 0;
         sequence < kRecordCount;
         ++sequence) {
      if (!child_writer->Write(MakeRecord(sequence))) {
        ::_exit(3);
      }
    }
    const std::uint8_t ready = 1;
    ssize_t ready_result = 0;
    do {
      ready_result =
          ::write(pipe_fds[1], &ready, sizeof(ready));
    } while (ready_result < 0 && errno == EINTR);
    if (ready_result !=
        static_cast<ssize_t>(sizeof(ready))) {
      ::_exit(4);
    }
    for (;;) {
      ::pause();
    }
  }

  ::close(pipe_fds[1]);
  std::uint8_t ready = 0;
  ssize_t ready_result = 0;
  do {
    ready_result =
        ::read(pipe_fds[0], &ready, sizeof(ready));
  } while (ready_result < 0 && errno == EINTR);
  ::close(pipe_fds[0]);

  const bool signaled = ready_result ==
                            static_cast<ssize_t>(sizeof(ready)) &&
                        ready == 1;
  const bool kill_ok = ::kill(child, SIGKILL) == 0;

  int child_status = 0;
  pid_t wait_result = 0;
  do {
    wait_result = ::waitpid(child, &child_status, 0);
  } while (wait_result < 0 && errno == EINTR);

  bool ok = Check(signaled,
                  "child did not report completed writes") &&
            Check(kill_ok, "failed to send SIGKILL to child") &&
            Check(wait_result == child,
                  "failed to reap the killed child") &&
            Check(WIFSIGNALED(child_status) &&
                      WTERMSIG(child_status) == SIGKILL,
                  "child did not terminate from SIGKILL");

  auto reader = MmapRingFile::OpenReadOnly(path.path());
  if (!Check(reader != nullptr,
             "ring file could not be reopened after SIGKILL")) {
    return false;
  }

  std::vector<TraceRecord> records;
  MmapRingFile::ReadStats stats;
  const std::size_t count =
      reader->ReadLatest(records, &stats);
  ok = Check(count == kRecordCount &&
                 records.size() == kRecordCount &&
                 stats.valid_count == kRecordCount &&
                 stats.total_skipped() == 0 &&
                 stats.skipped_empty == 0 &&
                 stats.skipped_torn == 0 &&
                 stats.skipped_corrupt == 0,
             "SIGKILL recovery lost or skipped committed records") &&
       ok;
  if (records.size() == kRecordCount) {
    for (std::uint64_t sequence = 0;
         sequence < kRecordCount;
         ++sequence) {
      ok = Check(Matches(records[static_cast<std::size_t>(sequence)],
                         sequence),
                 "SIGKILL recovery changed record field data") &&
           ok;
    }
  }
  return ok;
}

bool TestCorruptSlotIsReported() {
  TempPath path;
  if (!Check(!path.path().empty(),
             "temporary path creation failed")) {
    return false;
  }

  constexpr std::uint64_t kCapacity = 4;
  auto writer =
      MmapRingFile::CreateOrOpen(path.path(), kCapacity);
  bool ok = Check(writer != nullptr, "ring file creation failed");
  if (!ok) {
    return false;
  }
  for (std::uint64_t sequence = 0;
       sequence < kCapacity;
       ++sequence) {
    ok = Check(writer->Write(MakeRecord(sequence)),
               "initial ring write failed") &&
         ok;
  }
  writer.reset();
  if (!ok) {
    return false;
  }

  constexpr std::uint64_t kCorruptSlot = 3;
  const int fd = ::open(path.path().c_str(), O_RDWR | O_CLOEXEC);
  std::uint8_t byte = 0;
  bool read_byte = false;
  if (fd >= 0) {
    const std::uint64_t offset =
        sizeof(FileHeader) +
        kCorruptSlot * sizeof(RingSlot) +
        offsetof(RingSlot, record) +
        offsetof(TraceRecord, arg0);
    read_byte =
        ::pread(fd, &byte, sizeof(byte),
                static_cast<off_t>(offset)) ==
        static_cast<ssize_t>(sizeof(byte));
    ::close(fd);
    byte = static_cast<std::uint8_t>(byte ^ 0xFFu);
  }
  const bool patched =
      read_byte &&
      PatchFile(path.path(),
                sizeof(FileHeader) +
                    kCorruptSlot * sizeof(RingSlot) +
                    offsetof(RingSlot, record) +
                    offsetof(TraceRecord, arg0),
                &byte,
                sizeof(byte));
  ok = Check(patched, "failed to corrupt the record payload") && ok;

  auto reader = MmapRingFile::OpenReadOnly(path.path());
  if (!Check(reader != nullptr,
             "corrupt ring file could not be reopened")) {
    return false;
  }
  std::vector<TraceRecord> records;
  MmapRingFile::ReadStats stats;
  ok = Check(reader->ReadLatest(records, &stats) ==
                 kCapacity - 1 &&
             records.size() == kCapacity - 1 &&
             stats.valid_count == kCapacity - 1 &&
             stats.skipped_empty == 0 &&
             stats.skipped_torn == 0 &&
             stats.skipped_corrupt == 1 &&
             stats.total_skipped() == 1,
             "checksum corruption was not classified") &&
       ok;
  if (records.size() == kCapacity - 1) {
    ok = Check(Matches(records[0], 0) &&
                   Matches(records[1], 1) &&
                   Matches(records[2], 2),
               "corrupt record damaged neighboring records") &&
         ok;
  }
  return ok;
}

bool TestOddGenerationIsTorn() {
  TempPath path;
  if (!Check(!path.path().empty(),
             "temporary path creation failed")) {
    return false;
  }

  constexpr std::uint64_t kCapacity = 4;
  auto writer =
      MmapRingFile::CreateOrOpen(path.path(), kCapacity);
  bool ok = Check(writer != nullptr, "ring file creation failed");
  if (!ok) {
    return false;
  }
  for (std::uint64_t sequence = 0;
       sequence < kCapacity;
       ++sequence) {
    ok = Check(writer->Write(MakeRecord(sequence)),
               "initial ring write failed") &&
         ok;
  }
  writer.reset();
  if (!ok) {
    return false;
  }

  constexpr std::uint64_t kTornSlot = 2;
  const std::uint64_t offset =
      sizeof(FileHeader) +
      kTornSlot * sizeof(RingSlot) +
      offsetof(RingSlot, slot_gen);
  std::uint64_t generation = 0;
  const int fd = ::open(path.path().c_str(), O_RDWR | O_CLOEXEC);
  bool read_generation = false;
  if (fd >= 0) {
    read_generation =
        ::pread(fd, &generation, sizeof(generation),
                static_cast<off_t>(offset)) ==
        static_cast<ssize_t>(sizeof(generation));
  }
  if (fd >= 0) {
    ::close(fd);
  }
  generation |= 1u;
  const bool patched =
      read_generation &&
      PatchFile(path.path(), offset, &generation,
                sizeof(generation));
  ok = Check(patched, "failed to force an odd slot generation") &&
       ok;

  auto reader = MmapRingFile::OpenReadOnly(path.path());
  if (!Check(reader != nullptr,
             "torn ring file could not be reopened")) {
    return false;
  }
  std::vector<TraceRecord> records;
  MmapRingFile::ReadStats stats;
  ok = Check(reader->ReadLatest(records, &stats) ==
                 kCapacity - 1 &&
             records.size() == kCapacity - 1 &&
             stats.valid_count == kCapacity - 1 &&
             stats.skipped_empty == 0 &&
             stats.skipped_torn == 1 &&
             stats.skipped_corrupt == 0 &&
             stats.total_skipped() == 1,
             "odd slot generation was not classified as torn") &&
       ok;
  if (records.size() == kCapacity - 1) {
    ok = Check(Matches(records[0], 0) &&
                   Matches(records[1], 1) &&
                   Matches(records[2], 3),
               "torn record damaged neighboring records") &&
         ok;
  }
  return ok;
}

bool TestEmptySlotIsReported() {
  TempPath path;
  if (!Check(!path.path().empty(),
             "temporary path creation failed")) {
    return false;
  }

  constexpr std::uint64_t kCapacity = 4;
  auto writer =
      MmapRingFile::CreateOrOpen(path.path(), kCapacity);
  bool ok = Check(writer != nullptr, "ring file creation failed");
  if (!ok) {
    return false;
  }
  for (std::uint64_t sequence = 0;
       sequence < kCapacity - 1;
       ++sequence) {
    ok = Check(writer->Write(MakeRecord(sequence)),
               "initial ring write failed") &&
         ok;
  }
  writer.reset();
  if (!ok) {
    return false;
  }

  std::uint64_t ahead_index = kCapacity;
  ok = Check(
           PatchFile(path.path(),
                     offsetof(FileHeader, write_index),
                     &ahead_index,
                     sizeof(ahead_index)),
           "failed to create an uncommitted header entry") &&
       ok;

  auto reader = MmapRingFile::OpenReadOnly(path.path());
  if (!Check(reader != nullptr,
             "ring file with an empty tail could not be reopened")) {
    return false;
  }
  std::vector<TraceRecord> records;
  MmapRingFile::ReadStats stats;
  ok = Check(reader->ReadLatest(records, &stats) ==
                 kCapacity - 1 &&
             stats.valid_count == kCapacity - 1 &&
             stats.skipped_empty == 1 &&
             stats.skipped_torn == 0 &&
             stats.skipped_corrupt == 0 &&
             stats.total_skipped() == 1,
             "unwritten slot was not classified as empty") &&
       ok;
  return ok;
}

bool TestBadHeadersAndFileSizes() {
  constexpr std::uint64_t kCapacity = 4;
  constexpr std::uint64_t kExpectedSize =
      sizeof(FileHeader) + kCapacity * sizeof(RingSlot);

  TempPath bad_slot_path;
  if (!Check(!bad_slot_path.path().empty(),
             "temporary path creation failed")) {
    return false;
  }
  auto writer =
      MmapRingFile::CreateOrOpen(bad_slot_path.path(), kCapacity);
  bool ok = Check(writer != nullptr, "ring file creation failed");
  writer.reset();
  if (!ok) {
    return false;
  }

  const std::uint32_t bad_slot_size = 64;
  ok = Check(
           PatchFile(bad_slot_path.path(),
                     offsetof(FileHeader, slot_size),
                     &bad_slot_size,
                     sizeof(bad_slot_size)) &&
               MmapRingFile::OpenReadOnly(
                   bad_slot_path.path()) == nullptr,
           "bad slot_size header was accepted") &&
       ok;

  const std::uint64_t oversized_capacity =
      UINT64_MAX;
  TempPath bad_capacity_path;
  if (!Check(!bad_capacity_path.path().empty(),
             "temporary path creation failed")) {
    return false;
  }
  writer =
      MmapRingFile::CreateOrOpen(bad_capacity_path.path(),
                                 kCapacity);
  ok = Check(writer != nullptr, "ring file creation failed") && ok;
  writer.reset();
  ok = ok &&
       Check(PatchFile(bad_capacity_path.path(),
                       offsetof(FileHeader, capacity),
                       &oversized_capacity,
                       sizeof(oversized_capacity)) &&
                 MmapRingFile::OpenReadOnly(
                     bad_capacity_path.path()) == nullptr,
             "overflowing capacity header was accepted");

  TempPath truncated_path;
  if (!Check(!truncated_path.path().empty(),
             "temporary path creation failed")) {
    return false;
  }
  writer =
      MmapRingFile::CreateOrOpen(truncated_path.path(), kCapacity);
  ok = Check(writer != nullptr, "ring file creation failed") && ok;
  writer.reset();
  const int truncated_fd =
      ::open(truncated_path.path().c_str(),
             O_RDWR | O_CLOEXEC);
  const bool truncated =
      truncated_fd >= 0 &&
      ::ftruncate(truncated_fd,
                  static_cast<off_t>(
                      sizeof(FileHeader) + 64)) == 0;
  if (truncated_fd >= 0) {
    ::close(truncated_fd);
  }
  ok = Check(truncated &&
                 MmapRingFile::OpenReadOnly(
                     truncated_path.path()) == nullptr,
             "post-header truncated file was accepted") &&
       ok;

  TempPath oversized_path;
  if (!Check(!oversized_path.path().empty(),
             "temporary path creation failed")) {
    return false;
  }
  writer =
      MmapRingFile::CreateOrOpen(oversized_path.path(), kCapacity);
  ok = Check(writer != nullptr, "ring file creation failed") && ok;
  writer.reset();
  const int oversized_fd =
      ::open(oversized_path.path().c_str(),
             O_RDWR | O_CLOEXEC);
  const bool oversized =
      oversized_fd >= 0 &&
      ::ftruncate(
          oversized_fd,
          static_cast<off_t>(kExpectedSize + 1u)) == 0;
  if (oversized_fd >= 0) {
    ::close(oversized_fd);
  }
  ok = Check(oversized &&
                 MmapRingFile::OpenReadOnly(
                     oversized_path.path()) == nullptr,
             "oversized ring file was accepted") &&
       ok;
  return ok;
}

bool TestMsyncOptionsAndExplicitSync() {
  TempPath path;
  if (!Check(!path.path().empty(),
             "temporary path creation failed")) {
    return false;
  }

  constexpr std::uint64_t kCapacity = 10;
  constexpr std::uint64_t kRecordCount = 10;
  MmapRingFile::MsyncOptions async_options;
  async_options.mode = MmapRingFile::MsyncMode::kAsync;
  async_options.every_n_writes = 4;
  auto writer = MmapRingFile::CreateOrOpen(
      path.path(), kCapacity, async_options);
  bool ok = Check(writer != nullptr,
                  "async-policy ring file creation failed");
  if (!ok) {
    return false;
  }
  for (std::uint64_t sequence = 0; sequence < 8; ++sequence) {
    ok = Check(writer->Write(MakeRecord(sequence)) &&
                   writer->Sync(true) &&
                   writer->Sync(false),
               "explicit sync failed") &&
         ok;
  }
  writer.reset();

  MmapRingFile::MsyncOptions sync_options;
  sync_options.mode = MmapRingFile::MsyncMode::kSync;
  sync_options.every_n_writes = 2;
  writer = MmapRingFile::CreateOrOpen(
      path.path(), kCapacity, sync_options);
  ok = Check(writer != nullptr,
             "sync-policy ring file could not be reopened") &&
       ok;
  if (writer != nullptr) {
    ok = Check(writer->Write(MakeRecord(8)) &&
                   writer->Write(MakeRecord(9)),
               "sync-policy writes failed") &&
         ok;
  }

  writer.reset();
  auto reader = MmapRingFile::OpenReadOnly(path.path());
  ok = Check(reader != nullptr &&
                 !reader->Sync(true) &&
                 !reader->Sync(false),
             "read-only mapping reported a successful flush") &&
       ok;
  std::vector<TraceRecord> records;
  if (reader != nullptr) {
    ok = Check(reader->ReadLatest(records) == kRecordCount &&
                   records.size() == kRecordCount,
               "msync policy records could not be read back") &&
         ok;
  }
  if (records.size() == kRecordCount) {
    for (std::uint64_t sequence = 0;
         sequence < kRecordCount;
         ++sequence) {
      ok = Check(Matches(
                     records[static_cast<std::size_t>(sequence)],
                     sequence),
                 "msync policy changed a record") &&
           ok;
    }
  }
  return ok;
}

}  // namespace

int main() {
  bool ok = TestForkAndSigkillRecovery();
  ok = TestCorruptSlotIsReported() && ok;
  ok = TestOddGenerationIsTorn() && ok;
  ok = TestEmptySlotIsReported() && ok;
  ok = TestBadHeadersAndFileSizes() && ok;
  ok = TestMsyncOptionsAndExplicitSync() && ok;
  return ok ? 0 : 1;
}
