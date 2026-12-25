#include "support/async_wal_writer.h"

// Verify the support header does not leak <linux/io_uring.h> macros.
#if defined(LINUX_IO_URING_H) || defined(IORING_OP_WRITE) || \
    defined(IORING_OP_FSYNC) || defined(IOSQE_IO_LINK)
#error "async_wal_writer.h must not leak <linux/io_uring.h> macros"
#endif

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#define TE_CHECK(expr)                                                  \
  do {                                                                  \
    if (!(expr)) {                                                      \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__,     \
                   __LINE__, #expr);                                    \
      std::abort();                                                     \
    }                                                                   \
  } while (false)

namespace {

using te::io_uring::AsyncWalWriter;
using te::io_uring::ReadAndVerifyWal;
using te::io_uring::StatusCode;
using te::io_uring::WalChecksum;
using te::io_uring::kWalHeaderSize;

struct ScopedTempPath {
  std::string path;

  ScopedTempPath() {
    char tmpl[] = "/tmp/te_io_uring_async_wal_XXXXXX";
    const int fd = ::mkstemp(tmpl);
    TE_CHECK(fd >= 0);
    ::close(fd);
    path = tmpl;
  }

  ~ScopedTempPath() noexcept {
    if (!path.empty()) {
      ::unlink(path.c_str());
    }
  }

