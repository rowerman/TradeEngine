#pragma once

#include "te/net/base/copyable.h"
#include "te/net/base/timestamp.h"
#include "te/net/http/http_request.h"

#include <cstddef>

namespace te::net {

class Buffer;

// Incremental HTTP/1.x request parser state machine with strict Content-Length
// body parsing and bounded line/header/body limits.
class HttpContext : public Copyable {
 public:
  enum HttpRequestParseState {
    kExpectRequestLine,
    kExpectHeaders,
    kExpectBody,
    kGotAll,
  };

  static constexpr size_t kDefaultMaxRequestLineSize = 8 * 1024;
  static constexpr size_t kDefaultMaxHeaderLineSize = 8 * 1024;
  static constexpr size_t kDefaultMaxHeaderCount = 128;
  static constexpr size_t kDefaultMaxBodySize = 16 * 1024 * 1024;

  explicit HttpContext(size_t max_body_size = kDefaultMaxBodySize) noexcept
      : max_body_size_(max_body_size) {}

  // Returns false if the request is malformed, has an invalid or conflicting
  // Content-Length, or exceeds configured line/header/body limits.
  // Returns true if more data is needed or a complete request was parsed
  // (check GotAll()).
  bool ParseRequest(Buffer* buf, Timestamp receive_time);

  bool GotAll() const noexcept { return state_ == kGotAll; }
  HttpRequestParseState State() const noexcept { return state_; }

  void Reset() noexcept {
    state_ = kExpectRequestLine;
    has_content_length_ = false;
    content_length_ = 0;
    header_count_ = 0;
    HttpRequest dummy;
    request_.Swap(dummy);
  }

  void SetMaxBodySize(size_t max_body_size) noexcept {
    max_body_size_ = max_body_size;
  }
  size_t MaxBodySize() const noexcept { return max_body_size_; }

  void SetMaxRequestLineSize(size_t max_size) noexcept {
    max_request_line_size_ = max_size;
  }
  void SetMaxHeaderLineSize(size_t max_size) noexcept {
    max_header_line_size_ = max_size;
  }
  void SetMaxHeaderCount(size_t max_count) noexcept {
    max_header_count_ = max_count;
  }

  const HttpRequest& Request() const noexcept { return request_; }
  HttpRequest& Request() noexcept { return request_; }

 private:
  bool ProcessRequestLine(const char* begin, const char* end);
  bool ProcessHeaderLine(const char* begin, const char* end);

  HttpRequestParseState state_{kExpectRequestLine};
  HttpRequest request_;
  bool has_content_length_{false};
  size_t content_length_{0};
  size_t header_count_{0};
  size_t max_request_line_size_{kDefaultMaxRequestLineSize};
  size_t max_header_line_size_{kDefaultMaxHeaderLineSize};
  size_t max_header_count_{kDefaultMaxHeaderCount};
  size_t max_body_size_{kDefaultMaxBodySize};
};

}  // namespace te::net
