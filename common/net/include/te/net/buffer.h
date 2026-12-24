#pragma once

#include "te/net/base/copyable.h"
#include "te/net/endian.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <vector>

namespace te::net {

/// A buffer class modeled after org.jboss.netty.buffer.ChannelBuffer.
///
/// @code
/// +-------------------+------------------+------------------+
/// | prependable bytes |  readable bytes  |  writable bytes  |
/// |                   |     (CONTENT)    |                  |
/// +-------------------+------------------+------------------+
/// |                   |                  |                  |
/// 0      <=      reader_index_  <=  writer_index_  <=     size
/// @endcode
class Buffer : public Copyable {
 public:
  static constexpr size_t kCheapPrepend = 8;
  static constexpr size_t kInitialSize = 1024;

  explicit Buffer(size_t initial_size = kInitialSize)
      : buffer_(CheckedInitialBufferSize(initial_size)),
        reader_index_(kCheapPrepend),
        writer_index_(kCheapPrepend) {}

  void Swap(Buffer& rhs) noexcept {
    buffer_.swap(rhs.buffer_);
    std::swap(reader_index_, rhs.reader_index_);
    std::swap(writer_index_, rhs.writer_index_);
  }

  size_t ReadableBytes() const noexcept { return writer_index_ - reader_index_; }
  size_t WritableBytes() const noexcept { return buffer_.size() - writer_index_; }
  size_t PrependableBytes() const noexcept { return reader_index_; }

  const char* Peek() const noexcept { return Begin() + reader_index_; }

  const char* FindCRLF() const noexcept { return FindCRLF(Peek()); }

  const char* FindCRLF(const char* start) const noexcept {
    if (std::less<const char*>{}(start, Peek()) ||
        std::greater<const char*>{}(start, BeginWrite())) {
      return nullptr;
    }
    const char* crlf = std::search(start, BeginWrite(), kCRLF, kCRLF + 2);
    return crlf == BeginWrite() ? nullptr : crlf;
  }

  const char* FindEOL() const noexcept { return FindEOL(Peek()); }

  const char* FindEOL(const char* start) const noexcept {
    if (std::less<const char*>{}(start, Peek()) ||
        std::greater_equal<const char*>{}(start, BeginWrite())) {
      return nullptr;
    }
    const void* eol =
        std::memchr(start, '\n', static_cast<size_t>(BeginWrite() - start));
    return static_cast<const char*>(eol);
  }

  void Retrieve(size_t len) noexcept {
    if (len < ReadableBytes()) {
      reader_index_ += len;
    } else {
      RetrieveAll();
    }
  }

  void RetrieveUntil(const char* end) {
    if (std::less<const char*>{}(end, Peek()) ||
        std::greater<const char*>{}(end, BeginWrite())) {
      throw std::out_of_range("Buffer::RetrieveUntil: pointer out of range");
    }
    Retrieve(static_cast<size_t>(end - Peek()));
  }

  void RetrieveInt64() noexcept { Retrieve(sizeof(int64_t)); }
  void RetrieveInt32() noexcept { Retrieve(sizeof(int32_t)); }
  void RetrieveInt16() noexcept { Retrieve(sizeof(int16_t)); }
  void RetrieveInt8() noexcept { Retrieve(sizeof(int8_t)); }

  void RetrieveAll() noexcept {
    reader_index_ = kCheapPrepend;
    writer_index_ = kCheapPrepend;
  }

  std::string RetrieveAllAsString() { return RetrieveAsString(ReadableBytes()); }

  std::string RetrieveAsString(size_t len) {
    const size_t n = std::min(len, ReadableBytes());
    std::string result(Peek(), n);
    Retrieve(n);
    return result;
  }

  std::string_view ToStringView() const noexcept {
    return std::string_view(Peek(), ReadableBytes());
  }

  void Append(std::string_view str) { Append(str.data(), str.size()); }

