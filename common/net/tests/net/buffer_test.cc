#include "te/net/buffer.h"
#include "te/net/sockets_ops.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <type_traits>
#include <unistd.h>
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

template <typename Fn>
bool ThrowsOutOfRange(Fn&& fn) {
  try {
    fn();
  } catch (const std::out_of_range&) {
    return true;
  } catch (...) {
    return false;
  }
  return false;
}

template <typename Fn>
bool ThrowsLengthError(Fn&& fn) {
  try {
    fn();
  } catch (const std::length_error&) {
    return true;
  } catch (...) {
    return false;
  }
  return false;
}

static_assert(std::is_copy_constructible_v<te::net::Buffer>);
static_assert(std::is_copy_assignable_v<te::net::Buffer>);

void TestAppendRetrieveSwapAndUnwrite() {
  using te::net::Buffer;

  Buffer buf;
  CHECK(buf.ReadableBytes() == 0);
  CHECK(buf.WritableBytes() == Buffer::kInitialSize);
  CHECK(buf.PrependableBytes() == Buffer::kCheapPrepend);
  CHECK(buf.InternalCapacity() >= Buffer::kCheapPrepend + Buffer::kInitialSize);

  const std::string str(200, 'x');
  buf.Append(str);
  CHECK(buf.ReadableBytes() == 200);
  CHECK(buf.WritableBytes() == Buffer::kInitialSize - 200);
  CHECK(buf.PrependableBytes() == Buffer::kCheapPrepend);
  CHECK(buf.ToStringView() == str);

  // Null pointer with zero length must be a safe no-op.
  buf.Append(static_cast<const char*>(nullptr), 0);
  buf.Append(static_cast<const void*>(nullptr), 0);
  buf.Append(std::string_view());
  CHECK(buf.ReadableBytes() == 200);

  const std::string part = buf.RetrieveAsString(50);
  CHECK(part == std::string(50, 'x'));
  CHECK(buf.ReadableBytes() == 150);
  CHECK(buf.WritableBytes() == Buffer::kInitialSize - 200);
  CHECK(buf.PrependableBytes() == Buffer::kCheapPrepend + 50);

  buf.Append(str);
  CHECK(buf.ReadableBytes() == 350);
  CHECK(buf.WritableBytes() == Buffer::kInitialSize - 400);
  CHECK(buf.PrependableBytes() == Buffer::kCheapPrepend + 50);

  // RetrieveUntil valid and out-of-range.
  const char* mid = buf.Peek() + 10;
  buf.RetrieveUntil(mid);
  CHECK(buf.ReadableBytes() == 340);
  CHECK(ThrowsOutOfRange([&]() { buf.RetrieveUntil(buf.Peek() - 1); }));
  CHECK(ThrowsOutOfRange([&]() { buf.RetrieveUntil(buf.BeginWrite() + 1); }));

  // Unwrite & HasWritten.
  buf.Unwrite(40);
  CHECK(buf.ReadableBytes() == 300);
  CHECK(ThrowsOutOfRange([&]() { buf.Unwrite(301); }));
  CHECK(ThrowsOutOfRange([&]() { buf.HasWritten(buf.WritableBytes() + 1); }));

  // Retrieve larger than readable resets safely to empty.
  buf.Retrieve(10000);
  CHECK(buf.ReadableBytes() == 0);
  CHECK(buf.WritableBytes() == Buffer::kInitialSize);
  CHECK(buf.PrependableBytes() == Buffer::kCheapPrepend);

  buf.Append("hello world", 11);
  CHECK(buf.RetrieveAllAsString() == "hello world");
  CHECK(buf.ReadableBytes() == 0);
  CHECK(buf.PrependableBytes() == Buffer::kCheapPrepend);

  // RetrieveAsString clamping.
  buf.Append(std::string_view("abc"));
  CHECK(buf.RetrieveAsString(100) == "abc");
  CHECK(buf.ReadableBytes() == 0);

  // Swap & const BeginWrite.
  Buffer a;
  Buffer b;
  a.Append(std::string_view("alpha"));
  b.Append(std::string_view("beta-longer"));
  const Buffer& ca = a;
  CHECK(ca.BeginWrite() == ca.Peek() + ca.ReadableBytes());
  a.Swap(b);
  CHECK(a.ToStringView() == "beta-longer");
  CHECK(b.ToStringView() == "alpha");
  CHECK(a.RetrieveAllAsString() == "beta-longer");
  CHECK(b.RetrieveAllAsString() == "alpha");
}

