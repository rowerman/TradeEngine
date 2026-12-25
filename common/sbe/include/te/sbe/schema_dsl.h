#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <type_traits>

#include <te/sbe/fields.h>

namespace te::sbe {

// Raw compile-time field extent; complements FieldDesc for non-scalar regions.
template <std::size_t Offset, std::size_t Size>
struct FieldRange {
    static constexpr std::size_t kOffset = Offset;
    static constexpr std::size_t kSize = Size;
};

template <typename Field>
concept FieldLike = requires {
    { Field::kOffset } -> std::convertible_to<std::size_t>;
    { Field::kSize } -> std::convertible_to<std::size_t>;
} && std::unsigned_integral<std::remove_cvref_t<decltype(Field::kOffset)>> &&
    std::unsigned_integral<std::remove_cvref_t<decltype(Field::kSize)>>;

namespace detail {

template <std::size_t BlockLength, FieldLike Field>
[[nodiscard]] constexpr bool FieldWithinBlockImpl() noexcept {
    if constexpr (Field::kOffset > BlockLength) {
        return false;
    } else {
        return Field::kSize <= BlockLength - Field::kOffset;
    }
}

template <FieldLike A, FieldLike B>
[[nodiscard]] constexpr bool IntervalsOverlap() noexcept {
    if constexpr (A::kSize == 0 || B::kSize == 0) {
        return false;
    } else if constexpr (A::kOffset <= B::kOffset) {
        // Both operands are ordered, so the subtraction cannot underflow or overflow.
        return (B::kOffset - A::kOffset) < A::kSize;
    } else {
        return (A::kOffset - B::kOffset) < B::kSize;
    }
}

template <FieldLike First, FieldLike... Rest>
[[nodiscard]] constexpr bool CheckNoOverlapImpl() noexcept {
    if constexpr (sizeof...(Rest) == 0) {
        return true;
    } else {
        return !(IntervalsOverlap<First, Rest>() || ...) &&
               CheckNoOverlapImpl<Rest...>();
    }
}

}  // namespace detail

template <std::size_t BlockLength, typename... Fields>
[[nodiscard]] constexpr bool CheckWithinBlock() noexcept {
    static_assert((FieldLike<Fields> && ...),
                  "SchemaBounds fields must expose kOffset and kSize");
    return (detail::FieldWithinBlockImpl<BlockLength, Fields>() && ...);
}

template <typename... Fields>
[[nodiscard]] constexpr bool CheckNoOverlap() noexcept {
    static_assert((FieldLike<Fields> && ...),
                  "SchemaBounds fields must expose kOffset and kSize");
    if constexpr (sizeof...(Fields) == 0) {
        return true;
    } else {
        return detail::CheckNoOverlapImpl<Fields...>();
    }
}

template <std::size_t BlockLength, typename... Fields>
struct SchemaBounds {
    static_assert((FieldLike<Fields> && ...),
                  "SchemaBounds fields must expose kOffset and kSize");
    static_assert(CheckWithinBlock<BlockLength, Fields...>(),
                  "SchemaBounds field exceeds kBlockLength");
    static_assert(CheckNoOverlap<Fields...>(),
                  "SchemaBounds fields must not overlap");

    static constexpr std::size_t kBlockLength = BlockLength;
    static constexpr std::size_t kFieldCount = sizeof...(Fields);
    static constexpr bool kWithinBlock = CheckWithinBlock<BlockLength, Fields...>();
    static constexpr bool kNoOverlap = CheckNoOverlap<Fields...>();
    static constexpr bool kValid = kWithinBlock && kNoOverlap;
};

template <std::uint16_t SchemaId, std::uint16_t TemplateId, std::uint16_t Version,
          std::size_t BlockLength, typename... Fields>
struct MessageSchema {
    static constexpr std::uint16_t kSchemaId = SchemaId;
    static constexpr std::uint16_t kTemplateId = TemplateId;
    static constexpr std::uint16_t kVersion = Version;
    static constexpr std::size_t kBlockLength = BlockLength;
    static constexpr std::size_t kFieldCount = sizeof...(Fields);
    using Bounds = SchemaBounds<BlockLength, Fields...>;
    // Force eager instantiation of SchemaBounds so invalid schemas fail immediately.
    static constexpr bool kValid = Bounds::kValid;
    static_assert(kValid, "Invalid MessageSchema bounds");
};

}  // namespace te::sbe
