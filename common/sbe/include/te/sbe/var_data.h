#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string_view>
#include <type_traits>

#include <te/sbe/endian.h>
#include <te/sbe/fixed_block.h>
#include <te/sbe/status.h>

namespace te::sbe {

inline constexpr std::size_t kDefaultMaxVarDataLength =
    std::numeric_limits<std::size_t>::max();

// Zero-copy reader for a length-prefixed variable-length byte slot. The
// LengthType prefix (2B or 4B) is decoded with the configured byte order; the
// payload view aliases the cursor's backing buffer.
template <typename LengthType = std::uint32_t,
          Endianness Order = Endianness::kLittle>
class VarDataReader {
    static_assert(std::is_same_v<LengthType, std::uint16_t> ||
                      std::is_same_v<LengthType, std::uint32_t>,
                  "VarDataReader LengthType must be std::uint16_t or std::uint32_t");

public:
    static constexpr std::size_t kLengthPrefixBytes = sizeof(LengthType);

    VarDataReader() noexcept = default;

    explicit VarDataReader(
        DecoderCursor<Order>& cursor,
        std::size_t max_var_data_length = kDefaultMaxVarDataLength) noexcept
        : cursor_(&cursor), max_var_data_length_(max_var_data_length) {}

    [[nodiscard]] static CodecStatus Read(
        DecoderCursor<Order>& cursor, std::span<const std::byte>* out,
        std::size_t max_var_data_length = kDefaultMaxVarDataLength) noexcept {
        if (out == nullptr || cursor.IsInBlock()) {
            return CodecStatus::kInvalidLength;
        }
        const std::size_t remaining = cursor.Remaining();
        if (remaining < sizeof(LengthType)) {
            return CodecStatus::kTruncated;
        }

        const LengthType len =
            LoadUnaligned<LengthType, Order>(cursor.RemainingSpan().data());
        const std::size_t payload_len = static_cast<std::size_t>(len);
        if (payload_len > max_var_data_length) {
            return CodecStatus::kInvalidLength;
        }
        // Subtraction form keeps the check safe against 32-bit wrap when len
        // is UINT32_MAX / UINT16_MAX.
        const std::size_t payload_available = remaining - sizeof(LengthType);
        if (payload_len > payload_available) {
            return CodecStatus::kTruncated;
        }

        const std::span<const std::byte> payload =
            cursor.RemainingSpan().subspan(sizeof(LengthType), payload_len);

        const CodecStatus advance_status =
            cursor.Advance(sizeof(LengthType) + payload_len);
        if (advance_status != CodecStatus::kOk) {
            return advance_status;
        }

        *out = payload;
        return CodecStatus::kOk;
    }

    [[nodiscard]] static CodecStatus ReadString(
        DecoderCursor<Order>& cursor, std::string_view* out,
        std::size_t max_var_data_length = kDefaultMaxVarDataLength) noexcept {
        if (out == nullptr) {
            return CodecStatus::kInvalidLength;
        }
        std::span<const std::byte> bytes{};
        const CodecStatus status = Read(cursor, &bytes, max_var_data_length);
        if (status != CodecStatus::kOk) {
            return status;
        }
        if (bytes.empty()) {
            *out = std::string_view{};
        } else {
            *out = std::string_view{
                reinterpret_cast<const char*>(bytes.data()), bytes.size()};
        }
        return CodecStatus::kOk;
    }

    [[nodiscard]] CodecStatus Read(
        std::span<const std::byte>* out) noexcept {
        if (cursor_ == nullptr) {
            return CodecStatus::kInvalidLength;
        }
        return Read(*cursor_, out, max_var_data_length_);
    }