void TestFindCRLFAndFindEOL() {
  using te::net::Buffer;

  Buffer buf;
  CHECK(buf.FindCRLF() == nullptr);
  CHECK(buf.FindEOL() == nullptr);

  buf.Append(std::string_view("GET /index.html HTTP/1.1\r\nHost: x\r\n\nend"));
  const char* crlf1 = buf.FindCRLF();
  CHECK(crlf1 != nullptr);
  CHECK(std::string_view(buf.Peek(), static_cast<size_t>(crlf1 - buf.Peek())) ==
        "GET /index.html HTTP/1.1");

  const char* crlf2 = buf.FindCRLF(crlf1 + 2);
  CHECK(crlf2 != nullptr);
  CHECK(std::string_view(crlf1 + 2, static_cast<size_t>(crlf2 - (crlf1 + 2))) ==
        "Host: x");
  CHECK(buf.FindCRLF(crlf2 + 2) == nullptr);
  CHECK(buf.FindCRLF(buf.Peek() - 1) == nullptr);
  CHECK(buf.FindCRLF(buf.BeginWrite() + 1) == nullptr);
  CHECK(buf.FindCRLF(buf.BeginWrite()) == nullptr);

  const char* eol1 = buf.FindEOL();
  CHECK(eol1 == crlf1 + 1);
  const char* eol2 = buf.FindEOL(eol1 + 1);
  CHECK(eol2 == crlf2 + 1);
  const char* eol3 = buf.FindEOL(eol2 + 1);
  CHECK(eol3 == crlf2 + 2);
  CHECK(buf.FindEOL(eol3 + 1) == nullptr);
  CHECK(buf.FindEOL(buf.Peek() - 1) == nullptr);
  CHECK(buf.FindEOL(buf.BeginWrite()) == nullptr);
  CHECK(buf.FindEOL(buf.BeginWrite() + 1) == nullptr);

  // RetrieveUntil with FindCRLF.
  buf.RetrieveUntil(crlf1 + 2);
  CHECK(buf.FindCRLF() == crlf2);
  buf.RetrieveAll();
  CHECK(buf.FindCRLF() == nullptr);
  CHECK(buf.FindEOL() == nullptr);
}

