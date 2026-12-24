#pragma once

#include "te/net/base/logging.h"
#include "te/net/base/noncopyable.h"
#include "te/net/base/timestamp.h"
#include "te/net/buffer.h"
#include "te/net/callbacks.h"
#include "te/net/tcp_connection.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace te::net {

/// Length-prefixed pure byte-stream codec using a 4-byte network-byte-order
/// (big-endian) signed length header.
///
/// Frame layout:
///   [4-byte big-endian int32_t length][payload bytes]
///
/// Negative lengths and lengths exceeding max_message_length are rejected
/// without aborting the process (invoking ErrorCallback if configured, or
/// logging an error and shutting down the connection otherwise).
class LengthHeaderCodec : public NonCopyable {
 public:
  static constexpr size_t kHeaderLen = sizeof(int32_t);
  static constexpr int32_t kDefaultMaxMessageLength =
      64 * 1024 * 1024;  // 64 MiB

  enum class DecodeStatus {
    kOk,
    kIncomplete,
    kInvalidLength,
  };

  using StringMessageCallback = std::function<void(
      const TcpConnectionPtr&, const std::string&, Timestamp)>;
  using ErrorCallback = std::function<void(const TcpConnectionPtr&, Buffer*,
                                           Timestamp, int32_t)>;

  explicit LengthHeaderCodec(
      int32_t max_message_length = kDefaultMaxMessageLength)
      : max_message_length_(ValidateMaxMessageLength(max_message_length)) {}

  explicit LengthHeaderCodec(
      StringMessageCallback message_callback,
      int32_t max_message_length = kDefaultMaxMessageLength,
      ErrorCallback error_callback = ErrorCallback())
      : message_callback_(std::move(message_callback)),
        max_message_length_(ValidateMaxMessageLength(max_message_length)),
        error_callback_(std::move(error_callback)) {}

  int32_t MaxMessageLength() const noexcept { return max_message_length_; }

  void SetMessageCallback(StringMessageCallback cb) {
    message_callback_ = std::move(cb);
  }

  void SetErrorCallback(ErrorCallback cb) { error_callback_ = std::move(cb); }

  /// Decodes at most one complete frame from `buf` into `*message`.
  ///
  /// On kIncomplete or kInvalidLength, `buf` is left unmodified.
  /// On kOk, the 4-byte header and payload are consumed from `buf`.
  DecodeStatus TryDecode(Buffer* buf, std::string* message) const {
    if (buf == nullptr || message == nullptr) {
      return DecodeStatus::kInvalidLength;
    }
    const size_t readable = buf->ReadableBytes();
    if (readable < kHeaderLen) {
      return DecodeStatus::kIncomplete;
    }
    const int32_t len = buf->PeekInt32();
    if (len < 0 || len > max_message_length_) {
      return DecodeStatus::kInvalidLength;
    }
    const size_t payload_len = static_cast<size_t>(len);
    if (readable - kHeaderLen < payload_len) {
      return DecodeStatus::kIncomplete;
    }
    buf->Retrieve(kHeaderLen);
    message->assign(buf->Peek(), payload_len);
    buf->Retrieve(payload_len);
    return DecodeStatus::kOk;
  }

  /// Appends a length-prefixed frame to `out`.
  /// Returns false (without modifying `out`) if `out` is null or
  /// `message.size()` exceeds INT32_MAX or max_message_length_.
  bool Encode(std::string_view message, Buffer* out) const {
    if (out == nullptr) {
      return false;
    }
    if (!IsValidSendLength(message.size())) {
      LOG_ERROR << "LengthHeaderCodec::Encode: message length "
                << message.size() << " exceeds max_message_length "
                << max_message_length_;
      return false;
    }
    out->AppendInt32(static_cast<int32_t>(message.size()));
    out->Append(message.data(), message.size());
    return true;
  }

  /// MessageCallback adapter for TcpServer / TcpClient / TcpConnection.
  /// Loops to drain all complete frames currently buffered in `buf`.
  void OnMessage(const TcpConnectionPtr& conn, Buffer* buf,
                 Timestamp receive_time) const {
    if (buf == nullptr) {
      return;
    }
    std::string message;
    while (buf->ReadableBytes() >= kHeaderLen) {
      const int32_t len = buf->PeekInt32();
      if (len < 0 || len > max_message_length_) {
        HandleInvalidLength(conn, buf, receive_time, len);
        break;
      }
      const size_t payload_len = static_cast<size_t>(len);
      if (buf->ReadableBytes() - kHeaderLen < payload_len) {
        break;
      }
      buf->Retrieve(kHeaderLen);
      message.assign(buf->Peek(), payload_len);
      buf->Retrieve(payload_len);
      if (message_callback_) {
        message_callback_(conn, message, receive_time);
      }
      if (conn && !conn->Connected()) {
        break;
      }
    }
  }

  /// Frames `message` with a 4-byte big-endian length header using
  /// Buffer::PrependInt32 and sends it via `conn->Send(&buf)`.
  /// Returns false (without sending) if `conn` is null or `message.size()`
  /// exceeds INT32_MAX or max_message_length_.
  bool Send(const TcpConnectionPtr& conn, std::string_view message) const {
    if (!conn) {
      return false;
    }
    if (!IsValidSendLength(message.size())) {
      LOG_ERROR << "LengthHeaderCodec::Send: message length " << message.size()
                << " exceeds max_message_length " << max_message_length_;
      return false;
    }
    Buffer buf(message.size());
    buf.Append(message.data(), message.size());
    buf.PrependInt32(static_cast<int32_t>(message.size()));
    conn->Send(&buf);
    return true;
  }

 private:
  static int32_t ValidateMaxMessageLength(int32_t max_message_length) {
    if (max_message_length < 0) {
      throw std::invalid_argument(
          "LengthHeaderCodec: max_message_length must be non-negative");
    }
    return max_message_length;
  }

  bool IsValidSendLength(size_t len) const noexcept {
    return len <= static_cast<size_t>(std::numeric_limits<int32_t>::max()) &&
           len <= static_cast<size_t>(max_message_length_);
  }

  void HandleInvalidLength(const TcpConnectionPtr& conn, Buffer* buf,
                           Timestamp receive_time, int32_t len) const {
    if (error_callback_) {
      error_callback_(conn, buf, receive_time, len);
    } else {
      LOG_ERROR << "Invalid length " << len;
      if (conn) {
        conn->Shutdown();
      }
    }
  }

  StringMessageCallback message_callback_;
  int32_t max_message_length_;
  ErrorCallback error_callback_;
};

}  // namespace te::net
