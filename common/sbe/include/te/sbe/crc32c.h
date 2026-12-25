#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <nmmintrin.h>
#define TE_SBE_CRC32C_HAS_SSE42 1
#else
#define TE_SBE_CRC32C_HAS_SSE42 0
#endif

namespace te::sbe {

namespace detail {

inline constexpr std::uint32_t kCrc32cPoly = 0x82F63B78U;

constexpr std::array<std::uint32_t, 256> MakeCrc32cTable() noexcept {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < 256U; ++i) {
        std::uint32_t crc = i;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 1U) != 0U ? (crc >> 1U) ^ kCrc32cPoly : (crc >> 1U);
        }
        table[i] = crc;
    }
    return table;
}

inline constexpr std::array<std::uint32_t, 256> kCrc32cTable = MakeCrc32cTable();

inline std::uint32_t Crc32cUpdateSoft(std::uint32_t crc, const std::byte* data,
                                      std::size_t size) noexcept {
    const auto* bytes = reinterpret_cast<const unsigned char*>(data);
    for (std::size_t i = 0; i < size; ++i) {
        crc = kCrc32cTable[(crc ^ static_cast<std::uint32_t>(bytes[i])) & 0xFFU] ^
              (crc >> 8U);
    }
    return crc;
}

#if TE_SBE_CRC32C_HAS_SSE42

__attribute__((target("sse4.2")))
inline std::uint32_t Crc32cUpdateHw(std::uint32_t crc, const std::byte* data,
                                    std::size_t size) noexcept {
    const auto* bytes = reinterpret_cast<const unsigned char*>(data);
    while (size >= 8U) {
        std::uint64_t word = 0;
        std::memcpy(&word, bytes, sizeof(word));
        crc = static_cast<std::uint32_t>(_mm_crc32_u64(crc, word));
        bytes += 8U;
        size -= 8U;
    }
    if (size >= 4U) {
        std::uint32_t word = 0;
        std::memcpy(&word, bytes, sizeof(word));
        crc = _mm_crc32_u32(crc, word);
        bytes += 4U;
        size -= 4U;
    }
    if (size >= 2U) {
        std::uint16_t word = 0;
        std::memcpy(&word, bytes, sizeof(word));
        crc = _mm_crc32_u16(crc, word);
        bytes += 2U;
        size -= 2U;
    }
    if (size >= 1U) {
        std::uint8_t word = 0;
        std::memcpy(&word, bytes, sizeof(word));
        crc = _mm_crc32_u8(crc, word);
    }
    return crc;
}

inline bool Crc32cHardwareAvailable() noexcept {
    static const bool supported = []() noexcept {
        __builtin_cpu_init();
        return __builtin_cpu_supports("sse4.2") != 0;
    }();
    return supported;
}

#endif  // TE_SBE_CRC32C_HAS_SSE42

}  // namespace detail

[[nodiscard]] inline constexpr std::uint32_t Crc32cInit() noexcept {
    return 0xFFFFFFFFU;
}

[[nodiscard]] inline constexpr std::uint32_t Crc32cFinalize(std::uint32_t crc) noexcept {
    return crc ^ 0xFFFFFFFFU;
}

[[nodiscard]] inline std::uint32_t Crc32cUpdate(std::uint32_t crc, const std::byte* data,
                                                std::size_t size) noexcept {
#if TE_SBE_CRC32C_HAS_SSE42
    if (detail::Crc32cHardwareAvailable()) {
        return detail::Crc32cUpdateHw(crc, data, size);
    }
#endif
    return detail::Crc32cUpdateSoft(crc, data, size);
}

[[nodiscard]] inline std::uint32_t Crc32cUpdate(std::uint32_t crc,
                                                std::span<const std::byte> data) noexcept {
    return Crc32cUpdate(crc, data.data(), data.size());
}

[[nodiscard]] inline std::uint32_t ComputeCrc32c(const std::byte* data,
                                                 std::size_t size) noexcept {
    return Crc32cFinalize(Crc32cUpdate(Crc32cInit(), data, size));
}

[[nodiscard]] inline std::uint32_t ComputeCrc32c(std::span<const std::byte> data) noexcept {
    return ComputeCrc32c(data.data(), data.size());
}

}  // namespace te::sbe