void TestEndianIntegerRoundTrips() {
  using te::net::Buffer;

  Buffer buf;

  const int8_t i8_vals[] = {0, 1, -1, std::numeric_limits<int8_t>::min(),
                            std::numeric_limits<int8_t>::max()};
  const int16_t i16_vals[] = {0, 1, -1, 0x1234,
                              std::numeric_limits<int16_t>::min(),
                              std::numeric_limits<int16_t>::max()};
  const int32_t i32_vals[] = {0, 1, -1, 0x12345678,
                              std::numeric_limits<int32_t>::min(),
                              std::numeric_limits<int32_t>::max()};
  const int64_t i64_vals[] = {0,
                              1,
                              -1,
                              int64_t{0x0102030405060708LL},
                              std::numeric_limits<int64_t>::min(),
                              std::numeric_limits<int64_t>::max()};

  // Verify big-endian wire encoding directly on raw bytes.
  buf.AppendInt16(int16_t{0x1234});
  buf.AppendInt32(int32_t{0x01020304});
  buf.AppendInt64(int64_t{0x0102030405060708LL});
  CHECK(static_cast<uint8_t>(buf.Peek()[0]) == 0x12);
  CHECK(static_cast<uint8_t>(buf.Peek()[1]) == 0x34);
  CHECK(buf.PeekInt16() == int16_t{0x1234});
  CHECK(buf.ReadInt16() == int16_t{0x1234});

  CHECK(static_cast<uint8_t>(buf.Peek()[0]) == 0x01);
  CHECK(static_cast<uint8_t>(buf.Peek()[1]) == 0x02);
  CHECK(static_cast<uint8_t>(buf.Peek()[2]) == 0x03);
  CHECK(static_cast<uint8_t>(buf.Peek()[3]) == 0x04);
  CHECK(buf.PeekInt32() == int32_t{0x01020304});
  CHECK(buf.ReadInt32() == int32_t{0x01020304});

  for (int i = 0; i < 8; ++i) {
    CHECK(static_cast<uint8_t>(buf.Peek()[i]) == static_cast<uint8_t>(i + 1));
  }
  CHECK(buf.PeekInt64() == int64_t{0x0102030405060708LL});
  CHECK(buf.ReadInt64() == int64_t{0x0102030405060708LL});
  CHECK(buf.ReadableBytes() == 0);

  // Empty-buffer Peek/Read throws out_of_range.
  CHECK(ThrowsOutOfRange([&]() { (void)buf.PeekInt8(); }));
  CHECK(ThrowsOutOfRange([&]() { (void)buf.PeekInt16(); }));
  CHECK(ThrowsOutOfRange([&]() { (void)buf.PeekInt32(); }));
  CHECK(ThrowsOutOfRange([&]() { (void)buf.PeekInt64(); }));
  CHECK(ThrowsOutOfRange([&]() { (void)buf.ReadInt8(); }));
  CHECK(ThrowsOutOfRange([&]() { (void)buf.ReadInt16(); }));
  CHECK(ThrowsOutOfRange([&]() { (void)buf.ReadInt32(); }));
  CHECK(ThrowsOutOfRange([&]() { (void)buf.ReadInt64(); }));

  // Partial-integer PeekInt32/ReadInt32 rejection with 1..3 bytes readable.
  for (size_t n = 1; n <= 3; ++n) {
    buf.RetrieveAll();
    buf.Append(std::string(n, 'p'));
    CHECK(buf.ReadableBytes() == n);
    CHECK(ThrowsOutOfRange([&]() { (void)buf.PeekInt32(); }));
    CHECK(ThrowsOutOfRange([&]() { (void)buf.ReadInt32(); }));
    CHECK(buf.ReadableBytes() == n);
  }
  buf.RetrieveAll();

  // Append / Peek / Read round-trips including extremes.
  for (const int8_t v : i8_vals) {
    buf.AppendInt8(v);
    CHECK(buf.PeekInt8() == v);
    CHECK(buf.ReadInt8() == v);
  }
  for (const int16_t v : i16_vals) {
    buf.AppendInt16(v);
    CHECK(buf.PeekInt16() == v);
    CHECK(buf.ReadInt16() == v);
  }
  for (const int32_t v : i32_vals) {
    buf.AppendInt32(v);
    CHECK(buf.PeekInt32() == v);
    CHECK(buf.ReadInt32() == v);
  }
  for (const int64_t v : i64_vals) {
    buf.AppendInt64(v);
    CHECK(buf.PeekInt64() == v);
    CHECK(buf.ReadInt64() == v);
  }

  // PrependInt* round-trips and wire endianness.
  buf.RetrieveAll();
  buf.Append(std::string_view("payload"));
  buf.PrependInt8(std::numeric_limits<int8_t>::min());
  buf.PrependInt16(int16_t{-12345});
  buf.PrependInt32(std::numeric_limits<int32_t>::min());
  CHECK(buf.PrependableBytes() == Buffer::kCheapPrepend - 7);
  CHECK(buf.ReadInt32() == std::numeric_limits<int32_t>::min());
  CHECK(buf.ReadInt16() == int16_t{-12345});
  CHECK(buf.ReadInt8() == std::numeric_limits<int8_t>::min());
  CHECK(buf.RetrieveAllAsString() == "payload");

  for (const int64_t v : i64_vals) {
    buf.RetrieveAll();
    buf.PrependInt64(v);
    CHECK(buf.PrependableBytes() == 0);
    CHECK(buf.PeekInt64() == v);
    CHECK(buf.ReadInt64() == v);
  }
  for (const int32_t v : i32_vals) {
    buf.RetrieveAll();
    buf.PrependInt32(v);
    CHECK(buf.ReadInt32() == v);
  }
  for (const int16_t v : i16_vals) {
    buf.RetrieveAll();
    buf.PrependInt16(v);
    CHECK(buf.ReadInt16() == v);
  }
  for (const int8_t v : i8_vals) {
    buf.RetrieveAll();
    buf.PrependInt8(v);
    CHECK(buf.ReadInt8() == v);
  }
}

