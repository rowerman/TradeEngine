#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <type_traits>

#include <te/sbe/endian.h>
#include <te/sbe/status.h>

namespace te::sbe {

inline constexpr std::size_t kBatchFrameEntryLengthPrefixBytes = 4;
inline constexpr std::size_t kDefaultMaxBatchEntryBytes = 16U * 1024U * 1024U;

template <Endianness Order = Endianness::kLittle>
class BatchFrameWriter {
public:
    static constexpr std::size_t kEntryLengthPrefixBytes = kBatchFrameEntryLengthPrefixBytes;
    static constexpr std::size_t kDefaultMaxEntryBytes = kDefaultMaxBatchEntryBytes;

    explicit BatchFrameWriter(std::span<std::byte> buffer) noexcept : buffer_(buffer) {}

    [[nodiscard]] CodecStatus Append(
        std::span<const std::byte> message,
        std::size_t max_entry_bytes = kDefaultMaxEntryBytes) noexcept {
        if (message.size() > max_entry_bytes ||
            message.size() > static_cast<std::size_t>(
                                 std::numeric_limits<std::uint32_t>::max())) {
            return CodecStatus::kInvalidLength;
        }
        if (Remaining() < kEntryLengthPrefixBytes ||
            message.size() > Remaining() - kEntryLengthPrefixBytes) {
            return CodecStatus::kOverflow;
        }
        if (!message.empty() && message.data() == nullptr) {
            return CodecStatus::kInvalidLength;
        }

        std::byte* const dst = buffer_.data() + offset_;
        StoreUnaligned<std::uint32_t, Order>(
            dst, static_cast<std::uint32_t>(message.size()));
        if (!message.empty()) {
            std::memcpy(dst + kEntryLengthPrefixBytes, message.data(),
                        message.size());
        }
        offset_ += kEntryLengthPrefixBytes + message.size();
        ++count_;
        return CodecStatus::kOk;
    }

    template <typename EncoderFn>
    [[nodiscard]] CodecStatus AppendEncoded(
        EncoderFn&& fn,
        std::size_t max_entry_bytes = kDefaultMaxEntryBytes) noexcept {
        static_assert(
            std::is_nothrow_invocable_r_v<CodecStatus, EncoderFn&,
                                          std::span<std::byte>, std::size_t*>,
            "EncoderFn must be noexcept-invocable as (span<byte>, size_t*) -> CodecStatus");
        if (Remaining() < kEntryLengthPrefixBytes) {
            return CodecStatus::kOverflow;
        }

        const std::span<std::byte> slot =
            buffer_.subspan(offset_ + kEntryLengthPrefixBytes);
        std::size_t written_bytes = 0;
        const CodecStatus status = fn(slot, &written_bytes);
        if (status != CodecStatus::kOk) {
            return status;
        }
        if (written_bytes > max_entry_bytes ||
            written_bytes > static_cast<std::size_t>(
                                std::numeric_limits<std::uint32_t>::max())) {
            return CodecStatus::kInvalidLength;
        }
        if (written_bytes > slot.size()) {
            return CodecStatus::kOverflow;
        }

        StoreUnaligned<std::uint32_t, Order>(
            buffer_.data() + offset_, static_cast<std::uint32_t>(written_bytes));
        offset_ += kEntryLengthPrefixBytes + written_bytes;
        ++count_;
        return CodecStatus::kOk;
    }

    [[nodiscard]] std::size_t WrittenBytes() const noexcept { return offset_; }
    [[nodiscard]] std::size_t Remaining() const noexcept {
        return buffer_.size() - offset_;
    }
    [[nodiscard]] std::size_t Count() const noexcept { return count_; }
    [[nodiscard]] std::span<const std::byte> Data() const noexcept {
        return buffer_.first(offset_);
    }

    void Reset() noexcept {
        offset_ = 0;
        count_ = 0;
    }

private:
    std::span<std::byte> buffer_{};
    std::size_t offset_{0};
    std::size_t count_{0};
};

template <Endianness Order = Endianness::kLittle>
class BatchFrameReader {
public:
    static constexpr std::size_t kEntryLengthPrefixBytes = kBatchFrameEntryLengthPrefixBytes;
    static constexpr std::size_t kDefaultMaxEntryBytes = kDefaultMaxBatchEntryBytes;

    explicit BatchFrameReader(
        std::span<const std::byte> buffer,
        std::size_t max_entry_bytes = kDefaultMaxEntryBytes) noexcept
        : buffer_(buffer), max_entry_bytes_(max_entry_bytes) {}

    [[nodiscard]] bool HasNext() const noexcept {
        return offset_ < buffer_.size();
    }

    [[nodiscard]] CodecStatus Next(
        std::span<const std::byte>* out_message) noexcept {
        if (out_message == nullptr) {
            return CodecStatus::kInvalidLength;
        }
        if (Remaining() < kEntryLengthPrefixBytes) {
            return CodecStatus::kTruncated;
        }
        const std::size_t entry_length = static_cast<std::size_t>(
            LoadUnaligned<std::uint32_t, Order>(buffer_.data() + offset_));
        if (entry_length > max_entry_bytes_) {
            return CodecStatus::kInvalidLength;
        }
        if (entry_length > Remaining() - kEntryLengthPrefixBytes) {
            return CodecStatus::kTruncated;
        }

        *out_message =
            buffer_.subspan(offset_ + kEntryLengthPrefixBytes, entry_length);
        offset_ += kEntryLengthPrefixBytes + entry_length;
        return CodecStatus::kOk;
    }

    [[nodiscard]] std::size_t Offset() const noexcept { return offset_; }
    [[nodiscard]] std::size_t Remaining() const noexcept {
        return buffer_.size() - offset_;
    }

    void Reset() noexcept { offset_ = 0; }

private:
    std::span<const std::byte> buffer_{};
    std::size_t offset_{0};
    std::size_t max_entry_bytes_{kDefaultMaxEntryBytes};
};

template <Endianness Order = Endianness::kLittle>
struct BatchFrameCodec {
    using Writer = BatchFrameWriter<Order>;
    using Reader = BatchFrameReader<Order>;

    static constexpr std::size_t kEntryLengthPrefixBytes = kBatchFrameEntryLengthPrefixBytes;
    static constexpr std::size_t kDefaultMaxEntryBytes = kDefaultMaxBatchEntryBytes;
};

}  // namespace te::sbe
