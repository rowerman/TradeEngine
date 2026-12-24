#pragma once

#include "te/net/base/copyable.h"

#include <map>
#include <string>
#include <string_view>
#include <utility>

namespace te::net {

class Buffer;

// HTTP/1.1 response builder and wire serializer.
// AppendToBuffer() always emits Connection and Content-Length headers and
// skips any case-insensitive duplicates supplied via AddHeader().
class HttpResponse : public Copyable {
 public:
  enum HttpStatusCode {
    kUnknown = 0,
    k200Ok = 200,
    k204NoContent = 204,
    k301MovedPermanently = 301,
    k400BadRequest = 400,
    k404NotFound = 404,
    k500InternalServerError = 500,
  };

  explicit HttpResponse(bool close_connection)
      : close_connection_(close_connection) {}

  void SetStatusCode(HttpStatusCode code) noexcept { status_code_ = code; }
  HttpStatusCode StatusCode() const noexcept { return status_code_; }

  // Rejects status messages containing CR, LF, or NUL (returns false and
  // leaves the previous status message unchanged).
  bool SetStatusMessage(std::string message);
  const std::string& StatusMessage() const noexcept { return status_message_; }

  void SetCloseConnection(bool on) noexcept { close_connection_ = on; }
  bool CloseConnection() const noexcept { return close_connection_; }

  bool SetContentType(std::string_view content_type) {
    return AddHeader("Content-Type", content_type);
  }

  // Validates header name (non-empty RFC 7230 token) and rejects values
  // containing CR, LF, or NUL (returns false without modifying headers).
  bool AddHeader(std::string_view key, std::string_view value);

  void SetBody(std::string body) { body_ = std::move(body); }
  const std::string& Body() const noexcept { return body_; }

  void AppendToBuffer(Buffer* output) const;

 private:
  std::map<std::string, std::string> headers_;
  HttpStatusCode status_code_{kUnknown};
  std::string status_message_;
  bool close_connection_{false};
  std::string body_;
};

}  // namespace te::net