void TestCompactionGrowthPrependAndShrink() {
  using te::net::Buffer;

  // Test internal compaction (MakeSpace moves bytes without growing capacity).
  Buffer buf;
  const size_t initial_cap = buf.InternalCapacity();
  buf.Append(std::string(800, 'a'));
  buf.Retrieve(600);
  CHECK(buf.ReadableBytes() == 200);
  CHECK(buf.WritableBytes() == Buffer::kInitialSize - 800);
  CHECK(buf.PrependableBytes() == Buffer::kCheapPrepend + 600);

  // Append 700 bytes: writable (224) < 700, but writable + prependable - 8 = 824 >= 700.
  buf.Append(std::string(700, 'b'));
  CHECK(buf.InternalCapacity() == initial_cap);
  CHECK(buf.PrependableBytes() == Buffer::kCheapPrepend);
  CHECK(buf.ReadableBytes() == 900);
  CHECK(buf.ToStringView().substr(0, 200) == std::string(200, 'a'));
  CHECK(buf.ToStringView().substr(200, 700) == std::string(700, 'b'));

  // Test growth when exceeding writable + prependable - kCheapPrepend.
  buf.Retrieve(100);
  const size_t before_grow_cap = buf.InternalCapacity();
  buf.Append(std::string(1000, 'c'));
  CHECK(buf.InternalCapacity() > before_grow_cap);
  CHECK(buf.ReadableBytes() == 1800);
  CHECK(buf.ToStringView().substr(0, 100) == std::string(100, 'a'));
  CHECK(buf.ToStringView().substr(100, 700) == std::string(700, 'b'));
  CHECK(buf.ToStringView().substr(800, 1000) == std::string(1000, 'c'));

  // Prepend exact-fit (kCheapPrepend bytes) and overflow rejection.
  Buffer pbuf;
  pbuf.Append(std::string_view("BODY"));
  CHECK(pbuf.PrependableBytes() == Buffer::kCheapPrepend);
  pbuf.Prepend(nullptr, 0);
  CHECK(pbuf.PrependableBytes() == Buffer::kCheapPrepend);
  const char header[Buffer::kCheapPrepend] = {'H', 'E', 'A', 'D',
                                              '0', '1', '2', '3'};
  pbuf.Prepend(header, sizeof(header));
  CHECK(pbuf.PrependableBytes() == 0);
  CHECK(pbuf.ToStringView() == "HEAD0123BODY");
  CHECK(ThrowsOutOfRange([&]() {
    const char one = '!';
    pbuf.Prepend(&one, 1);
  }));
  CHECK(pbuf.ToStringView() == "HEAD0123BODY");

  // Prepend more than kCheapPrepend after consuming bytes.
  pbuf.Retrieve(6);
  CHECK(pbuf.PrependableBytes() == 6);
  CHECK(ThrowsOutOfRange([&]() {
    const char seven[7] = {};
    pbuf.Prepend(seven, sizeof(seven));
  }));

  // Shrink keeps readable bytes and reduces capacity.
  Buffer sbuf;
  sbuf.Append(std::string(8192, 'z'));
  const size_t large_cap = sbuf.InternalCapacity();
  CHECK(large_cap >= Buffer::kCheapPrepend + 8192);
  sbuf.Retrieve(8000);
  CHECK(sbuf.ReadableBytes() == 192);
  sbuf.Shrink(0);
  CHECK(sbuf.ReadableBytes() == 192);
  CHECK(sbuf.ToStringView() == std::string(192, 'z'));
  CHECK(sbuf.InternalCapacity() < large_cap);
  CHECK(sbuf.WritableBytes() == 0);
  CHECK(sbuf.PrependableBytes() == Buffer::kCheapPrepend);

  sbuf.RetrieveAll();
  sbuf.Shrink(64);
  CHECK(sbuf.ReadableBytes() == 0);
  CHECK(sbuf.WritableBytes() == 64);
  CHECK(sbuf.PrependableBytes() == Buffer::kCheapPrepend);
}

