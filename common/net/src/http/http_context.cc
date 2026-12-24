#include "te/net/http/http_context.h"

#include "te/net/buffer.h"

#include <algorithm>
#include <limits>
#include <string_view>

namespace te::net {

namespace {

bool ParseContentLength(std::string_view value, size_t max_body_size,
                        size_t* out) noexcept {
  if (value.empty()) {
    return false;
  }
  size_t result = 0;
  const size_t kMaxSize = std::numeric_limits<size_t>::max();
  for (char c : value) {
    if (c < '0' || c > '9') {
      return false;
    }
    const size_t digit = static_cast<size_t>(c - '0');
    if (result > (kMaxSize - digit) / 10) {
      return false;
    }
    result = result * 10 + digit;
  }
  if (result > max_body_size) {
    return false;
  }
  *out = result;
  return true;
}

}  // namespace

bool HttpContext::ProcessRequestLine(const char* begin, const char* end) {
  if (http_detail::ContainsForbiddenLineChar(
          std::string_view(begin, static_cast<size_t>(end - begin)))) {
    return false;
  }

  const char* space = std::find(begin, end, ' ');
  if (space == end || space == begin) {
    return false;
  }
  if (!request_.SetMethod(
          std::string_view(begin, static_cast<size_t>(space - begin)))) {
    return false;
  }

  const char* target_start = space + 1;
  const char* second_space = std::find(target_start, end, ' ');
  if (second_space == end || second_space == target_start) {
    return false;
  }

  const char* question = std::find(target_start, second_space, '?');
  if (question == target_start) {
    return false;
  }
  request_.SetPath(std::string_view(
      target_start, static_cast<size_t>(question - target_start)));
  if (question != second_space) {
    request_.SetQuery(std::string_view(
        question + 1, static_cast<size_t>(second_space - question - 1)));
  }

  const char* version_start = second_space + 1;
  const std::string_view version(
      version_start, static_cast<size_t>(end - version_start));
  if (version == "HTTP/1.1") {
    request_.SetVersion(HttpRequest::kHttp11);
  } else if (version == "HTTP/1.0") {
    request_.SetVersion(HttpRequest::kHttp10);
  } else {
    return false;
  }

  return true;
}

bool HttpContext::ProcessHeaderLine(const char* begin, const char* end) {
  if (header_count_ >= max_header_count_) {
    return false;
  }
  if (http_detail::ContainsForbiddenLineChar(
          std::string_view(begin, static_cast<size_t>(end - begin)))) {
    return false;
  }

  const char* colon = std::find(begin, end, ':');
  if (colon == end || colon == begin) {
    return false;
  }

  const std::string_view field(begin, static_cast<size_t>(colon - begin));
  if (!http_detail::IsValidHeaderName(field)) {
    return false;
  }
  const std::string_view raw_value(colon + 1,
                                   static_cast<size_t>(end - colon - 1));
  const std::string_view value = http_detail::TrimOWS(raw_value);

  if (http_detail::AsciiEqualsIgnoreCase(field, "transfer-encoding")) {
    return false;
  }

  if (http_detail::AsciiEqualsIgnoreCase(field, "content-length")) {
    size_t parsed_len = 0;
    if (!ParseContentLength(value, max_body_size_, &parsed_len)) {
      return false;
    }
    if (has_content_length_ && parsed_len != content_length_) {
      return false;
    }
    has_content_length_ = true;
    content_length_ = parsed_len;
  }

  request_.AddHeader(field, value);
  ++header_count_;
  return true;
}

bool HttpContext::ParseRequest(Buffer* buf, Timestamp receive_time) {
  if (buf == nullptr) {
    return false;
  }

  bool ok = true;
  bool has_more = true;
  while (has_more) {
    if (state_ == kExpectRequestLine) {
      const char* crlf = buf->FindCRLF();
      if (crlf == nullptr) {
        if (buf->ReadableBytes() > 1 &&
            buf->ReadableBytes() - 1 > max_request_line_size_) {
          return false;
        }
        has_more = false;
      } else {
        const size_t line_len = static_cast<size_t>(crlf - buf->Peek());
        if (line_len > max_request_line_size_) {
          return false;
        }
        ok = ProcessRequestLine(buf->Peek(), crlf);
        if (!ok) {
          return false;
        }
        request_.SetReceiveTime(receive_time);
        buf->RetrieveUntil(crlf + 2);
        state_ = kExpectHeaders;
      }
    } else if (state_ == kExpectHeaders) {
      const char* crlf = buf->FindCRLF();
      if (crlf == nullptr) {
        if (buf->ReadableBytes() > 1 &&
            buf->ReadableBytes() - 1 > max_header_line_size_) {
          return false;
        }
        has_more = false;
      } else {
        const size_t line_len = static_cast<size_t>(crlf - buf->Peek());
        if (line_len > max_header_line_size_) {
          return false;
        }
        if (line_len == 0) {
          buf->RetrieveUntil(crlf + 2);
          if (has_content_length_ && content_length_ > 0) {
            state_ = kExpectBody;
          } else {
            state_ = kGotAll;
            has_more = false;
          }
        } else {
          ok = ProcessHeaderLine(buf->Peek(), crlf);
          if (!ok) {
            return false;
          }
          buf->RetrieveUntil(crlf + 2);
        }
      }
    } else if (state_ == kExpectBody) {
      const size_t remaining = content_length_ - request_.Body().size();
      const size_t available = buf->ReadableBytes();
      const size_t to_consume = std::min(available, remaining);
      if (to_consume > 0) {
        request_.AppendBody(buf->Peek(), to_consume);
        buf->Retrieve(to_consume);
      }
      if (request_.Body().size() == content_length_) {
        state_ = kGotAll;
      }
      has_more = false;
    } else {
      has_more = false;
    }
  }

  return ok;
}

}  // namespace te::net