  void Append(const char* data, size_t len) {
    if (len == 0) {
      return;
    }
    const char* const buf_begin = Begin();
    const char* const buf_end = buf_begin + buffer_.size();
    const bool aliases_buffer =
        std::greater_equal<const char*>{}(data, buf_begin) &&
        std::less<const char*>{}(data, buf_end);
    if (aliases_buffer) {
      const std::string copy(data, len);
      EnsureWritableBytes(len);
      std::memcpy(BeginWrite(), copy.data(), len);
      HasWritten(len);
      return;
    }
    EnsureWritableBytes(len);
    std::memcpy(BeginWrite(), data, len);
    HasWritten(len);
  }

  void Append(const void* data, size_t len) {
    Append(static_cast<const char*>(data), len);
  }

  void EnsureWritableBytes(size_t len) {
    if (WritableBytes() < len) {
      MakeSpace(len);
    }
  }

  char* BeginWrite() noexcept { return Begin() + writer_index_; }
  const char* BeginWrite() const noexcept { return Begin() + writer_index_; }

  void HasWritten(size_t len) {
    if (len > WritableBytes()) {
      throw std::out_of_range("Buffer::HasWritten: len exceeds writable bytes");
    }
    writer_index_ += len;
  }

  void Unwrite(size_t len) {
    if (len > ReadableBytes()) {
      throw std::out_of_range("Buffer::Unwrite: len exceeds readable bytes");
    }
    writer_index_ -= len;
  }

  /// Append integers in network endian (big endian).
  void AppendInt64(int64_t x) {
    uint64_t host64 = 0;
    std::memcpy(&host64, &x, sizeof(host64));
    const uint64_t be64 = sockets::HostToNetwork64(host64);
    Append(&be64, sizeof(be64));
  }

  void AppendInt32(int32_t x) {
    uint32_t host32 = 0;
    std::memcpy(&host32, &x, sizeof(host32));
    const uint32_t be32 = sockets::HostToNetwork32(host32);
    Append(&be32, sizeof(be32));
  }

  void AppendInt16(int16_t x) {
    uint16_t host16 = 0;
    std::memcpy(&host16, &x, sizeof(host16));
    const uint16_t be16 = sockets::HostToNetwork16(host16);
    Append(&be16, sizeof(be16));
  }

  void AppendInt8(int8_t x) { Append(&x, sizeof(x)); }

  /// Read integers in network endian (big endian).
  int64_t ReadInt64() {
    const int64_t result = PeekInt64();
    RetrieveInt64();
    return result;
  }

  int32_t ReadInt32() {
    const int32_t result = PeekInt32();
    RetrieveInt32();
    return result;
  }

  int16_t ReadInt16() {
    const int16_t result = PeekInt16();
    RetrieveInt16();
    return result;
  }

  int8_t ReadInt8() {
    const int8_t result = PeekInt8();
    RetrieveInt8();
    return result;
  }

  /// Peek integers in network endian (big endian).
  int64_t PeekInt64() const {
    if (ReadableBytes() < sizeof(int64_t)) {
      throw std::out_of_range("Buffer::PeekInt64: not enough readable bytes");
    }
    uint64_t be64 = 0;
    std::memcpy(&be64, Peek(), sizeof(be64));
    const uint64_t host64 = sockets::NetworkToHost64(be64);
    int64_t result = 0;
    std::memcpy(&result, &host64, sizeof(result));
    return result;
  }

  int32_t PeekInt32() const {
    if (ReadableBytes() < sizeof(int32_t)) {
      throw std::out_of_range("Buffer::PeekInt32: not enough readable bytes");
    }
    uint32_t be32 = 0;
    std::memcpy(&be32, Peek(), sizeof(be32));
    const uint32_t host32 = sockets::NetworkToHost32(be32);
    int32_t result = 0;
    std::memcpy(&result, &host32, sizeof(result));
    return result;
  }

