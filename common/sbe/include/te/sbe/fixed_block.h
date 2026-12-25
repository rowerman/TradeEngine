#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

#include <te/sbe/endian.h>
#include <te/sbe/message_header.h>
#include <te/sbe/status.h>

namespace te::sbe {

template <Endianness Order = Endianness::kLittle>
class FixedBlockReader {
public:
    FixedBlockReader() noexcept = default;

    FixedBlockReader(std::span<const std::byte> block,
                     std::uint16_t acting_version = 0) noexcept
        : block_(block), acting_version_(acting_version) {}

    [[nodiscard]] std::size_t BlockLength() const noexcept { return block_.size(); }
    [[nodiscard]] std::uint16_t ActingVersion() const noexcept { return acting_version_; }
    [[nodiscard]] std::span<const std::byte> Bytes() const noexcept { return block_; }

    template <typename T>
        requires detail::SupportedScalar<T>
    [[nodiscard]] CodecStatus ReadScalar(std::size_t offset, std::uint16_t since_version,
                                         T default_value, T* out) const noexcept {
        if (out == nullptr) {
            return CodecStatus::kInvalidLength;
        }
        if (acting_version_ < since_version) {
            *out = default_value;
            return CodecStatus::kOk;
        }
        if (offset > block_.size() || sizeof(T) > block_.size() - offset) {
            return CodecStatus::kTruncated;
        }
        *out = LoadUnaligned<T, Order>(block_.data() + offset);
        return CodecStatus::kOk;
    }

    template <typename T>
        requires detail::SupportedScalar<T>
    [[nodiscard]] CodecStatus ReadScalar(std::size_t offset, T* out) const noexcept {
        return ReadScalar<T>(offset, 0, T{}, out);
    }

    [[nodiscard]] CodecStatus ReadBytes(std::size_t offset, std::size_t len,
                                        std::span<const std::byte>* out) const noexcept {
        if (out == nullptr) {
            return CodecStatus::kInvalidLength;
        }
        if (offset > block_.size() || len > block_.size() - offset) {
            return CodecStatus::kTruncated;
        }
        *out = block_.subspan(offset, len);
        return CodecStatus::kOk;
    }

private:
    std::span<const std::byte> block_{};
    std::uint16_t acting_version_{0};
};

template <Endianness Order = Endianness::kLittle>
class FixedBlockWriter {
public:
    FixedBlockWriter() noexcept = default;

    explicit FixedBlockWriter(std::span<std::byte> block) noexcept : block_(block) {}

    [[nodiscard]] std::size_t BlockLength() const noexcept { return block_.size(); }
    [[nodiscard]] std::span<std::byte> Bytes() const noexcept { return block_; }

    template <typename T>
        requires detail::SupportedScalar<T>
    [[nodiscard]] CodecStatus WriteScalar(std::size_t offset, T value) noexcept {
        if (offset > block_.size() || sizeof(T) > block_.size() - offset) {
            return CodecStatus::kOverflow;
        }
        StoreUnaligned<T, Order>(block_.data() + offset, value);
        return CodecStatus::kOk;
    }

    [[nodiscard]] CodecStatus WriteBytes(std::size_t offset,
                                         std::span<const std::byte> src) noexcept {
        if (offset > block_.size() || src.size() > block_.size() - offset) {
            return CodecStatus::kOverflow;
        }
        if (!src.empty()) {
            std::memcpy(block_.data() + offset, src.data(), src.size());
        }
        return CodecStatus::kOk;
    }

    void ZeroFill() noexcept { std::fill(block_.begin(), block_.end(), std::byte{0}); }

private:
    std::span<std::byte> block_{};
};

template <Endianness Order = Endianness::kLittle>
class DecoderCursor {
public:
    explicit DecoderCursor(std::span<const std::byte> buffer) noexcept : buffer_(buffer) {}

    [[nodiscard]] std::size_t Position() const noexcept { return pos_; }

    [[nodiscard]] std::size_t Remaining() const noexcept { return buffer_.size() - pos_; }

    [[nodiscard]] std::span<const std::byte> RemainingSpan() const noexcept {
        return buffer_.subspan(pos_);
    }

    [[nodiscard]] bool IsInBlock() const noexcept { return in_block_; }

    [[nodiscard]] CodecStatus ReadHeader(MessageHeader* out) noexcept {
        if (in_block_) {
            return CodecStatus::kInvalidLength;
        }
        const CodecStatus status = DecodeMessageHeader<Order>(RemainingSpan(), out);
        if (status != CodecStatus::kOk) {
            return status;
        }
        pos_ += MessageHeader::kEncodedBytes;
        return CodecStatus::kOk;
    }

    [[nodiscard]] CodecStatus EnterBlock(std::size_t acting_block_len,
                                         std::uint16_t acting_version) noexcept {
        if (in_block_) {
            return CodecStatus::kInvalidLength;
        }
        if (acting_block_len > Remaining()) {
            return CodecStatus::kTruncated;
        }
        active_block_start_ = pos_;
        acting_block_len_ = acting_block_len;
        acting_version_ = acting_version;
        in_block_ = true;
        return CodecStatus::kOk;
    }

    template <typename T>
        requires detail::SupportedScalar<T>
    [[nodiscard]] CodecStatus ReadScalar(std::size_t offset, std::uint16_t since_version,
                                         T default_value, T* out) const noexcept {
        if (!in_block_) {
            return CodecStatus::kInvalidLength;
        }
        return CurrentBlock().template ReadScalar<T>(offset, since_version, default_value, out);
    }

