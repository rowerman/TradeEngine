#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>

#include <te/sbe/crc32c.h>

namespace {

int g_failures = 0;

void Check(bool condition, const char* expression, const char* file, int line) {
    if (!condition) {
        std::fprintf(stderr, "%s:%d: check failed: %s\n", file, line, expression);
        ++g_failures;
    }
}

}  // namespace

#define CHECK(...) Check(static_cast<bool>(__VA_ARGS__), #__VA_ARGS__, __FILE__, __LINE__)

namespace {

constexpr std::uint32_t kExpectedCheckValue = 0xE3069283U;

std::uint32_t ComputeSoft(std::span<const std::byte> data) {
    return te::sbe::Crc32cFinalize(
        te::sbe::detail::Crc32cUpdateSoft(te::sbe::Crc32cInit(), data.data(), data.size()));
}

#if TE_SBE_CRC32C_HAS_SSE42
std::uint32_t ComputeHardware(std::span<const std::byte> data) {
    return te::sbe::Crc32cFinalize(
        te::sbe::detail::Crc32cUpdateHw(te::sbe::Crc32cInit(), data.data(), data.size()));
}
#endif

std::span<const std::byte> AsBytes(const std::array<std::byte, 9>& data) {
    return std::span<const std::byte>{data.data(), data.size()};
}

std::array<std::byte, 9> StandardCheckInput() {
    constexpr char kCheckValue[] = "123456789";
    std::array<std::byte, 9> input{};
    for (std::size_t i = 0; i < input.size(); ++i) {
        input[i] = static_cast<std::byte>(static_cast<unsigned char>(kCheckValue[i]));
    }
    return input;
}

template <std::size_t N>
std::array<std::byte, N> MakePattern(std::uint32_t seed) {
    std::array<std::byte, N> data{};
    std::uint32_t state = seed == 0U ? 0x9E3779B9U : seed;
    for (std::size_t i = 0; i < N; ++i) {
        state ^= state << 13U;
        state ^= state >> 17U;
        state ^= state << 5U;
        data[i] = static_cast<std::byte>(state & 0xFFU);
    }
    return data;
}

void CheckSoftHardwareAgreement(std::span<const std::byte> data) {
    const std::uint32_t soft = ComputeSoft(data);
    const std::uint32_t public_value = te::sbe::ComputeCrc32c(data);
    CHECK(soft == public_value);
    CHECK(soft == te::sbe::ComputeCrc32c(data.data(), data.size()));
#if TE_SBE_CRC32C_HAS_SSE42
    if (te::sbe::detail::Crc32cHardwareAvailable()) {
        CHECK(soft == ComputeHardware(data));
    }
#endif
}

void TestStandardCheckValue() {
    static_assert(noexcept(te::sbe::Crc32cInit()));
    static_assert(noexcept(te::sbe::Crc32cFinalize(0U)));
    static_assert(noexcept(te::sbe::Crc32cUpdate(0U, std::span<const std::byte>{})));
    static_assert(noexcept(te::sbe::ComputeCrc32c(std::span<const std::byte>{})));

    const std::array<std::byte, 9> input = StandardCheckInput();
    const std::span<const std::byte> span = AsBytes(input);

    CHECK(te::sbe::ComputeCrc32c(span) == kExpectedCheckValue);
    CHECK(te::sbe::ComputeCrc32c(span.data(), span.size()) == kExpectedCheckValue);
    CHECK(ComputeSoft(span) == kExpectedCheckValue);

#if TE_SBE_CRC32C_HAS_SSE42
    if (te::sbe::detail::Crc32cHardwareAvailable()) {
        CHECK(ComputeHardware(span) == kExpectedCheckValue);
    }
#endif

    std::uint32_t state = te::sbe::Crc32cInit();
    for (const std::byte value : input) {
        state = te::sbe::Crc32cUpdate(state, std::span<const std::byte>{&value, 1});
    }
    CHECK(te::sbe::Crc32cFinalize(state) == kExpectedCheckValue);
}

void TestEmptyBuffer() {
    const std::span<const std::byte> empty{};
    CHECK(te::sbe::ComputeCrc32c(empty) == 0U);
    CHECK(te::sbe::ComputeCrc32c(empty.data(), empty.size()) == 0U);
    CHECK(ComputeSoft(empty) == 0U);
    CHECK(te::sbe::Crc32cFinalize(te::sbe::Crc32cInit()) == 0U);

    std::uint32_t state = te::sbe::Crc32cInit();
    state = te::sbe::Crc32cUpdate(state, empty);
    state = te::sbe::Crc32cUpdate(state, static_cast<const std::byte*>(nullptr), 0U);
    CHECK(te::sbe::Crc32cFinalize(state) == 0U);
    CHECK(te::sbe::Crc32cFinalize(
              te::sbe::detail::Crc32cUpdateSoft(te::sbe::Crc32cInit(), nullptr, 0U)) == 0U);
    CHECK(te::sbe::ComputeCrc32c(nullptr, 0U) == 0U);

#if TE_SBE_CRC32C_HAS_SSE42
    if (te::sbe::detail::Crc32cHardwareAvailable()) {
        CHECK(ComputeHardware(empty) == 0U);
    }
#endif
}

void TestIncrementalEquivalence() {
    constexpr std::array<std::size_t, 13> kSplits{0, 1, 2, 3, 4, 5, 7, 8, 9, 13, 16, 33, 65};
    const auto data = MakePattern<131>(0x12345678U);
    const std::span<const std::byte> full{data.data(), data.size()};
    const std::uint32_t expected = te::sbe::ComputeCrc32c(full);

    CHECK(ComputeSoft(full) == expected);

    for (const std::size_t split : kSplits) {
        if (split > data.size()) {
            continue;
        }
        std::uint32_t state = te::sbe::Crc32cInit();
        state = te::sbe::Crc32cUpdate(
            state, std::span<const std::byte>{data.data(), split});
        state = te::sbe::Crc32cUpdate(
            state, std::span<const std::byte>{data.data() + split, data.size() - split});
        CHECK(te::sbe::Crc32cFinalize(state) == expected);
    }

    // Byte-by-byte incremental on the public path.
    std::uint32_t bytewise = te::sbe::Crc32cInit();
    for (std::size_t i = 0; i < data.size(); ++i) {
        bytewise = te::sbe::Crc32cUpdate(
            bytewise, std::span<const std::byte>{data.data() + i, 1});
    }
    CHECK(te::sbe::Crc32cFinalize(bytewise) == expected);

    // Three-way split with odd chunk sizes.
    {
        std::uint32_t state = te::sbe::Crc32cInit();
        state = te::sbe::Crc32cUpdate(state, std::span<const std::byte>{data.data(), 5});
        state = te::sbe::Crc32cUpdate(
            state, std::span<const std::byte>{data.data() + 5, 29});
        state = te::sbe::Crc32cUpdate(
            state, std::span<const std::byte>{data.data() + 34, data.size() - 34});
        CHECK(te::sbe::Crc32cFinalize(state) == expected);
    }
}

void TestUnalignedOffsetsAndLengths() {
    constexpr std::array<std::size_t, 4> kOffsets{1, 3, 5, 7};
    alignas(16) const auto backing = MakePattern<128 + 64 + 8>(0xA5A55A5AU);

    for (const std::size_t offset : kOffsets) {
        for (std::size_t length = 0; length <= 64; ++length) {
            const std::span<const std::byte> slice{backing.data() + offset, length};
            const std::uint32_t soft = ComputeSoft(slice);
            const std::uint32_t public_value = te::sbe::ComputeCrc32c(slice);
            CHECK(soft == public_value);
            CHECK(soft == te::sbe::ComputeCrc32c(slice.data(), slice.size()));

            // Copying to an aligned buffer must yield the same checksum.
            alignas(16) std::array<std::byte, 64> aligned{};
            if (length != 0) {
                std::memcpy(aligned.data(), backing.data() + offset, length);
            }
            const std::span<const std::byte> aligned_slice{aligned.data(), length};
            CHECK(soft == ComputeSoft(aligned_slice));

#if TE_SBE_CRC32C_HAS_SSE42
            if (te::sbe::detail::Crc32cHardwareAvailable()) {
                CHECK(soft == ComputeHardware(slice));
                CHECK(soft == ComputeHardware(aligned_slice));
            }
#endif
        }
    }
}

void TestLargeBufferAgreement() {
    constexpr std::size_t kLargeSize = 4096 + 1024 + 17;
    const auto data = MakePattern<kLargeSize>(0xDEADBEEFU);
    const std::span<const std::byte> full{data.data(), data.size()};

    CheckSoftHardwareAgreement(full);

    const std::uint32_t expected = ComputeSoft(full);
    for (const std::size_t chunk : {std::size_t{1}, std::size_t{7}, std::size_t{64},
                                    std::size_t{1000}, std::size_t{4096}}) {
        std::uint32_t state = te::sbe::Crc32cInit();
        std::size_t consumed = 0;
        while (consumed < data.size()) {
            const std::size_t step =
                (data.size() - consumed) < chunk ? (data.size() - consumed) : chunk;
            state = te::sbe::Crc32cUpdate(
                state, std::span<const std::byte>{data.data() + consumed, step});
            consumed += step;
        }
        CHECK(te::sbe::Crc32cFinalize(state) == expected);
    }

    // Trailing bytes after the 8-byte aligned body.
    for (std::size_t length = 4096; length < 4096 + 8; ++length) {
        CheckSoftHardwareAgreement(std::span<const std::byte>{data.data(), length});
    }
}

void TestSingleBitFlipChangesChecksum() {
    auto data = MakePattern<64>(0x13572468U);
    const std::uint32_t baseline = te::sbe::ComputeCrc32c(std::span<const std::byte>{data});
    for (std::size_t i = 0; i < data.size(); ++i) {
        std::array<std::byte, 64> mutated = data;
        mutated[i] = static_cast<std::byte>(
            std::to_integer<unsigned>(mutated[i]) ^ 0x01U);
        CHECK(te::sbe::ComputeCrc32c(std::span<const std::byte>{mutated}) != baseline);
    }
}

}  // namespace

int main() {
    TestStandardCheckValue();
    TestEmptyBuffer();
    TestIncrementalEquivalence();
    TestUnalignedOffsetsAndLengths();
    TestLargeBufferAgreement();
    TestSingleBitFlipChangesChecksum();

    if (g_failures != 0) {
        std::fprintf(stderr, "te_sbe_crc32c_test: %d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("te_sbe_crc32c_test: all checks passed\n");
    return 0;
}