  int16_t PeekInt16() const {
    if (ReadableBytes() < sizeof(int16_t)) {
      throw std::out_of_range("Buffer::PeekInt16: not enough readable bytes");
    }
    uint16_t be16 = 0;
    std::memcpy(&be16, Peek(), sizeof(be16));
    const uint16_t host16 = sockets::NetworkToHost16(be16);
    int16_t result = 0;
    std::memcpy(&result, &host16, sizeof(result));
    return result;
  }

  int8_t PeekInt8() const {
    if (ReadableBytes() < sizeof(int8_t)) {
      throw std::out_of_range("Buffer::PeekInt8: not enough readable bytes");
    }
    int8_t result = 0;
    std::memcpy(&result, Peek(), sizeof(result));
    return result;
  }

  /// Prepend integers in network endian (big endian).
  void PrependInt64(int64_t x) {
    uint64_t host64 = 0;
    std::memcpy(&host64, &x, sizeof(host64));
    const uint64_t be64 = sockets::HostToNetwork64(host64);
    Prepend(&be64, sizeof(be64));
  }

  void PrependInt32(int32_t x) {
    uint32_t host32 = 0;
    std::memcpy(&host32, &x, sizeof(host32));
    const uint32_t be32 = sockets::HostToNetwork32(host32);
    Prepend(&be32, sizeof(be32));
  }

  void PrependInt16(int16_t x) {
    uint16_t host16 = 0;
    std::memcpy(&host16, &x, sizeof(host16));
    const uint16_t be16 = sockets::HostToNetwork16(host16);
    Prepend(&be16, sizeof(be16));
  }

  void PrependInt8(int8_t x) { Prepend(&x, sizeof(x)); }

  void Prepend(const void* data, size_t len) {
    if (len > PrependableBytes()) {
      throw std::out_of_range("Buffer::Prepend: len exceeds prependable bytes");
    }
    if (len == 0) {
      return;
    }
    reader_index_ -= len;
    std::memmove(Begin() + reader_index_, data, len);
  }

  void Shrink(size_t reserve) {
    const size_t readable = ReadableBytes();
    const size_t max_size = buffer_.max_size();
    if (reserve > max_size - kCheapPrepend ||
        readable > max_size - kCheapPrepend - reserve) {
      throw std::length_error("Buffer::Shrink: size overflow");
    }
    Buffer other(reserve + readable);
    other.Append(ToStringView());
    Swap(other);
  }

  size_t InternalCapacity() const noexcept { return buffer_.capacity(); }

  /// Read data directly into buffer using scatter/gather readv.
  /// Returns result of readv(2); on error (< 0), errno is saved to
  /// *saved_errno when saved_errno != nullptr.
  ssize_t ReadFd(int fd, int* saved_errno);

 private:
  static size_t CheckedInitialBufferSize(size_t initial_size) {
    const size_t max_size = std::vector<char>().max_size();
    if (initial_size > max_size - kCheapPrepend) {
      throw std::length_error("Buffer: initial size overflow");
    }
    return kCheapPrepend + initial_size;
  }

  char* Begin() noexcept { return buffer_.data(); }
  const char* Begin() const noexcept { return buffer_.data(); }

  void MakeSpace(size_t len) {
    const size_t available = WritableBytes() + PrependableBytes();
    if (available < kCheapPrepend || available - kCheapPrepend < len) {
      if (len > buffer_.max_size() - writer_index_) {
        throw std::length_error("Buffer::MakeSpace: size overflow");
      }
      buffer_.resize(writer_index_ + len);
    } else {
      const size_t readable = ReadableBytes();
      if (readable > 0) {
        std::memmove(Begin() + kCheapPrepend, Begin() + reader_index_,
                     readable);
      }
      reader_index_ = kCheapPrepend;
      writer_index_ = reader_index_ + readable;
    }
  }

  static constexpr char kCRLF[] = "\r\n";

  std::vector<char> buffer_;
  size_t reader_index_;
  size_t writer_index_;
};

}  // namespace te::net