    [[nodiscard]] CodecStatus ReadString(std::string_view* out) noexcept {
        if (cursor_ == nullptr) {
            return CodecStatus::kInvalidLength;
        }
        return ReadString(*cursor_, out, max_var_data_length_);
    }

private:
    DecoderCursor<Order>* cursor_{nullptr};
    std::size_t max_var_data_length_{kDefaultMaxVarDataLength};
};

// Length-prefixed variable-length byte slot writer. All validation happens
// before any byte is touched so a failed write never pollutes the buffer or
// advances the cursor.
template <typename LengthType = std::uint32_t,
          Endianness Order = Endianness::kLittle>
class VarDataWriter {
    static_assert(std::is_same_v<LengthType, std::uint16_t> ||
                      std::is_same_v<LengthType, std::uint32_t>,
                  "VarDataWriter LengthType must be std::uint16_t or std::uint32_t");

public:
    static constexpr std::size_t kLengthPrefixBytes = sizeof(LengthType);

    VarDataWriter() noexcept = default;

    explicit VarDataWriter(
        EncoderCursor<Order>& cursor,
        std::size_t max_var_data_length = kDefaultMaxVarDataLength) noexcept
        : cursor_(&cursor), max_var_data_length_(max_var_data_length) {}

    [[nodiscard]] static CodecStatus Write(
        EncoderCursor<Order>& cursor, std::span<const std::byte> data,
        std::size_t max_var_data_length = kDefaultMaxVarDataLength) noexcept {
        if (cursor.IsInBlock()) {
            return CodecStatus::kInvalidLength;
        }
        if (data.size() >
            static_cast<std::size_t>(std::numeric_limits<LengthType>::max())) {
            return CodecStatus::kOverflow;
        }
        if (data.size() > max_var_data_length) {
            return CodecStatus::kOverflow;
        }
        const std::size_t remaining = cursor.Remaining();
        if (remaining < sizeof(LengthType) ||
            data.size() > remaining - sizeof(LengthType)) {
            return CodecStatus::kOverflow;
        }

        const std::span<std::byte> slot = cursor.RemainingSpan();
        StoreUnaligned<LengthType, Order>(
            slot.data(), static_cast<LengthType>(data.size()));
        if (!data.empty()) {
            std::memcpy(slot.data() + sizeof(LengthType), data.data(),
                        data.size());
        }
        const CodecStatus advance_status =
            cursor.Advance(sizeof(LengthType) + data.size());
        if (advance_status != CodecStatus::kOk) {
            return advance_status;
        }
        return CodecStatus::kOk;
    }

    [[nodiscard]] static CodecStatus WriteString(
        EncoderCursor<Order>& cursor, std::string_view text,
        std::size_t max_var_data_length = kDefaultMaxVarDataLength) noexcept {
        if (text.empty()) {
            return Write(cursor, std::span<const std::byte>{},
                         max_var_data_length);
        }
        const std::span<const std::byte> bytes{
            reinterpret_cast<const std::byte*>(text.data()), text.size()};
        return Write(cursor, bytes, max_var_data_length);
    }

    [[nodiscard]] CodecStatus Write(
        std::span<const std::byte> data) noexcept {
        if (cursor_ == nullptr) {
            return CodecStatus::kInvalidLength;
        }
        return Write(*cursor_, data, max_var_data_length_);
    }

    [[nodiscard]] CodecStatus WriteString(std::string_view text) noexcept {
        if (cursor_ == nullptr) {
            return CodecStatus::kInvalidLength;
        }
        return WriteString(*cursor_, text, max_var_data_length_);
    }

private:
    EncoderCursor<Order>* cursor_{nullptr};
    std::size_t max_var_data_length_{kDefaultMaxVarDataLength};
};

template <Endianness Order = Endianness::kLittle>
using VarDataReader16 = VarDataReader<std::uint16_t, Order>;

template <Endianness Order = Endianness::kLittle>
using VarDataReader32 = VarDataReader<std::uint32_t, Order>;

template <Endianness Order = Endianness::kLittle>
using VarDataWriter16 = VarDataWriter<std::uint16_t, Order>;

template <Endianness Order = Endianness::kLittle>
using VarDataWriter32 = VarDataWriter<std::uint32_t, Order>;

}  // namespace te::sbe
