#pragma once

#include "te/net/base/noncopyable.h"

#include <cstddef>
#include <cstring>
#include <string>
#include <string_view>

namespace te::net {

inline constexpr int kSmallBuffer = 4000;
inline constexpr int kLargeBuffer = 4000 * 1000;

template <int SIZE>
class FixedBuffer : public NonCopyable {
  static_assert(SIZE > 0, "FixedBuffer size must be positive");

 public:
  FixedBuffer() noexcept : cur_(data_) {}

  void Append(const char* buf, std::size_t len) noexcept {
    if (buf == nullptr || len == 0) {
      return;
    }
    const std::size_t available = static_cast<std::size_t>(Avail());
    const std::size_t copy_length = len < available ? len : available;
    if (copy_length == 0) {
      return;
    }
    std::memcpy(cur_, buf, copy_length);
    cur_ += static_cast<std::ptrdiff_t>(copy_length);
  }

  const char* Data() const noexcept { return data_; }

  int Length() const noexcept {
    return static_cast<int>(cur_ - data_);
  }

  char* Current() noexcept { return cur_; }

  const char* Current() const noexcept { return cur_; }

  int Avail() const noexcept {
    return static_cast<int>(End() - cur_);
  }

  void Add(std::size_t len) noexcept {
    const std::size_t available = static_cast<std::size_t>(Avail());
    const std::size_t added = len < available ? len : available;
    cur_ += static_cast<std::ptrdiff_t>(added);
  }

  void Reset() noexcept { cur_ = data_; }

  void Bzero() noexcept { std::memset(data_, 0, sizeof(data_)); }

  std::string ToString() const {
    return std::string(data_, static_cast<std::size_t>(Length()));
  }

  std::string_view ToStringView() const noexcept {
    return std::string_view(data_, static_cast<std::size_t>(Length()));
  }

 private:
  const char* End() const noexcept { return data_ + sizeof(data_); }

  char data_[SIZE];
  char* cur_;
};

class LogStream : public NonCopyable {
 public:
  using Buffer = FixedBuffer<kSmallBuffer>;

  LogStream() noexcept = default;

  LogStream& operator<<(bool value) noexcept;
  LogStream& operator<<(short value) noexcept;
  LogStream& operator<<(unsigned short value) noexcept;
  LogStream& operator<<(int value) noexcept;
  LogStream& operator<<(unsigned int value) noexcept;
  LogStream& operator<<(long value) noexcept;
  LogStream& operator<<(unsigned long value) noexcept;
  LogStream& operator<<(long long value) noexcept;
  LogStream& operator<<(unsigned long long value) noexcept;
  LogStream& operator<<(const void* value) noexcept;
  LogStream& operator<<(float value) noexcept;
  LogStream& operator<<(double value) noexcept;
  LogStream& operator<<(char value) noexcept;
  LogStream& operator<<(const char* value) noexcept;
  LogStream& operator<<(const unsigned char* value) noexcept;
  LogStream& operator<<(const std::string& value) noexcept;
  LogStream& operator<<(std::string_view value) noexcept;
  LogStream& operator<<(const Buffer& value) noexcept;

  void Append(const char* data, int len) noexcept;
  const Buffer& GetBuffer() const noexcept { return buffer_; }
  void ResetBuffer() noexcept { buffer_.Reset(); }

 private:
  Buffer buffer_;
};

}  // namespace te::net