  ScopedTempPath(const ScopedTempPath&) = delete;
  ScopedTempPath& operator=(const ScopedTempPath&) = delete;
};

std::vector<std::uint8_t> MakePayload(std::size_t index) {
  const std::size_t len = 16 + ((index * 7 + 3) % 97);
  std::vector<std::uint8_t> data(len);
  for (std::size_t i = 0; i < len; ++i) {
    data[i] = static_cast<std::uint8_t>(
        (index * 131 + i * 17 + (index >> 8) * 29 + 5) & 0xFFU);
  }
  return data;
}

void VerifyWalFile(const std::string& path, std::size_t expected_count) {
  auto result = ReadAndVerifyWal(path);
  TE_CHECK(result.ok());
  const std::vector<te::io_uring::WalRecord>& records = *result;
  TE_CHECK(records.size() == expected_count);

  std::size_t expected_bytes = 0;
  for (std::size_t i = 0; i < expected_count; ++i) {
    const std::vector<std::uint8_t> expected = MakePayload(i);
    TE_CHECK(records[i].declared_len == expected.size());
    TE_CHECK(records[i].checksum ==
             WalChecksum(expected.data(), expected.size()));
    TE_CHECK(records[i].payload == expected);
    expected_bytes += kWalHeaderSize + expected.size();
  }

  struct stat st {};
  TE_CHECK(::stat(path.c_str(), &st) == 0);
  TE_CHECK(st.st_size == static_cast<off_t>(expected_bytes));
}

void TestAppend10000RecordsBatched() {
  ScopedTempPath temp;
  AsyncWalWriter::Options options;
  options.ring_entries = 64;

  auto opened = AsyncWalWriter::Open(temp.path, options);
  TE_CHECK(opened.ok());
  auto writer = std::move(*opened);

  constexpr std::size_t kRecordCount = 10000;
  constexpr std::size_t kBatchRecords = 250;

  for (std::size_t i = 0; i < kRecordCount; ++i) {
    const std::vector<std::uint8_t> payload = MakePayload(i);
    const std::string_view view(
        reinterpret_cast<const char*>(payload.data()), payload.size());
    TE_CHECK(writer->Append(view).ok());
    if ((i + 1) % kBatchRecords == 0) {
      TE_CHECK(writer->Flush().ok());
    }
  }
  TE_CHECK(writer->PendingBytes() == 0);
  TE_CHECK(writer->Offset() > 0);
  TE_CHECK(writer->stats().write_cqes == kRecordCount / kBatchRecords);
  TE_CHECK(writer->stats().sync_cqes == kRecordCount / kBatchRecords);

  writer.reset();
  VerifyWalFile(temp.path, kRecordCount);
  std::printf("Test1: 10000 batch records verified\n");
}

void TestShortWriteInjection() {
  ScopedTempPath temp;

  const std::vector<std::uint32_t> caps = {7, 13, 100};
  std::size_t cap_index = 0;
  bool last_write_was_short = false;

  AsyncWalWriter::Options options;
  options.hooks.write_result_filter = [&](std::int32_t actual) -> std::int32_t {
    if (actual <= 0) {
      last_write_was_short = false;
      return actual;
    }
    const std::uint32_t cap = caps[cap_index % caps.size()];
    ++cap_index;
    const std::uint32_t requested = static_cast<std::uint32_t>(actual);
    const std::uint32_t simulated = std::min(requested, cap);
    last_write_was_short = simulated < requested;
    return static_cast<std::int32_t>(simulated);
  };
  options.hooks.sync_result_filter = [&](std::int32_t actual) -> std::int32_t {
    if (last_write_was_short) {
      return -ECANCELED;
    }
    return actual;
  };

  auto opened = AsyncWalWriter::Open(temp.path, options);
  TE_CHECK(opened.ok());
  auto writer = std::move(*opened);

  constexpr std::size_t kRecordCount = 200;
  for (std::size_t i = 0; i < kRecordCount; ++i) {
    const std::vector<std::uint8_t> payload = MakePayload(i);
    TE_CHECK(writer->Append(payload.data(), payload.size()).ok());
  }
  TE_CHECK(writer->Flush().ok());

  const AsyncWalWriter::Stats stats = writer->stats();
  std::printf(
      "Test2 short-write injection: attempts=%llu partial=%llu "
      "cancelled=%llu retries=%llu\n",
      static_cast<unsigned long long>(stats.write_cqes),
      static_cast<unsigned long long>(stats.partial_writes),
      static_cast<unsigned long long>(stats.canceled_sync_cqes),
      static_cast<unsigned long long>(stats.transient_retries));
  TE_CHECK(stats.partial_writes > 0);
  TE_CHECK(stats.canceled_sync_cqes == stats.partial_writes);
  TE_CHECK(cap_index >= 3);

  writer.reset();
  VerifyWalFile(temp.path, kRecordCount);
  std::printf("Test2: short-write injection recovered all records\n");
}

void TestMaxWriteChunking() {
  ScopedTempPath temp;

  AsyncWalWriter::Options options;
  options.hooks.max_write_chunk = 23;

  auto opened = AsyncWalWriter::Open(temp.path, options);
  TE_CHECK(opened.ok());
  auto writer = std::move(*opened);

  constexpr std::size_t kRecordCount = 120;
  for (std::size_t i = 0; i < kRecordCount; ++i) {
    const std::vector<std::uint8_t> payload = MakePayload(i);
    TE_CHECK(writer->Append(payload.data(), payload.size()).ok());
  }
  TE_CHECK(writer->Flush().ok());
  TE_CHECK(writer->stats().partial_writes == 0);
  TE_CHECK(writer->stats().write_cqes > kRecordCount);

  writer.reset();
  VerifyWalFile(temp.path, kRecordCount);
  std::printf("Test2b: max_write_chunk chunking verified\n");
}

void TestZeroWriteAndFatalErrors() {
  // res == 0 with remaining bytes must fail immediately (no infinite loop).
  {
    ScopedTempPath temp;
    AsyncWalWriter::Options options;
    options.hooks.write_result_filter = [](std::int32_t actual) -> std::int32_t {
      return actual > 0 ? 0 : actual;
    };

    auto opened = AsyncWalWriter::Open(temp.path, options);
    TE_CHECK(opened.ok());
    auto writer = std::move(*opened);

    const std::vector<std::uint8_t> payload = MakePayload(0);
    TE_CHECK(writer->Append(payload.data(), payload.size()).ok());
    const te::io_uring::Status status = writer->Flush();
    TE_CHECK(!status.ok());
    TE_CHECK(status.code() == StatusCode::kIoError);
    TE_CHECK(writer->stats().write_cqes == 1);
  }

  // Fatal negative write result must return an error cleanly.
  {
    ScopedTempPath temp;
    AsyncWalWriter::Options options;
    options.hooks.write_result_filter = [](std::int32_t actual) -> std::int32_t {
      return actual > 0 ? -EIO : actual;
    };

    auto opened = AsyncWalWriter::Open(temp.path, options);
    TE_CHECK(opened.ok());
    auto writer = std::move(*opened);

    const std::vector<std::uint8_t> payload = MakePayload(1);
    TE_CHECK(writer->Append(payload.data(), payload.size()).ok());
    const te::io_uring::Status status = writer->Flush();
    TE_CHECK(!status.ok());
    TE_CHECK(status.code() == StatusCode::kIoError);
    TE_CHECK(status.sys_errno() == EIO);
    TE_CHECK(writer->stats().write_cqes == 1);
  }

  // Transient -EAGAIN must retry cleanly and succeed.
  {
    ScopedTempPath temp;
    bool inject_once = true;
    AsyncWalWriter::Options options;
    options.hooks.write_result_filter = [&](std::int32_t actual) -> std::int32_t {
      if (actual > 0 && inject_once) {
        inject_once = false;
        return -EAGAIN;
      }
      return actual;
    };

    auto opened = AsyncWalWriter::Open(temp.path, options);
    TE_CHECK(opened.ok());
    auto writer = std::move(*opened);

    const std::vector<std::uint8_t> payload = MakePayload(0);
    TE_CHECK(writer->Append(payload.data(), payload.size()).ok());
    TE_CHECK(writer->Flush().ok());
    TE_CHECK(writer->stats().transient_retries == 1);
    TE_CHECK(writer->stats().write_cqes == 2);

    writer.reset();
    VerifyWalFile(temp.path, 1);
  }
  std::printf("Test3: zero/fatal/transient error handling verified\n");
}

void WriteRawFile(const std::string& path,
                  const std::vector<std::uint8_t>& bytes) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  TE_CHECK(static_cast<bool>(out));
  if (!bytes.empty()) {
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
  }
  TE_CHECK(static_cast<bool>(out));
}

