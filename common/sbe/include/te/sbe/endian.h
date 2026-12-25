#pragma once

#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <type_traits>

#include <te/sbe/status.h>

namespace te::sbe {

namespace detail {

template <typename T>
constexpr bool IsSupportedScalarImpl() {
    using U = std::remove_cv_t<T>;
    if constexpr (std::is_same_v<U, bool>) {
        return false;
    } else if constexpr (std::is_integral_v<U>) {
        return sizeof(U) == 1 || sizeof(U) == 2 || sizeof(U) == 4 || sizeof(U) == 8;
    } else if constexpr (std::is_same_v<U, std::byte> ||
                         std::is_same_v<U, float> ||
                         std::is_same_v<U, double>) {
        return true;
    } else {
        return false;
    }
}

template <typename T>
inline constexpr bool kIsSupportedScalar = IsSupportedScalarImpl<T>();

template <typename T>
concept SupportedScalar = kIsSupportedScalar<T>;

template <std::size_t Size>
struct UnsignedOfSize {
    static_assert(Size == 1 || Size == 2 || Size == 4 || Size == 8,
                  "te::sbe supports only 1/2/4/8-byte unsigned integers");
};

template <>
struct UnsignedOfSize<1> {
    using type = std::uint8_t;
};

template <>
struct UnsignedOfSize<2> {
    using type = std::uint16_t;
};

template <>
struct UnsignedOfSize<4> {
    using type = std::uint32_t;
};

template <>
struct UnsignedOfSize<8> {
    using type = std::uint64_t;
};

template <typename T>
struct RawUnsigned;

template <typename T>
    requires(SupportedScalar<T> && std::is_integral_v<std::remove_cv_t<T>>)
struct RawUnsigned<T> {
    using type = typename UnsignedOfSize<sizeof(std::remove_cv_t<T>)>::type;
};

template <>
struct RawUnsigned<std::byte> {
    using type = std::uint8_t;
};

template <>
struct RawUnsigned<float> {
    static_assert(sizeof(float) == sizeof(std::uint32_t),
                  "te::sbe requires 32-bit IEEE-754 float");
    static_assert(std::numeric_limits<float>::is_iec559,
                  "te::sbe requires IEEE-754 float");
    using type = std::uint32_t;
};

template <>
struct RawUnsigned<double> {
    static_assert(sizeof(double) == sizeof(std::uint64_t),
                  "te::sbe requires 64-bit IEEE-754 double");
    static_assert(std::numeric_limits<double>::is_iec559,
                  "te::sbe requires IEEE-754 double");
    using type = std::uint64_t;
};

}  // namespace detail

template <typename T>
    requires(std::unsigned_integral<T> && !std::is_same_v<T, bool> &&
             (sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8))
[[nodiscard]] constexpr T ByteSwap(T value) noexcept {
    if constexpr (sizeof(T) == 1) {
        return value;
    } else if constexpr (sizeof(T) == 2) {
        const auto bits = static_cast<std::uint32_t>(value);
        return static_cast<T>((bits >> 8U) | (bits << 8U));
    } else if constexpr (sizeof(T) == 4) {
        const auto bits = static_cast<std::uint32_t>(value);
        return static_cast<T>(((bits & 0x000000FFU) << 24U) |
                              ((bits & 0x0000FF00U) << 8U) |
                              ((bits & 0x00FF0000U) >> 8U) |
                              ((bits & 0xFF000000U) >> 24U));
    } else {
        const auto bits = static_cast<std::uint64_t>(value);
        return static_cast<T>(
            ((bits & std::uint64_t{0x00000000000000FFULL}) << 56U) |
            ((bits & std::uint64_t{0x000000000000FF00ULL}) << 40U) |
            ((bits & std::uint64_t{0x0000000000FF0000ULL}) << 24U) |
            ((bits & std::uint64_t{0x00000000FF000000ULL}) << 8U) |
            ((bits & std::uint64_t{0x000000FF00000000ULL}) >> 8U) |
            ((bits & std::uint64_t{0x0000FF0000000000ULL}) >> 24U) |
            ((bits & std::uint64_t{0x00FF000000000000ULL}) >> 40U) |
            ((bits & std::uint64_t{0xFF00000000000000ULL}) >> 56U));
    }
}

[[nodiscard]] constexpr Endianness NativeEndianness() noexcept {
    static_assert(std::endian::native == std::endian::little ||
                      std::endian::native == std::endian::big,
                  "te::sbe requires a little- or big-endian host");
    if constexpr (std::endian::native == std::endian::little) {
        return Endianness::kLittle;
    } else {
        return Endianness::kBig;
    }
}

// Precondition: ptr != nullptr and points to at least sizeof(T) readable bytes.
template <typename T, Endianness Order = Endianness::kLittle>
    requires detail::SupportedScalar<T>
[[nodiscard]] std::remove_cv_t<T> LoadUnaligned(const std::byte* ptr) noexcept {
    using Scalar = std::remove_cv_t<T>;
    using Raw = typename detail::RawUnsigned<Scalar>::type;
    Raw bits{};
    std::memcpy(&bits, ptr, sizeof(Raw));
    if constexpr (Order != NativeEndianness()) {
        bits = ByteSwap(bits);
    }
    return std::bit_cast<Scalar>(bits);
}

// Precondition: ptr != nullptr and points to at least sizeof(T) writable bytes.
template <typename T, Endianness Order = Endianness::kLittle>
    requires detail::SupportedScalar<T>
void StoreUnaligned(std::byte* ptr, T value) noexcept {
    using Scalar = std::remove_cv_t<T>;
    using Raw = typename detail::RawUnsigned<Scalar>::type;
    const Scalar scalar = value;
    Raw bits = std::bit_cast<Raw>(scalar);
    if constexpr (Order != NativeEndianness()) {
        bits = ByteSwap(bits);
    }
    std::memcpy(ptr, &bits, sizeof(Raw));
}

}  // namespace te::sbe
