#pragma once

#include <algorithm>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string_view>

#include <te/sbe/endian.h>
#include <te/sbe/fixed_block.h>
#include <te/sbe/status.h>

namespace te::sbe {

enum class RoundingMode : std::uint8_t {
    kTruncateTowardZero,
    kRoundHalfAwayFromZero,
};

template <std::size_t Offset, typename T, std::uint16_t SinceVersion = 0,
          T DefaultValue = T{}>
struct FieldDesc {
    static_assert(detail::SupportedScalar<T>,
                  "FieldDesc requires a supported scalar field type");
    using ValueType = T;
    static constexpr std::size_t kOffset = Offset;
    static constexpr std::uint16_t kSinceVersion = SinceVersion;
    static constexpr std::size_t kSize = sizeof(T);
    static constexpr T kDefaultValue = DefaultValue;
};

template <typename Field, Endianness Order>
[[nodiscard]] CodecStatus ReadField(const FixedBlockReader<Order>& block,
                                    typename Field::ValueType* out) noexcept {
    static_assert(Field::kSize == sizeof(typename Field::ValueType),
                  "FieldDesc size must match its value type");
    return block.template ReadScalar<typename Field::ValueType>(
        Field::kOffset, Field::kSinceVersion, Field::kDefaultValue, out);
}

template <typename Field, Endianness Order>
[[nodiscard]] CodecStatus ReadField(const DecoderCursor<Order>& cursor,
                                    typename Field::ValueType* out) noexcept {
    if (!cursor.IsInBlock()) {
        return CodecStatus::kInvalidLength;
    }
    return ReadField<Field, Order>(cursor.CurrentBlock(), out);
}

template <typename Field, Endianness Order>
[[nodiscard]] CodecStatus WriteField(FixedBlockWriter<Order>& block,
                                     typename Field::ValueType value) noexcept {
    static_assert(Field::kSize == sizeof(typename Field::ValueType),
                  "FieldDesc size must match its value type");
    return block.template WriteScalar<typename Field::ValueType>(Field::kOffset, value);
}

template <typename Field, Endianness Order>
[[nodiscard]] CodecStatus WriteField(EncoderCursor<Order>& cursor,
                                     typename Field::ValueType value) noexcept {
    static_assert(Field::kSize == sizeof(typename Field::ValueType),
                  "FieldDesc size must match its value type");
    return cursor.template WriteScalar<typename Field::ValueType>(Field::kOffset, value);
}

template <Endianness Order>
[[nodiscard]] CodecStatus ReadFixedAscii(const FixedBlockReader<Order>& block,
                                         std::size_t offset, std::size_t len,
                                         std::uint16_t since_version,
                                         std::string_view* out) noexcept {
    if (out == nullptr) {
        return CodecStatus::kInvalidLength;
    }
    if (block.ActingVersion() < since_version) {
        *out = std::string_view{};
        return CodecStatus::kOk;
    }
    std::span<const std::byte> bytes{};
    const CodecStatus status = block.ReadBytes(offset, len, &bytes);
    if (status != CodecStatus::kOk) {
        return status;
    }
    if (bytes.empty()) {
        *out = std::string_view{};
        return CodecStatus::kOk;
    }
    const char* chars = reinterpret_cast<const char*>(bytes.data());
    std::size_t size = bytes.size();
    while (size > 0 && (chars[size - 1] == '\0' || chars[size - 1] == ' ')) {
        --size;
    }
    *out = std::string_view{chars, size};
    return CodecStatus::kOk;
}

template <Endianness Order>
[[nodiscard]] CodecStatus ReadFixedAscii(const FixedBlockReader<Order>& block,
                                         std::size_t offset, std::size_t len,
                                         std::string_view* out) noexcept {
    return ReadFixedAscii(block, offset, len, 0, out);
}

template <Endianness Order>
[[nodiscard]] CodecStatus ReadFixedAscii(const DecoderCursor<Order>& cursor,
                                         std::size_t offset, std::size_t len,
                                         std::uint16_t since_version,
                                         std::string_view* out) noexcept {
    if (!cursor.IsInBlock()) {
        return CodecStatus::kInvalidLength;
    }
    return ReadFixedAscii(cursor.CurrentBlock(), offset, len, since_version, out);
}

template <Endianness Order>
[[nodiscard]] CodecStatus ReadFixedAscii(const DecoderCursor<Order>& cursor,
                                         std::size_t offset, std::size_t len,
                                         std::string_view* out) noexcept {
    return ReadFixedAscii(cursor, offset, len, 0, out);
}

namespace detail {

template <Endianness Order>
[[nodiscard]] CodecStatus WriteFixedAsciiImpl(FixedBlockWriter<Order> block,
                                              std::size_t offset, std::size_t len,
                                              std::string_view value,
                                              char pad) noexcept {
    const std::size_t total = block.BlockLength();
    if (offset > total || len > total - offset) {
        return CodecStatus::kOverflow;
    }
    if (value.size() > len) {
        return CodecStatus::kOverflow;
    }
    const CodecStatus status = block.WriteBytes(
        offset,
        std::span<const std::byte>{reinterpret_cast<const std::byte*>(value.data()),
                                   value.size()});
    if (status != CodecStatus::kOk) {
        return status;
    }
    const std::byte pad_byte = static_cast<std::byte>(static_cast<unsigned char>(pad));
    std::span<std::byte> tail =
        block.Bytes().subspan(offset + value.size(), len - value.size());
    std::fill(tail.begin(), tail.end(), pad_byte);
    return CodecStatus::kOk;
}

}  // namespace detail

template <Endianness Order>
[[nodiscard]] CodecStatus WriteFixedAscii(FixedBlockWriter<Order>& block,
                                          std::size_t offset, std::size_t len,
                                          std::string_view value,
                                          char pad = '\0') noexcept {
    return detail::WriteFixedAsciiImpl(block, offset, len, value, pad);
}

template <Endianness Order>
[[nodiscard]] CodecStatus WriteFixedAscii(EncoderCursor<Order>& cursor,
                                          std::size_t offset, std::size_t len,
                                          std::string_view value,
                                          char pad = '\0') noexcept {
    if (!cursor.IsInBlock()) {
        return CodecStatus::kInvalidLength;
    }
    return detail::WriteFixedAsciiImpl(cursor.CurrentBlock(), offset, len, value, pad);
}

namespace detail {

__extension__ using Int128 = __int128;

// Precondition: denominator != 0 and |denominator| <= 2^63 (guaranteed by ScaledDecimal).
[[nodiscard]] inline Int128 DivideRounded(Int128 numerator, Int128 denominator,
                                          RoundingMode mode) noexcept {
    Int128 quotient = numerator / denominator;
    if (mode == RoundingMode::kRoundHalfAwayFromZero) {
        const Int128 remainder = numerator % denominator;
        if (remainder != 0) {
            const Int128 abs_remainder = remainder < 0 ? -remainder : remainder;
            const Int128 abs_denominator =
                denominator < 0 ? -denominator : denominator;
            if (abs_remainder * 2 >= abs_denominator) {
                const bool negative = (numerator < 0) != (denominator < 0);
                quotient += negative ? -1 : 1;
            }
        }
    }
    return quotient;
}

}  // namespace detail

template <std::int64_t Scale>
class ScaledDecimal {
public:
    static_assert(Scale > 0, "ScaledDecimal requires a positive scale");

