#pragma once

#include "te/net/buffer.h"
#include "te/net/callbacks.h"
#include "te/net/tcp_connection.h"
#include "te/rpc/protocol.h"
#include "te/rpc/types.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <utility>

namespace te::rpc {

std::uint32_t ComputeCrc32c(
    const std::uint8_t* data,
    std::size_t size,
    std::uint32_t init = 0) noexcept;

std::uint32_t ComputeFrameCrc32c(
    std::span<const std::uint8_t, kFrameHeaderSize> wire_header,
    std::string_view payload) noexcept;

enum class DecodeStatus {
    kOk,
    kNeedMoreData,
    kInvalidLength,
    kBadMagic,
    kUnsupportedVersion,
    kUnknownFlags,
    kNonZeroReserved,
    kInvalidRequestStatus,
    kCrcMismatch,
};

constexpr RpcStatus ToRpcStatus(DecodeStatus status) noexcept {
    switch (status) {
        case DecodeStatus::kOk:
        case DecodeStatus::kNeedMoreData:
            return RpcStatus::kOk;
        case DecodeStatus::kCrcMismatch:
            return RpcStatus::kCrcMismatch;
        case DecodeStatus::kInvalidLength:
        case DecodeStatus::kBadMagic:
        case DecodeStatus::kUnsupportedVersion:
        case DecodeStatus::kUnknownFlags:
        case DecodeStatus::kNonZeroReserved:
        case DecodeStatus::kInvalidRequestStatus:
            return RpcStatus::kProtocolError;
    }
    return RpcStatus::kProtocolError;
}

constexpr bool ShouldForceClose(DecodeStatus status) noexcept {
    return status != DecodeStatus::kOk &&
           status != DecodeStatus::kNeedMoreData;
}

class RpcCodec {
 public:
    // Throws std::invalid_argument unless max_frame_size is between
    // kFrameHeaderSize and kMaxFrameSize, inclusive.
    explicit RpcCodec(std::size_t max_frame_size = kMaxFrameSize);

    std::size_t MaxFrameSize() const noexcept { return max_frame_size_; }

    // Protocol magic, version, flags, and status are not validated here.
    // Returns false if out is null, payload exceeds max_frame_size_, or
    // header.reserved is non-zero.
    bool Encode(
        const RpcFrameHeader& header,
        std::string_view payload,
        te::net::Buffer* out) const;

    // on_frame must not re-entrantly mutate buf with Retrieve, RetrieveAll, or
    // Append. payload remains valid only for the duration of on_frame.
    template <typename FrameCallback, typename ErrorCallback>
    DecodeStatus Decode(
        te::net::Buffer* buf,
        FrameCallback&& on_frame,
        ErrorCallback&& on_error) const {
        return DecodeFrames(
            buf,
            std::forward<FrameCallback>(on_frame),
            std::forward<ErrorCallback>(on_error),
            []() noexcept { return false; });
    }

    template <typename FrameCallback>
    DecodeStatus Decode(
        te::net::Buffer* buf,
        FrameCallback&& on_frame) const {
        return Decode(
            buf,
            std::forward<FrameCallback>(on_frame),
            [](DecodeStatus) noexcept {});
    }

    // Protocol and CRC errors force-close the connection before returning.
    template <typename FrameCallback>
    DecodeStatus OnMessage(
        const te::net::TcpConnectionPtr& connection,
        te::net::Buffer* buf,
        FrameCallback&& on_frame) const {
        return DecodeFrames(
            buf,
            std::forward<FrameCallback>(on_frame),
            [&connection](DecodeStatus status) {
                if (ShouldForceClose(status) && connection) {
                    connection->ForceClose();
                }
            },
            [&connection]() noexcept {
                return connection && !connection->Connected();
            });
    }

 private:
    template <typename FrameCallback,
              typename ErrorCallback,
              typename StopPredicate>
    DecodeStatus DecodeFrames(
        te::net::Buffer* buf,
        FrameCallback&& on_frame,
        ErrorCallback&& on_error,
        StopPredicate&& should_stop) const {
        if (buf == nullptr) {
            constexpr DecodeStatus status = DecodeStatus::kInvalidLength;
            on_error(status);
            return status;
        }

        for (;;) {
            RpcFrameHeader header{};
            std::string_view payload;
            const DecodeStatus status = DecodeOne(buf, &header, &payload);
            if (status == DecodeStatus::kNeedMoreData) {
                return status;
            }
            if (status != DecodeStatus::kOk) {
                on_error(status);
                return status;
            }

            const std::size_t frame_bytes =
                kFrameLengthPrefixSize + kFrameHeaderSize +
                payload.size();
            struct FrameRetrieveGuard {
                te::net::Buffer* buffer;
                std::size_t bytes;

                ~FrameRetrieveGuard() {
                    buffer->Retrieve(bytes);
                }
            } retrieve_frame{buf, frame_bytes};

            on_frame(header, payload);
            if (should_stop()) {
                return DecodeStatus::kNeedMoreData;
            }
        }
    }
    DecodeStatus DecodeOne(
        te::net::Buffer* buf,
        RpcFrameHeader* out_header,
        std::string_view* out_payload) const noexcept;

    std::size_t max_frame_size_;
};

}  // namespace te::rpc
