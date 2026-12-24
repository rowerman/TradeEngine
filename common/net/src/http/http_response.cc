#include "te/net/http/http_response.h"

#include "te/net/buffer.h"
#include "te/net/http/http_request.h"

namespace te::net {

namespace {

const char* DefaultStatusMessage(HttpResponse::HttpStatusCode code) noexcept {
  switch (code) {
    case HttpResponse::k200Ok:
      return "OK";
    case HttpResponse::k204NoContent:
      return "No Content";
    case HttpResponse::k301MovedPermanently:
      return "Moved Permanently";
    case HttpResponse::k400BadRequest:
      return "Bad Request";
    case HttpResponse::k404NotFound:
      return "Not Found";
    case HttpResponse::k500InternalServerError:
      return "Internal Server Error";
    case HttpResponse::kUnknown:
    default:
      return "";
  }
}

}  // namespace

bool HttpResponse::SetStatusMessage(std::string message) {
  if (http_detail::ContainsForbiddenLineChar(message)) {
    return false;
  }
  status_message_ = std::move(message);
  return true;
}

bool HttpResponse::AddHeader(std::string_view key, std::string_view value) {
  if (!http_detail::IsValidHeaderName(key) ||
      http_detail::ContainsForbiddenLineChar(value)) {
    return false;
  }
  for (auto it = headers_.begin(); it != headers_.end(); ++it) {
    if (http_detail::AsciiEqualsIgnoreCase(it->first, key)) {
      it->second.assign(value);
      return true;
    }
  }
  headers_.emplace(std::string(key), std::string(value));
  return true;
}

void HttpResponse::AppendToBuffer(Buffer* output) const {
  if (output == nullptr) {
    return;
  }

  output->Append("HTTP/1.1 ");
  output->Append(std::to_string(static_cast<int>(status_code_)));
  output->Append(" ");
  if (!status_message_.empty() &&
      !http_detail::ContainsForbiddenLineChar(status_message_)) {
    output->Append(status_message_);
  } else {
    output->Append(DefaultStatusMessage(status_code_));
  }
  output->Append("\r\n");

  if (close_connection_) {
    output->Append("Connection: close\r\n");
  } else {
    output->Append("Connection: keep-alive\r\n");
  }

  output->Append("Content-Length: ");
  output->Append(std::to_string(body_.size()));
  output->Append("\r\n");

  for (const auto& header : headers_) {
    if (!http_detail::IsValidHeaderName(header.first) ||
        http_detail::ContainsForbiddenLineChar(header.second)) {
      continue;
    }
    if (http_detail::AsciiEqualsIgnoreCase(header.first, "content-length") ||
        http_detail::AsciiEqualsIgnoreCase(header.first, "connection")) {
      continue;
    }
    output->Append(header.first);
    output->Append(": ");
    output->Append(header.second);
    output->Append("\r\n");
  }

  output->Append("\r\n");
  if (!body_.empty()) {
    output->Append(body_);
  }
}

}  // namespace te::net
