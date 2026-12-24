#pragma once

#include "te/net/base/copyable.h"
#include "te/net/base/timestamp.h"

#include <algorithm>
#include <cstddef>
#include <map>
#include <string>
#include <string_view>
#include <utility>

namespace te::net {

namespace http_detail {

inline char AsciiToLower(char c) noexcept {
  const unsigned char uc = static_cast<unsigned char>(c);
  if (uc >= 'A' && uc <= 'Z') {
    return static_cast<char>(uc + ('a' - 'A'));
  }
  return c;
}

inline std::string ToLowerAscii(std::string_view input) {
  std::string out;
  out.reserve(input.size());
  for (char c : input) {
    out.push_back(AsciiToLower(c));
  }
  return out;
}

inline bool AsciiEqualsIgnoreCase(std::string_view a,
                                  std::string_view b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); ++i) {
    if (AsciiToLower(a[i]) != AsciiToLower(b[i])) {
      return false;
    }
  }
  return true;
}

inline std::string_view TrimOWS(std::string_view s) noexcept {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
    s.remove_prefix(1);
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) {
    s.remove_suffix(1);
  }
  return s;
}

inline bool IsTchar(char c) noexcept {
  const unsigned char uc = static_cast<unsigned char>(c);
  if ((uc >= 'a' && uc <= 'z') || (uc >= 'A' && uc <= 'Z') ||
      (uc >= '0' && uc <= '9')) {
    return true;
  }
  switch (c) {
    case '!':
    case '#':
    case '$':
    case '%':
    case '&':
    case '\'':
    case '*':
    case '+':
    case '-':
    case '.':
    case '^':
    case '_':
    case '`':
    case '|':
    case '~':
      return true;
    default:
      return false;
  }
}

inline bool IsValidHeaderName(std::string_view name) noexcept {
  if (name.empty()) {
    return false;
  }
  for (char c : name) {
    if (!IsTchar(c)) {
      return false;
    }
  }
  return true;
}

inline bool ContainsForbiddenLineChar(std::string_view s) noexcept {
  for (char c : s) {
    if (c == '\r' || c == '\n' || c == '\0') {
      return true;
    }
  }
  return false;
}

}  // namespace http_detail

// Parsed HTTP/1.x request value object.
// Header names are normalized to lowercase ASCII per RFC 7230 Section 3.2,
// making GetHeader() lookups case-insensitive.
class HttpRequest : public Copyable {
 public:
  enum HttpMethod {
    kInvalid,
    kGet,
    kPost,
    kHead,
    kPut,
    kDelete,
  };

  enum HttpVersion {
    kUnknown,
    kHttp10,
    kHttp11,
  };

  HttpRequest() = default;

  void SetVersion(HttpVersion v) noexcept { version_ = v; }
  HttpVersion Version() const noexcept { return version_; }

  bool SetMethod(std::string_view m) noexcept {
    if (m == "GET") {
      method_ = kGet;
    } else if (m == "POST") {
      method_ = kPost;
    } else if (m == "HEAD") {
      method_ = kHead;
    } else if (m == "PUT") {
      method_ = kPut;
    } else if (m == "DELETE") {
      method_ = kDelete;
    } else {
      method_ = kInvalid;
    }
    return method_ != kInvalid;
  }

  HttpMethod Method() const noexcept { return method_; }

  const char* MethodString() const noexcept {
    switch (method_) {
      case kGet:
        return "GET";
      case kPost:
        return "POST";
      case kHead:
        return "HEAD";
      case kPut:
        return "PUT";
      case kDelete:
        return "DELETE";
      case kInvalid:
      default:
        return "INVALID";
    }
  }

  void SetPath(std::string_view path) { path_.assign(path); }
  const std::string& Path() const noexcept { return path_; }

  void SetQuery(std::string_view query) { query_.assign(query); }
  const std::string& Query() const noexcept { return query_; }

  void SetBody(std::string_view body) { body_.assign(body); }
  void AppendBody(const char* data, size_t len) {
    if (len > 0) {
      body_.append(data, len);
    }
  }
  void AppendBody(std::string_view data) { body_.append(data); }
  const std::string& Body() const noexcept { return body_; }

  void SetReceiveTime(Timestamp t) noexcept { receive_time_ = t; }
  Timestamp ReceiveTime() const noexcept { return receive_time_; }

  void AddHeader(std::string_view field, std::string_view value) {
    std::string key = http_detail::ToLowerAscii(field);
    const std::string_view trimmed = http_detail::TrimOWS(value);
    headers_[std::move(key)].assign(trimmed);
  }

  const std::string& GetHeader(std::string_view field) const {
    static const std::string kEmpty;
    const std::string key = http_detail::ToLowerAscii(field);
    const auto it = headers_.find(key);
    return it != headers_.end() ? it->second : kEmpty;
  }

  const std::map<std::string, std::string>& Headers() const noexcept {
    return headers_;
  }

  void Swap(HttpRequest& that) noexcept {
    std::swap(method_, that.method_);
    std::swap(version_, that.version_);
    path_.swap(that.path_);
    query_.swap(that.query_);
    body_.swap(that.body_);
    receive_time_.Swap(that.receive_time_);
    headers_.swap(that.headers_);
  }

 private:
  HttpMethod method_{kInvalid};
  HttpVersion version_{kUnknown};
  std::string path_;
  std::string query_;
  std::string body_;
  Timestamp receive_time_;
  std::map<std::string, std::string> headers_;
};

}  // namespace te::net