    using ValueType = ScaledDecimal;

    static constexpr std::int64_t kScale = Scale;

    constexpr explicit ScaledDecimal(std::int64_t mantissa = 0) noexcept
        : mantissa_(mantissa) {}

    [[nodiscard]] constexpr std::int64_t RawMantissa() const noexcept {
        return mantissa_;
    }

    [[nodiscard]] static constexpr std::int64_t ScaleFactor() noexcept { return Scale; }

    [[nodiscard]] double ToDouble() const noexcept {
        return static_cast<double>(mantissa_) / static_cast<double>(Scale);
    }

    [[nodiscard]] static CodecStatus FromInt(std::int64_t integer,
                                             ScaledDecimal* out) noexcept {
        if (out == nullptr) {
            return CodecStatus::kInvalidLength;
        }
        std::int64_t mantissa = 0;
        if (__builtin_mul_overflow(integer, Scale, &mantissa)) {
            return CodecStatus::kOverflow;
        }
        *out = ScaledDecimal{mantissa};
        return CodecStatus::kOk;
    }

    [[nodiscard]] CodecStatus CheckedAdd(ScaledDecimal other,
                                         ScaledDecimal* out) const noexcept {
        if (out == nullptr) {
            return CodecStatus::kInvalidLength;
        }
        std::int64_t result = 0;
        if (__builtin_add_overflow(mantissa_, other.mantissa_, &result)) {
            return CodecStatus::kOverflow;
        }
        *out = ScaledDecimal{result};
        return CodecStatus::kOk;
    }