    template <typename T>
        requires detail::SupportedScalar<T>
    [[nodiscard]] CodecStatus ReadScalar(std::size_t offset, T* out) const noexcept {
        if (!in_block_) {
            return CodecStatus::kInvalidLength;
        }
        return CurrentBlock().template ReadScalar<T>(offset, 0, T{}, out);
    }

    [[nodiscard]] CodecStatus ReadBytes(std::size_t offset, std::size_t len,
                                        std::span<const std::byte>* out) const noexcept {
        if (!in_block_) {
            return CodecStatus::kInvalidLength;
        }
        return CurrentBlock().ReadBytes(offset, len, out);
    }

    [[nodiscard]] FixedBlockReader<Order> CurrentBlock() const noexcept {
        return FixedBlockReader<Order>{
            buffer_.subspan(active_block_start_, acting_block_len_), acting_version_};
    }

    [[nodiscard]] CodecStatus FinishBlock() noexcept {
        if (!in_block_) {
            return CodecStatus::kInvalidLength;
        }
        pos_ = active_block_start_ + acting_block_len_;
        active_block_start_ = 0;
        acting_block_len_ = 0;
        acting_version_ = 0;
        in_block_ = false;
        return CodecStatus::kOk;
    }

    [[nodiscard]] CodecStatus SkipBytes(std::size_t n) noexcept {
        if (in_block_) {
            return CodecStatus::kInvalidLength;
        }
        if (n > Remaining()) {
            return CodecStatus::kTruncated;
        }
        pos_ += n;
        return CodecStatus::kOk;
    }

    [[nodiscard]] CodecStatus Advance(std::size_t n) noexcept { return SkipBytes(n); }

private:
    std::span<const std::byte> buffer_{};
    std::size_t pos_{0};
    std::size_t active_block_start_{0};
    std::size_t acting_block_len_{0};
    std::uint16_t acting_version_{0};
    bool in_block_{false};
};

template <Endianness Order = Endianness::kLittle>
class EncoderCursor {
public:
    explicit EncoderCursor(std::span<std::byte> buffer) noexcept : buffer_(buffer) {}

    [[nodiscard]] std::size_t Position() const noexcept { return pos_; }

    [[nodiscard]] std::size_t Remaining() const noexcept { return buffer_.size() - pos_; }

    [[nodiscard]] std::size_t Written() const noexcept { return pos_; }

    [[nodiscard]] std::span<std::byte> RemainingSpan() noexcept {
        return buffer_.subspan(pos_);
    }

    [[nodiscard]] std::span<const std::byte> WrittenSpan() const noexcept {
        return buffer_.subspan(0, pos_);
    }

    [[nodiscard]] bool IsInBlock() const noexcept { return in_block_; }

    [[nodiscard]] CodecStatus WriteHeader(const MessageHeader& header) noexcept {
        if (in_block_) {
            return CodecStatus::kInvalidLength;
        }
        const CodecStatus status =
            EncodeMessageHeader<Order>(header, buffer_.subspan(pos_));
        if (status != CodecStatus::kOk) {
            return status;
        }
        pos_ += MessageHeader::kEncodedBytes;
        return CodecStatus::kOk;
    }

    [[nodiscard]] CodecStatus EnterBlock(std::size_t block_len,
                                         bool zero_fill = false) noexcept {
        if (in_block_) {
            return CodecStatus::kInvalidLength;
        }
        if (block_len > Remaining()) {
            return CodecStatus::kOverflow;
        }
        block_start_ = pos_;
        block_len_ = block_len;
        in_block_ = true;
        if (zero_fill) {
            CurrentBlock().ZeroFill();
        }
        return CodecStatus::kOk;
    }

    template <typename T>
        requires detail::SupportedScalar<T>
    [[nodiscard]] CodecStatus WriteScalar(std::size_t offset, T value) noexcept {
        if (!in_block_) {
            return CodecStatus::kInvalidLength;
        }
        return CurrentBlock().template WriteScalar<T>(offset, value);
    }

    [[nodiscard]] CodecStatus WriteBytes(std::size_t offset,
                                         std::span<const std::byte> src) noexcept {
        if (!in_block_) {
            return CodecStatus::kInvalidLength;
        }
        return CurrentBlock().WriteBytes(offset, src);
    }

    [[nodiscard]] FixedBlockWriter<Order> CurrentBlock() noexcept {
        return FixedBlockWriter<Order>{buffer_.subspan(block_start_, block_len_)};
    }

    [[nodiscard]] CodecStatus FinishBlock() noexcept {
        if (!in_block_) {
            return CodecStatus::kInvalidLength;
        }
        pos_ = block_start_ + block_len_;
        block_start_ = 0;
        block_len_ = 0;
        in_block_ = false;
        return CodecStatus::kOk;
    }

    [[nodiscard]] CodecStatus Advance(std::size_t n) noexcept {
        if (in_block_) {
            return CodecStatus::kInvalidLength;
        }
        if (n > Remaining()) {
            return CodecStatus::kOverflow;
        }
        pos_ += n;
        return CodecStatus::kOk;
    }

private:
    std::span<std::byte> buffer_{};
    std::size_t pos_{0};
    std::size_t block_start_{0};
    std::size_t block_len_{0};
    bool in_block_{false};
};

}  // namespace te::sbe