void TestReadFdLargePayloadEagainAndEof() {
  using te::net::Buffer;
  namespace sockets = te::net::sockets;

  int fds[2] = {-1, -1};
  CHECK(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
  if (fds[0] < 0 || fds[1] < 0) {
    return;
  }

  // Make read end non-blocking to test EAGAIN deterministically.
  const int fl = ::fcntl(fds[0], F_GETFL, 0);
  CHECK(fl >= 0 && ::fcntl(fds[0], F_SETFL, fl | O_NONBLOCK) == 0);

  // Test EAGAIN when empty.
  Buffer buf;
  int saved_errno = 0;
  ssize_t n = buf.ReadFd(fds[0], &saved_errno);
  CHECK(n < 0);
  CHECK(saved_errno == EAGAIN || saved_errno == EWOULDBLOCK);
  CHECK(buf.ReadableBytes() == 0);

  // Test >64KB (128KB) payload triggering extrabuf scatter-read path.
  constexpr size_t kPayloadSize = 128 * 1024;
  std::string payload(kPayloadSize, '\0');
  for (size_t i = 0; i < kPayloadSize; ++i) {
    payload[i] = static_cast<char>(
        ('A' + (i % 26)) ^ static_cast<size_t>((i >> 8) & 0x0f));
  }

  // Make both ends non-blocking; pre-fill the kernel socket buffer so the
  // first ReadFd deterministically exceeds WritableBytes() and uses extrabuf.
  const int wfl = ::fcntl(fds[1], F_GETFL, 0);
  CHECK(wfl >= 0 && ::fcntl(fds[1], F_SETFL, wfl | O_NONBLOCK) == 0);

  size_t pre_sent = 0;
  while (pre_sent < payload.size()) {
    const ssize_t w =
        ::write(fds[1], payload.data() + pre_sent, payload.size() - pre_sent);
    if (w > 0) {
      pre_sent += static_cast<size_t>(w);
    } else if (w < 0 && errno == EINTR) {
      continue;
    } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      break;
    } else {
      CHECK(false);
      break;
    }
  }
  CHECK(pre_sent > Buffer::kInitialSize);

  // Restore blocking mode on the write end only if a background writer is needed.
  std::thread writer;
  if (pre_sent < payload.size()) {
    CHECK(::fcntl(fds[1], F_SETFL, wfl) == 0);
    writer = std::thread([&payload, pre_sent, write_fd = fds[1]]() {
      size_t sent = pre_sent;
      while (sent < payload.size()) {
        const ssize_t w =
            ::write(write_fd, payload.data() + sent, payload.size() - sent);
        if (w > 0) {
          sent += static_cast<size_t>(w);
        } else if (w < 0 && errno == EINTR) {
          continue;
        } else {
          break;
        }
      }
      sockets::Close(write_fd);
    });
  } else {
    sockets::Close(fds[1]);
  }

  std::string received;
  received.reserve(kPayloadSize);
  bool saw_extrabuf_read = false;
  while (true) {
    saved_errno = 0;
    const size_t writable_before = buf.WritableBytes();
    n = buf.ReadFd(fds[0], &saved_errno);
    if (n > 0) {
      if (static_cast<size_t>(n) > writable_before) {
        saw_extrabuf_read = true;
      }
      received.append(buf.RetrieveAllAsString());
    } else if (n == 0) {
      break;  // EOF
    } else if (saved_errno == EAGAIN || saved_errno == EWOULDBLOCK ||
               saved_errno == EINTR) {
      std::this_thread::yield();
    } else {
      CHECK(false);
      break;
    }
  }

  if (writer.joinable()) {
    writer.join();
  }
  sockets::Close(fds[0]);

  CHECK(saw_extrabuf_read);
  CHECK(received.size() == payload.size());
  CHECK(received == payload);

  // Also test the iovcnt == 1 branch (writable >= 65536).
  int fds2[2] = {-1, -1};
  CHECK(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds2) == 0);
  if (fds2[0] >= 0 && fds2[1] >= 0) {
    Buffer big_buf(70000);
    const std::string small_msg(4096, 'q');
    const ssize_t w = ::write(fds2[1], small_msg.data(), small_msg.size());
    CHECK(w == static_cast<ssize_t>(small_msg.size()));
    saved_errno = 0;
    const ssize_t r = big_buf.ReadFd(fds2[0], &saved_errno);
    CHECK(r == static_cast<ssize_t>(small_msg.size()));
    CHECK(big_buf.RetrieveAllAsString() == small_msg);
    CHECK(saved_errno == 0);

    // EOF with saved_errno == nullptr.
    sockets::Close(fds2[1]);
    CHECK(big_buf.ReadFd(fds2[0], nullptr) == 0);
    sockets::Close(fds2[0]);
  }
  // ReadFd with WritableBytes() == 0 (after Shrink(0)) reads via extrabuf.
  int fds3[2] = {-1, -1};
  CHECK(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds3) == 0);
  if (fds3[0] >= 0 && fds3[1] >= 0) {
    Buffer zero_writable;
    zero_writable.Append(std::string_view("prefix-"));
    zero_writable.Shrink(0);
    CHECK(zero_writable.WritableBytes() == 0);

    const std::string extra(1024, 'e');
    const ssize_t w = ::write(fds3[1], extra.data(), extra.size());
    CHECK(w == static_cast<ssize_t>(extra.size()));
    saved_errno = 0;
    const ssize_t r = zero_writable.ReadFd(fds3[0], &saved_errno);
    CHECK(r == static_cast<ssize_t>(extra.size()));
    CHECK(saved_errno == 0);
    CHECK(zero_writable.RetrieveAllAsString() == "prefix-" + extra);
    sockets::Close(fds3[0]);
    sockets::Close(fds3[1]);
  }
}

