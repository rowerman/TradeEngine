#include "mmap_ring_file.h"

#include "te/tracing/types.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <fcntl.h>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

static_assert(__cplusplus == 201703L, "F2.1 tests must use C++17");
static_assert(sizeof(te::tracing::internal::FileHeader) == 4096,
              "FileHeader size contract changed");
static_assert(alignof(te::tracing::internal::FileHeader) == 4096,
              "FileHeader alignment contract changed");
static_assert(te::tracing::internal::kRingSlotPayloadOffset == 8,
              "RingSlot payload offset contract changed");
static_assert(te::tracing::internal::kRingSlotPayloadBytes == 120,
              "RingSlot payload size contract changed");
static_assert(te::tracing::internal::kRingSlotPayloadWords == 15,
              "RingSlot payload word count contract changed");
static_assert((offsetof(te::tracing::RingSlot, checksum) %
               alignof(std::uint64_t)) == 0,
              "RingSlot payload alignment contract changed");

namespace {

using te::tracing::RingSlot;
using te::tracing::TraceRecord;
using te::tracing::internal::Crc32c;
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

bool Matches(const TraceRecord& actual,
             std::uint64_t expected_sequence) {
  const TraceRecord expected = MakeRecord(expected_sequence);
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

bool IsSelfConsistent(const TraceRecord& record) {
  return Matches(record, record.sequence);
}

bool PatchFile(const std::string& path,
               off_t offset,
               const void* data,
               std::size_t size) {
  const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
  if (fd < 0) {
    return false;
  }
  const bool ok =
      ::pwrite(fd, data, size, offset) ==
      static_cast<ssize_t>(size);
  ::close(fd);
  return ok;
}

class TempPath final {
 public:
  TempPath() : path_("/tmp/te_tracing_mmap_ring_XXXXXX") {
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

  const std::string& path() const noexcept {
    return path_;
  }

 private:
  std::string path_;
};

bool TestOpenErrors() {
  bool ok = Check(!MmapRingFile::CreateOrOpen("", 8),
                  "empty path was accepted");
  TempPath path;
  ok = Check(!path.path().empty(), "temporary path creation failed") && ok;
  if (!path.path().empty()) {
    ok = Check(!MmapRingFile::CreateOrOpen(path.path(), 0),
               "zero capacity was accepted") &&
         ok;
  }

  TempPath truncated;
  if (truncated.path().empty()) {
    return false;
  }
  const int fd = ::open(truncated.path().c_str(),
                        O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
                        0600);
  bool prepared = false;
  if (fd >= 0) {
    prepared = ::ftruncate(fd, 64) == 0;
    ::close(fd);
  }
  ok = Check(prepared, "failed to prepare truncated ring file") && ok;
  if (prepared) {
    ok = Check(!MmapRingFile::OpenReadOnly(truncated.path()),
               "truncated ring file was accepted") &&
         ok;
  }
  return ok;
}

bool TestHeaderErrorsAndReopen() {
  TempPath path;
  if (!Check(!path.path().empty(), "temporary path creation failed")) {
    return false;
  }

  constexpr std::uint64_t kCapacity = 4;
  auto writer = MmapRingFile::CreateOrOpen(path.path(), kCapacity);
  bool ok = Check(writer != nullptr, "ring file creation failed");
  if (ok) {
    ok = Check(writer->Write(MakeRecord(0)),
               "initial ring file write failed") &&
         ok;
    writer.reset();
  }
  if (!ok) {
    return false;
  }

  const std::uint8_t valid_magic =
      te::tracing::internal::kMmapFileMagic[0];
  std::uint8_t bad_magic = static_cast<std::uint8_t>(valid_magic ^ 0xFFu);
  ok = Check(
           PatchFile(path.path(),
                     static_cast<off_t>(offsetof(FileHeader, magic)),
                     &bad_magic, sizeof(bad_magic)) &&
               !MmapRingFile::OpenReadOnly(path.path()),
           "ring file with bad magic was accepted") &&
       ok;
  ok = Check(
           PatchFile(path.path(),
                     static_cast<off_t>(offsetof(FileHeader, magic)),
                     &valid_magic, sizeof(valid_magic)) &&
               MmapRingFile::OpenReadOnly(path.path()) != nullptr,
           "restored ring file could not be opened") &&
       ok;

  constexpr std::uint32_t bad_version =
      te::tracing::internal::kMmapFileVersion + 1u;
  ok = Check(
           PatchFile(path.path(),
                     static_cast<off_t>(offsetof(FileHeader, version)),
                     &bad_version, sizeof(bad_version)) &&
               !MmapRingFile::OpenReadOnly(path.path()),
           "ring file with bad version was accepted") &&
       ok;
  ok = Check(
           PatchFile(path.path(),
                     static_cast<off_t>(offsetof(FileHeader, version)),
                     &te::tracing::internal::kMmapFileVersion,
                     sizeof(te::tracing::internal::kMmapFileVersion)) &&
               !MmapRingFile::CreateOrOpen(path.path(), kCapacity + 1u),
           "ring file with mismatched capacity was accepted") &&
       ok;

  writer = MmapRingFile::CreateOrOpen(path.path(), kCapacity);
  ok = Check(writer != nullptr &&
                 writer->WriteIndex() == 1 &&
                 writer->Write(MakeRecord(1)),
             "reopened ring file could not continue appending") &&
       ok;
  writer.reset();

  auto reader = MmapRingFile::OpenReadOnly(path.path());
  std::vector<TraceRecord> records;
  ok = Check(reader != nullptr &&
                 reader->ReadLatest(records) == 2 &&
                 records.size() == 2 &&
                 Matches(records[0], 0) &&
                 Matches(records[1], 1),
             "records appended after reopen were not retained") &&
       ok;
  return ok;
}

bool TestRoundTripAndCorruption() {
  TempPath path;
  if (!Check(!path.path().empty(), "temporary path creation failed")) {
    return false;
  }

  constexpr std::uint64_t kCapacity = 8;
  constexpr std::uint64_t kRecordCount = 20;
  auto writer = MmapRingFile::CreateOrOpen(path.path(), kCapacity);
  bool ok = Check(writer != nullptr, "ring file creation failed");
  if (!ok) {
    return false;
  }
  ok = Check(writer->Capacity() == kCapacity &&
                 writer->WriteIndex() == 0 &&
                 writer->Path() == path.path(),
             "new ring file metadata is incorrect") &&
       ok;

  for (std::uint64_t sequence = 0;
       sequence < kRecordCount;
       ++sequence) {
    ok = Check(writer->Write(MakeRecord(sequence)),
               "ring file write failed") &&
         ok;
  }
  writer.reset();

  auto reader = MmapRingFile::OpenReadOnly(path.path());
  ok = Check(reader != nullptr, "read-only ring file reopen failed") &&
       ok;
  if (!ok) {
    return false;
  }
  ok = Check(reader->WriteIndex() == kRecordCount &&
                 reader->Capacity() == kCapacity,
             "reopened ring metadata is incorrect") &&
       ok;

  std::vector<TraceRecord> records;
  ok = Check(reader->ReadLatest(records) == kCapacity &&
                 records.size() == kCapacity,
             "latest ring read returned the wrong record count") &&
       ok;
  const std::uint64_t first_retained = kRecordCount - kCapacity;
  if (records.size() == kCapacity) {
    for (std::size_t index = 0; index < records.size(); ++index) {
      ok = Check(Matches(records[index],
                         first_retained + index),
                 "latest ring read changed record fields or order") &&
           ok;
    }
  }

  constexpr std::uint64_t kCorruptSlot = (kRecordCount - 1) % kCapacity;
  reader.reset();
  const std::uint64_t byte_offset =
      sizeof(FileHeader) +
      kCorruptSlot * sizeof(RingSlot) +
      offsetof(RingSlot, record) +
      offsetof(TraceRecord, arg0);
  const int fd = ::open(path.path().c_str(),
                        O_RDWR | O_CLOEXEC);
  bool corrupted = false;
  if (fd >= 0) {
    std::uint8_t byte = 0;
    const auto position = static_cast<off_t>(byte_offset);
    if (::pread(fd, &byte, sizeof(byte), position) ==
        static_cast<ssize_t>(sizeof(byte))) {
      byte = static_cast<std::uint8_t>(byte ^ 0xFFu);
      corrupted =
          ::pwrite(fd, &byte, sizeof(byte), position) ==
          static_cast<ssize_t>(sizeof(byte));
    }
    ::close(fd);
  }
  ok = Check(corrupted, "failed to corrupt the test slot") && ok;

  auto corrupt_reader = MmapRingFile::OpenReadOnly(path.path());
  ok = Check(corrupt_reader != nullptr,
             "corrupt ring file could not be reopened") &&
       ok;
  if (ok) {
    records.clear();
    ok = Check(corrupt_reader->ReadLatest(records) ==
                   kCapacity - 1,
               "checksum-invalid slot was not skipped") &&
         ok;
    TraceRecord ignored{};
    ok = Check(!corrupt_reader->ReadSlot(kCorruptSlot, ignored),
               "checksum-invalid direct slot read succeeded") &&
         ok;
    if (!records.empty()) {
      ok = Check(Matches(records.front(), first_retained) &&
                     Matches(records.back(), kRecordCount - 2),
                 "records around a corrupt slot lost order") &&
           ok;
    }
  }
  return ok;
}

bool Crc32cCheck() {
  constexpr char kCheckValue[] = "123456789";
  return Check(Crc32c(
                   reinterpret_cast<const std::uint8_t*>(
                       kCheckValue),
                   sizeof(kCheckValue) - 1) == 0xE3069283u,
               "CRC-32C check value is incorrect");
}

bool TestConcurrentStress() {
  TempPath path;
  if (!Check(!path.path().empty(), "temporary path creation failed")) {
    return false;
  }

  constexpr std::uint64_t kCapacity = 32;
  constexpr std::uint64_t kWriteCount = 75000;
  auto writer = MmapRingFile::CreateOrOpen(path.path(), kCapacity);
  auto reader = MmapRingFile::OpenReadOnly(path.path());
  if (!Check(writer != nullptr && reader != nullptr,
             "concurrent ring mappings could not be opened")) {
    return false;
  }

  std::atomic<bool> ready{false};
  std::atomic<bool> go{false};
  std::atomic<bool> stop{false};
  std::atomic<bool> valid{true};
  std::uint64_t reader_iterations = 0;

  std::thread reader_thread([&] {
    std::vector<TraceRecord> records;
    records.reserve(static_cast<std::size_t>(kCapacity));
    ready.store(true, std::memory_order_release);
    while (!go.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }

    while (!stop.load(std::memory_order_acquire)) {
      reader->ReadLatest(records);
      if (records.size() > kCapacity) {
        valid.store(false, std::memory_order_relaxed);
      }
      for (const TraceRecord& record : records) {
        if (!IsSelfConsistent(record)) {
          valid.store(false, std::memory_order_relaxed);
        }
      }

      TraceRecord direct{};
      if (reader->ReadSlot(reader_iterations % kCapacity, direct) &&
          !IsSelfConsistent(direct)) {
        valid.store(false, std::memory_order_relaxed);
      }
      ++reader_iterations;
    }
  });

  while (!ready.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  go.store(true, std::memory_order_release);

  bool writer_ok = true;
  for (std::uint64_t sequence = 0;
       sequence < kWriteCount;
       ++sequence) {
    writer_ok = writer->Write(MakeRecord(sequence)) && writer_ok;
    if ((sequence & 1023u) == 0) {
      std::this_thread::yield();
    }
  }
  stop.store(true, std::memory_order_release);
  reader_thread.join();

  return Check(writer_ok, "concurrent writer failed") &&
         Check(reader_iterations > 0,
               "concurrent reader made no progress") &&
         Check(valid.load(std::memory_order_relaxed),
               "concurrent reader observed a torn record");
}

}  // namespace

int main() {
  bool ok = Crc32cCheck();
  ok = TestOpenErrors() && ok;
  ok = TestHeaderErrorsAndReopen() && ok;
  ok = TestRoundTripAndCorruption() && ok;
  ok = TestConcurrentStress() && ok;
  return ok ? 0 : 1;
}