    [[nodiscard]] CodecStatus CheckedSub(ScaledDecimal other,
                                         ScaledDecimal* out) const noexcept {
        if (out == nullptr) {
            return CodecStatus::kInvalidLength;
        }
        std::int64_t result = 0;
        if (__builtin_sub_overflow(mantissa_, other.mantissa_, &result)) {
            return CodecStatus::kOverflow;
        }
        *out = ScaledDecimal{result};
        return CodecStatus::kOk;
    }

    // Saturating addition (clamps to [INT64_MIN, INT64_MAX] on overflow; use CheckedAdd to detect).
    [[nodiscard]] ScaledDecimal operator+(ScaledDecimal other) const noexcept {
        ScaledDecimal out{};
        if (CheckedAdd(other, &out) == CodecStatus::kOk) {
            return out;
        }
        return ScaledDecimal{mantissa_ < 0 ? std::numeric_limits<std::int64_t>::min()
                                           : std::numeric_limits<std::int64_t>::max()};
    }

    // Saturating subtraction (clamps to [INT64_MIN, INT64_MAX] on overflow; use CheckedSub to detect).
    [[nodiscard]] ScaledDecimal operator-(ScaledDecimal other) const noexcept {
        ScaledDecimal out{};
        if (CheckedSub(other, &out) == CodecStatus::kOk) {
            return out;
        }
        return ScaledDecimal{other.mantissa_ > 0
                                 ? std::numeric_limits<std::int64_t>::min()
                                 : std::numeric_limits<std::int64_t>::max()};
    }

    [[nodiscard]] CodecStatus CheckedMul(
        ScaledDecimal other, ScaledDecimal* out,
        RoundingMode mode = RoundingMode::kTruncateTowardZero) const noexcept {
        if (out == nullptr) {
            return CodecStatus::kInvalidLength;
        }
        const Int128 product =
            static_cast<Int128>(mantissa_) * static_cast<Int128>(other.mantissa_);
        const Int128 quotient =
            detail::DivideRounded(product, static_cast<Int128>(Scale), mode);
        if (quotient < static_cast<Int128>(std::numeric_limits<std::int64_t>::min()) ||
            quotient > static_cast<Int128>(std::numeric_limits<std::int64_t>::max())) {
            return CodecStatus::kOverflow;
        }
        *out = ScaledDecimal{static_cast<std::int64_t>(quotient)};
        return CodecStatus::kOk;
    }

