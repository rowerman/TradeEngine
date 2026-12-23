#include "te/net/base/log_stream.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace te::net {

namespace {

char* Convert(char* dst, long long value) noexcept {
  const bool negative = value < 0;
  char reversed[24];
  std::size_t count = 0;
  do {
    const int digit = static_cast<int>(value % 10);
    reversed[count++] = static_cast<char>(
        '0' + static_cast<char>(digit < 0 ? -digit : digit));
    value /= 10;
  } while (value != 0);

  if (negative) {
    reversed[count++] = '-';
  }
  for (std::size_t i = count; i > 0; --i) {
    *dst++ = reversed[i - 1];
  }
  return dst;
}

char* Convert(char* dst, unsigned long long value) noexcept {
  char reversed[24];
  std::size_t count = 0;
  do {
    reversed[count++] =
        static_cast<char>('0' + static_cast<char>(value % 10));
    value /= 10;
  } while (value != 0);

  for (std::size_t i = count; i > 0; --i) {
    *dst++ = reversed[i - 1];
  }
  return dst;
}

char* ConvertHex(char* dst, std::uintptr_t value) noexcept {
  static constexpr char kHexDigits[] = "0123456789abcdef";
  char reversed[2 * sizeof(std::uintptr_t)];
  std::size_t count = 0;
  do {
    reversed[count++] = kHexDigits[value & 0xFU];
    value >>= 4U;
  } while (value != 0);

  *dst++ = '0';
  *dst++ = 'x';
  for (std::size_t i = count; i > 0; --i) {
    *dst++ = reversed[i - 1];
  }
  return dst;
}

template <typename T>
LogStream& AppendConverted(LogStream& stream, T value) noexcept {
  char buffer[32];
  char* const end = Convert(buffer, value);
  stream.Append(buffer, static_cast<int>(end - buffer));
  return stream;
}

}  // namespace

LogStream& LogStream::operator<<(bool value) noexcept {
  buffer_.Append(value ? "1" : "0", 1);
  return *this;
}

LogStream& LogStream::operator<<(short value) noexcept {
  return AppendConverted(*this, static_cast<long long>(value));
}

LogStream& LogStream::operator<<(unsigned short value) noexcept {
  return AppendConverted(*this, static_cast<unsigned long long>(value));
}

LogStream& LogStream::operator<<(int value) noexcept {
  return AppendConverted(*this, static_cast<long long>(value));
}

LogStream& LogStream::operator<<(unsigned int value) noexcept {
  return AppendConverted(*this, static_cast<unsigned long long>(value));
}

LogStream& LogStream::operator<<(long value) noexcept {
  return AppendConverted(*this, static_cast<long long>(value));
}

LogStream& LogStream::operator<<(unsigned long value) noexcept {
  return AppendConverted(*this, static_cast<unsigned long long>(value));
}

LogStream& LogStream::operator<<(long long value) noexcept {
  return AppendConverted(*this, value);
}

LogStream& LogStream::operator<<(unsigned long long value) noexcept {
  return AppendConverted(*this, value);
}

LogStream& LogStream::operator<<(const void* value) noexcept {
  char buffer[2 + 2 * sizeof(std::uintptr_t)];
  char* const end =
      ConvertHex(buffer, reinterpret_cast<std::uintptr_t>(value));
  Append(buffer, static_cast<int>(end - buffer));
  return *this;
}

LogStream& LogStream::operator<<(float value) noexcept {
  return operator<<(static_cast<double>(value));
}

LogStream& LogStream::operator<<(double value) noexcept {
  char buffer[64];
  const int length =
      std::snprintf(buffer, sizeof(buffer), "%.12g", value);
  if (length > 0) {
    const int capacity = static_cast<int>(sizeof(buffer)) - 1;
    Append(buffer, length < capacity ? length : capacity);
  }
  return *this;
}

LogStream& LogStream::operator<<(char value) noexcept {
  buffer_.Append(&value, 1);
  return *this;
}

LogStream& LogStream::operator<<(const char* value) noexcept {
  if (value == nullptr) {
    buffer_.Append("(null)", 6);
    return *this;
  }

  buffer_.Append(value, std::strlen(value));
  return *this;
}

LogStream& LogStream::operator<<(const unsigned char* value) noexcept {
  return operator<<(reinterpret_cast<const char*>(value));
}

LogStream& LogStream::operator<<(const std::string& value) noexcept {
  return operator<<(std::string_view(value.data(), value.size()));
}

LogStream& LogStream::operator<<(std::string_view value) noexcept {
  buffer_.Append(value.data(), value.size());
  return *this;
}

LogStream& LogStream::operator<<(const Buffer& value) noexcept {
  if (&value == &buffer_) {
    return *this;
  }
  Append(value.Data(), value.Length());
  return *this;
}

void LogStream::Append(const char* data, int len) noexcept {
  if (data == nullptr || len <= 0) {
    return;
  }
  buffer_.Append(data, static_cast<std::size_t>(len));
}

}  // namespace te::net