void TestOverflowAndAliasing() {
  using te::net::Buffer;
  const size_t size_max = std::numeric_limits<size_t>::max();

  // Overflow checks throw std::length_error instead of wrapping.
  CHECK(ThrowsLengthError([&]() { Buffer bad(size_max - 7); }));

  Buffer shrink_buf;
  shrink_buf.Append(std::string_view("ab"));
  CHECK(shrink_buf.ReadableBytes() == 2);
  CHECK(ThrowsLengthError([&]() { shrink_buf.Shrink(size_max - 9); }));
  CHECK(shrink_buf.ToStringView() == "ab");

  Buffer ensure_buf;
  CHECK(ThrowsLengthError(
      [&]() { ensure_buf.EnsureWritableBytes(size_max - 1); }));
  CHECK(ThrowsLengthError([&]() {
    const char x = 'x';
    ensure_buf.Append(&x, size_max - 1);
  }));
  CHECK(ensure_buf.ReadableBytes() == 0);

  // Self-append triggering internal compaction (without growing capacity).
  Buffer compact_buf;
  const size_t initial_cap = compact_buf.InternalCapacity();
  compact_buf.Append(std::string(500, 'a'));
  compact_buf.Retrieve(100);
  compact_buf.Append(std::string(300, 'b'));  // readable=700, writable=224, prepend=108
  CHECK(compact_buf.ReadableBytes() == 700);
  CHECK(compact_buf.WritableBytes() == Buffer::kInitialSize - 800);
  CHECK(compact_buf.PrependableBytes() == Buffer::kCheapPrepend + 100);
  // Need 250 > writable(224), writable+prepend-8 = 324 >= 250 -> compacts.
  const std::string expected_compact_part(
      compact_buf.ToStringView().substr(0, 250));
  const std::string expected_compact_full =
      std::string(compact_buf.ToStringView()) + expected_compact_part;
  compact_buf.Append(compact_buf.ToStringView().substr(0, 250));
  CHECK(compact_buf.InternalCapacity() == initial_cap);
  CHECK(compact_buf.PrependableBytes() == Buffer::kCheapPrepend);
  CHECK(compact_buf.ToStringView() == expected_compact_full);

  // Self-append triggering reallocation.
  Buffer grow_buf;
  std::string seed(700, '\0');
  for (size_t i = 0; i < seed.size(); ++i) {
    seed[i] = static_cast<char>('a' + (i % 26));
  }
  grow_buf.Append(seed);
  const size_t before_grow_cap = grow_buf.InternalCapacity();
  grow_buf.Append(grow_buf.ToStringView());
  CHECK(grow_buf.InternalCapacity() > before_grow_cap);
  CHECK(grow_buf.ReadableBytes() == seed.size() * 2);
  CHECK(grow_buf.ToStringView() == seed + seed);

  // Self-prepend (overlapping source inside buffer).
  Buffer prepend_buf;
  prepend_buf.Append(std::string_view("ABCDEFGH"));
  CHECK(prepend_buf.PrependableBytes() == Buffer::kCheapPrepend);
  prepend_buf.Prepend(prepend_buf.Peek(), 4);
  CHECK(prepend_buf.PrependableBytes() == Buffer::kCheapPrepend - 4);
  CHECK(prepend_buf.ToStringView() == "ABCDABCDEFGH");
  prepend_buf.Prepend(prepend_buf.Peek(), 4);
  CHECK(prepend_buf.PrependableBytes() == 0);
  CHECK(prepend_buf.ToStringView() == "ABCDABCDABCDEFGH");
}

}  // namespace

int main() {
  TestAppendRetrieveSwapAndUnwrite();
  TestFindCRLFAndFindEOL();
  TestEndianIntegerRoundTrips();
  TestCompactionGrowthPrependAndShrink();
  TestReadFdLargePayloadEagainAndEof();
  TestOverflowAndAliasing();

  if (failures != 0) {
    std::cerr << failures << " check(s) failed\n";
    return 1;
  }
  return 0;
}