    [[nodiscard]] CodecStatus CheckedDiv(
        ScaledDecimal other, ScaledDecimal* out,
        RoundingMode mode = RoundingMode::kTruncateTowardZero) const noexcept {
        if (out == nullptr) {
            return CodecStatus::kInvalidLength;
        }
        if (other.mantissa_ == 0) {
            return CodecStatus::kDivideByZero;
        }
        const Int128 numerator =
            static_cast<Int128>(mantissa_) * static_cast<Int128>(Scale);
        const Int128 quotient =
            detail::DivideRounded(numerator, static_cast<Int128>(other.mantissa_), mode);
        if (quotient < static_cast<Int128>(std::numeric_limits<std::int64_t>::min()) ||
            quotient > static_cast<Int128>(std::numeric_limits<std::int64_t>::max())) {
            return CodecStatus::kOverflow;
        }
        *out = ScaledDecimal{static_cast<std::int64_t>(quotient)};
        return CodecStatus::kOk;
    }

    [[nodiscard]] bool operator==(const ScaledDecimal&) const noexcept = default;
    [[nodiscard]] auto operator<=>(const ScaledDecimal&) const noexcept = default;

private:
    using Int128 = detail::Int128;

    std::int64_t mantissa_{0};
};

template <typename Decimal, Endianness Order>
[[nodiscard]] CodecStatus ReadDecimal(const FixedBlockReader<Order>& block,
                                      std::size_t offset, Decimal* out) noexcept {
    if (out == nullptr) {
        return CodecStatus::kInvalidLength;
    }
    std::int64_t raw = 0;
    const CodecStatus status =
        block.template ReadScalar<std::int64_t>(offset, 0, 0, &raw);
    if (status != CodecStatus::kOk) {
        return status;
    }
    *out = Decimal{raw};
    return CodecStatus::kOk;
}

template <typename Decimal, Endianness Order>
[[nodiscard]] CodecStatus ReadDecimal(const FixedBlockReader<Order>& block,
                                      std::size_t offset, std::uint16_t since_version,
                                      Decimal default_value, Decimal* out) noexcept {
    if (out == nullptr) {
        return CodecStatus::kInvalidLength;
    }
    std::int64_t raw = 0;
    const CodecStatus status = block.template ReadScalar<std::int64_t>(
        offset, since_version, default_value.RawMantissa(), &raw);
    if (status != CodecStatus::kOk) {
        return status;
    }
    *out = Decimal{raw};
    return CodecStatus::kOk;
}

template <typename Decimal, Endianness Order>
[[nodiscard]] CodecStatus ReadDecimal(const DecoderCursor<Order>& cursor,
                                      std::size_t offset, Decimal* out) noexcept {
    if (!cursor.IsInBlock()) {
        return CodecStatus::kInvalidLength;
    }
    return ReadDecimal<Decimal, Order>(cursor.CurrentBlock(), offset, out);
}

template <typename Decimal, Endianness Order>
[[nodiscard]] CodecStatus ReadDecimal(const DecoderCursor<Order>& cursor,
                                      std::size_t offset, std::uint16_t since_version,
                                      Decimal default_value, Decimal* out) noexcept {
    if (!cursor.IsInBlock()) {
        return CodecStatus::kInvalidLength;
    }
    return ReadDecimal<Decimal, Order>(cursor.CurrentBlock(), offset, since_version,
                                       default_value, out);
}

template <typename Decimal, Endianness Order>
[[nodiscard]] CodecStatus WriteDecimal(FixedBlockWriter<Order>& block,
                                       std::size_t offset, Decimal value) noexcept {
    return block.template WriteScalar<std::int64_t>(offset, value.RawMantissa());
}

template <typename Decimal, Endianness Order>
[[nodiscard]] CodecStatus WriteDecimal(EncoderCursor<Order>& cursor,
                                       std::size_t offset, Decimal value) noexcept {
    if (!cursor.IsInBlock()) {
        return CodecStatus::kInvalidLength;
    }
    return cursor.template WriteScalar<std::int64_t>(offset, value.RawMantissa());
}

}  // namespace te::sbe