void TestWriteResultExceedingRequested() {
  ScopedTempPath temp;
  AsyncWalWriter::Options options;
  options.hooks.write_result_filter = [](std::int32_t actual) -> std::int32_t {
    return actual > 0 ? actual + 1 : actual;
  };

  auto opened = AsyncWalWriter::Open(temp.path, options);
  TE_CHECK(opened.ok());
  auto writer = std::move(*opened);

  const std::vector<std::uint8_t> payload = MakePayload(0);
  TE_CHECK(writer->Append(payload.data(), payload.size()).ok());
  const te::io_uring::Status status = writer->Flush();
  TE_CHECK(!status.ok());
  TE_CHECK(status.code() == StatusCode::kIoError);
  TE_CHECK(writer->stats().write_cqes == 1);
  std::printf("Test4: write_res > expected rejected\n");
}

void TestFatalSyncNeedsSyncRetry() {
  ScopedTempPath temp;
  bool fail_once = true;
  AsyncWalWriter::Options options;
  options.hooks.sync_result_filter = [&](std::int32_t actual) -> std::int32_t {
    if (fail_once && actual == 0) {
      fail_once = false;
      return -EIO;
    }
    return actual;
  };

  auto opened = AsyncWalWriter::Open(temp.path, options);
  TE_CHECK(opened.ok());
  auto writer = std::move(*opened);

  const std::vector<std::uint8_t> payload = MakePayload(0);
  const std::size_t expected_len = kWalHeaderSize + payload.size();
  TE_CHECK(writer->Append(payload.data(), payload.size()).ok());
  const te::io_uring::Status status = writer->Flush();
  TE_CHECK(!status.ok());
  TE_CHECK(status.code() == StatusCode::kIoError);
  TE_CHECK(status.sys_errno() == EIO);
  TE_CHECK(writer->needs_sync());
  TE_CHECK(writer->PendingBytes() == 0);
  TE_CHECK(writer->Offset() == expected_len);

  TE_CHECK(writer->Flush().ok());
  TE_CHECK(!writer->needs_sync());
  TE_CHECK(writer->stats().sync_cqes == 2);

  writer.reset();
  VerifyWalFile(temp.path, 1);
  std::printf("Test5: fatal fdatasync retried via needs_sync\n");
}

void TestReadAndVerifyWalErrors() {
  // Truncated header.
  {
    ScopedTempPath temp;
    WriteRawFile(temp.path, {0x01, 0x02, 0x03, 0x04});
    auto result = ReadAndVerifyWal(temp.path);
    TE_CHECK(!result.ok());
    TE_CHECK(result.status().code() == StatusCode::kIoError);
  }
  // Truncated payload.
  {
    ScopedTempPath temp;
    std::vector<std::uint8_t> bytes(kWalHeaderSize, 0);
    bytes[0] = 16;
    WriteRawFile(temp.path, bytes);
    auto result = ReadAndVerifyWal(temp.path);
    TE_CHECK(!result.ok());
    TE_CHECK(result.status().code() == StatusCode::kIoError);
  }
  // Checksum mismatch.
  {
    ScopedTempPath temp;
    std::vector<std::uint8_t> bytes(kWalHeaderSize + 4, 0);
    bytes[0] = 4;
    bytes[kWalHeaderSize + 0] = 0xAA;
    bytes[kWalHeaderSize + 1] = 0xBB;
    bytes[kWalHeaderSize + 2] = 0xCC;
    bytes[kWalHeaderSize + 3] = 0xDD;
    WriteRawFile(temp.path, bytes);
    auto result = ReadAndVerifyWal(temp.path);
    TE_CHECK(!result.ok());
    TE_CHECK(result.status().code() == StatusCode::kIoError);
  }
  std::printf("Test6: ReadAndVerifyWal corrupt inputs rejected\n");
}

void TestEmptyFlush() {
  ScopedTempPath temp;
  auto opened = AsyncWalWriter::Open(temp.path);
  TE_CHECK(opened.ok());
  auto writer = std::move(*opened);

  TE_CHECK(!writer->needs_sync());
  TE_CHECK(writer->Flush().ok());
  TE_CHECK(writer->PendingBytes() == 0);
  TE_CHECK(writer->Offset() == 0);
  TE_CHECK(!writer->needs_sync());
  std::printf("Test7: empty flush ok\n");
}

}  // namespace

int main() {
  TestAppend10000RecordsBatched();
  TestShortWriteInjection();
  TestMaxWriteChunking();
  TestZeroWriteAndFatalErrors();
  TestWriteResultExceedingRequested();
  TestFatalSyncNeedsSyncRetry();
  TestReadAndVerifyWalErrors();
  TestEmptyFlush();
  std::printf("te_io_uring_async_wal_writer_test PASSED\n");
  return 0;
}
