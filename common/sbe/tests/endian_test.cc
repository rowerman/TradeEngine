#include <array>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <type_traits>

#include <te/sbe/endian.h>
#include <te/sbe/status.h>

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

constexpr std::byte kSentinel{0xA5};

template <typename T>
bool SameBits(const T& lhs, const T& rhs) {
    std::byte lhs_bytes[sizeof(T)];
    std::byte rhs_bytes[sizeof(T)];
    std::memcpy(lhs_bytes, &lhs, sizeof(T));
    std::memcpy(rhs_bytes, &rhs, sizeof(T));
    return std::memcmp(lhs_bytes, rhs_bytes, sizeof(T)) == 0;
}

template <typename Raw, typename T>
Raw BitsOf(const T& value) {
    static_assert(sizeof(Raw) == sizeof(T));
    Raw bits{};
    std::memcpy(&bits, &value, sizeof(Raw));
    return bits;
}

void ExpectBytes(const std::byte* actual, std::initializer_list<std::uint8_t> expected) {
    std::size_t index = 0;
    for (const std::uint8_t byte : expected) {
        CHECK(std::to_integer<unsigned>(actual[index]) == static_cast<unsigned>(byte));
        ++index;
    }
}

template <typename T, te::sbe::Endianness Order>
void CheckScalarAtOffset(const T& value, std::size_t offset) {
    static_assert(sizeof(T) <= 8);
    std::array<std::byte, 64> buffer{};
    buffer.fill(kSentinel);
    te::sbe::StoreUnaligned<T, Order>(buffer.data() + offset, value);

    for (std::size_t i = 0; i < offset; ++i) {
        CHECK(buffer[i] == kSentinel);
    }
    for (std::size_t i = offset + sizeof(T); i < buffer.size(); ++i) {
        CHECK(buffer[i] == kSentinel);
    }

    const T loaded = te::sbe::LoadUnaligned<T, Order>(buffer.data() + offset);
    CHECK(SameBits(loaded, value));
}

template <typename T>
void CheckScalarOffsetsAndOrders(const T& value) {
    CheckScalarAtOffset<T, te::sbe::Endianness::kLittle>(value, 1);
    CheckScalarAtOffset<T, te::sbe::Endianness::kLittle>(value, 3);
    CheckScalarAtOffset<T, te::sbe::Endianness::kLittle>(value, 7);
    CheckScalarAtOffset<T, te::sbe::Endianness::kBig>(value, 1);
    CheckScalarAtOffset<T, te::sbe::Endianness::kBig>(value, 3);
    CheckScalarAtOffset<T, te::sbe::Endianness::kBig>(value, 7);
}

template <typename T>
void CheckScalarValues(std::initializer_list<T> values) {
    for (const T& value : values) {
        CheckScalarOffsetsAndOrders(value);
    }
}

void TestByteSwapAndNativeEndianness() {
    using te::sbe::ByteSwap;
    using te::sbe::Endianness;

    static_assert(ByteSwap(std::uint8_t{0xABU}) == 0xAB);
    static_assert(ByteSwap(std::uint16_t{0x1234U}) == 0x3412);
    static_assert(ByteSwap(std::uint32_t{0x12345678U}) == 0x78563412U);
    static_assert(ByteSwap(std::uint64_t{0x0123456789ABCDEFULL}) ==
                  0xEFCDAB8967452301ULL);
    static_assert(ByteSwap(ByteSwap(std::uint16_t{0x1234U})) == 0x1234);
    static_assert(ByteSwap(ByteSwap(std::uint32_t{0xDEADBEEFU})) == 0xDEADBEEFU);
    static_assert(ByteSwap(ByteSwap(std::uint64_t{0x0123456789ABCDEFULL})) ==
                  0x0123456789ABCDEFULL);
    static_assert(std::is_same_v<decltype(ByteSwap(std::uint16_t{1U})), std::uint16_t>);
    static_assert(std::is_same_v<decltype(ByteSwap(std::uint64_t{1U})), std::uint64_t>);
    static_assert(noexcept(ByteSwap(std::uint32_t{1U})));

    CHECK(ByteSwap(std::uint8_t{0xABU}) == 0xAB);
    CHECK(ByteSwap(std::uint16_t{0x1234U}) == 0x3412);
    CHECK(ByteSwap(std::uint32_t{0x12345678U}) == 0x78563412U);
    CHECK(ByteSwap(std::uint64_t{0x0123456789ABCDEFULL}) == 0xEFCDAB8967452301ULL);

    static_assert(te::sbe::NativeEndianness() == Endianness::kLittle ||
                  te::sbe::NativeEndianness() == Endianness::kBig);
    static_assert(noexcept(te::sbe::NativeEndianness()));
    if constexpr (std::endian::native == std::endian::little) {
        CHECK(te::sbe::NativeEndianness() == Endianness::kLittle);
    } else {
        CHECK(te::sbe::NativeEndianness() == Endianness::kBig);
    }
}

void TestUnalignedScalarRoundTrip() {
    CheckScalarValues<std::int8_t>({-128, -1, 0, 1, 127});
    CheckScalarValues<std::uint8_t>({0, 1, 127, 128, 255});

    CheckScalarValues<std::int16_t>(
        {-32768, -2, -1, 0, 1, 4660, 32767});
    CheckScalarValues<std::uint16_t>({0U, 1U, 0x1234U, 0x8000U, 0xFFFFU});

    CheckScalarValues<std::int32_t>(
        {std::numeric_limits<std::int32_t>::min(),
         std::numeric_limits<std::int32_t>::min() + 1, -1, 0, 1,
         static_cast<std::int32_t>(0x12345678),
         std::numeric_limits<std::int32_t>::max()});
    CheckScalarValues<std::uint32_t>(
        {0U, 1U, 0x12345678U, 0x80000000U, std::numeric_limits<std::uint32_t>::max()});

    CheckScalarValues<std::int64_t>(
        {std::numeric_limits<std::int64_t>::min(),
         std::numeric_limits<std::int64_t>::min() + 1, -1, 0, 1,
         static_cast<std::int64_t>(0x0123456789ABCDEFLL),
         std::numeric_limits<std::int64_t>::max()});
    CheckScalarValues<std::uint64_t>(
        {0U, 1U, static_cast<std::uint64_t>(0x0123456789ABCDEFULL),
         static_cast<std::uint64_t>(0x8000000000000000ULL),
         std::numeric_limits<std::uint64_t>::max()});

    CheckScalarValues<float>(
        {0.0f, -0.0f, 1.5f, -1.5f, std::numeric_limits<float>::max(),
         std::numeric_limits<float>::lowest(), std::numeric_limits<float>::min(),
         std::numeric_limits<float>::denorm_min()});
    CheckScalarValues<double>(
        {0.0, -0.0, 1.5, -1.5, std::numeric_limits<double>::max(),
         std::numeric_limits<double>::lowest(), std::numeric_limits<double>::min(),
         std::numeric_limits<double>::denorm_min()});
}

void TestExplicitByteOrder() {
    using te::sbe::Endianness;
    using te::sbe::LoadUnaligned;
    using te::sbe::StoreUnaligned;

    std::array<std::byte, 32> buffer{};

    StoreUnaligned<std::uint16_t, Endianness::kLittle>(buffer.data() + 1, 0x1234U);
    ExpectBytes(buffer.data() + 1, {0x34U, 0x12U});
    CHECK(LoadUnaligned<std::uint16_t, Endianness::kLittle>(buffer.data() + 1) ==
          0x1234U);

    StoreUnaligned<std::uint16_t, Endianness::kBig>(buffer.data() + 3, 0x1234U);
    ExpectBytes(buffer.data() + 3, {0x12U, 0x34U});
    CHECK(LoadUnaligned<std::uint16_t, Endianness::kBig>(buffer.data() + 3) == 0x1234U);

    StoreUnaligned<std::int16_t, Endianness::kLittle>(buffer.data() + 1,
                                                      static_cast<std::int16_t>(-2));
    ExpectBytes(buffer.data() + 1, {0xFEU, 0xFFU});
    StoreUnaligned<std::int16_t, Endianness::kBig>(buffer.data() + 1,
                                                   static_cast<std::int16_t>(-2));
    ExpectBytes(buffer.data() + 1, {0xFFU, 0xFEU});

    StoreUnaligned<std::uint32_t, Endianness::kLittle>(buffer.data() + 7, 0x11223344U);
    ExpectBytes(buffer.data() + 7, {0x44U, 0x33U, 0x22U, 0x11U});
    CHECK(LoadUnaligned<std::uint32_t, Endianness::kLittle>(buffer.data() + 7) ==
          0x11223344U);

    StoreUnaligned<std::uint32_t, Endianness::kBig>(buffer.data() + 7, 0x11223344U);
    ExpectBytes(buffer.data() + 7, {0x11U, 0x22U, 0x33U, 0x44U});
    CHECK(LoadUnaligned<std::uint32_t, Endianness::kBig>(buffer.data() + 7) ==
          0x11223344U);

    StoreUnaligned<std::uint64_t, Endianness::kLittle>(
        buffer.data() + 1, static_cast<std::uint64_t>(0x0102030405060708ULL));
    ExpectBytes(buffer.data() + 1,
                {0x08U, 0x07U, 0x06U, 0x05U, 0x04U, 0x03U, 0x02U, 0x01U});
    CHECK(LoadUnaligned<std::uint64_t, Endianness::kLittle>(buffer.data() + 1) ==
          0x0102030405060708ULL);

    StoreUnaligned<std::uint64_t, Endianness::kBig>(
        buffer.data() + 1, static_cast<std::uint64_t>(0x0102030405060708ULL));
    ExpectBytes(buffer.data() + 1,
                {0x01U, 0x02U, 0x03U, 0x04U, 0x05U, 0x06U, 0x07U, 0x08U});
    CHECK(LoadUnaligned<std::uint64_t, Endianness::kBig>(buffer.data() + 1) ==
          0x0102030405060708ULL);

    StoreUnaligned<float, Endianness::kLittle>(buffer.data() + 3, 1.0f);
    ExpectBytes(buffer.data() + 3, {0x00U, 0x00U, 0x80U, 0x3FU});
    CHECK(LoadUnaligned<float, Endianness::kLittle>(buffer.data() + 3) == 1.0f);

    StoreUnaligned<float, Endianness::kBig>(buffer.data() + 3, 1.0f);
    ExpectBytes(buffer.data() + 3, {0x3FU, 0x80U, 0x00U, 0x00U});
    CHECK(LoadUnaligned<float, Endianness::kBig>(buffer.data() + 3) == 1.0f);

    StoreUnaligned<double, Endianness::kLittle>(buffer.data() + 1, 1.0);
    ExpectBytes(buffer.data() + 1,
                {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xF0U, 0x3FU});
    CHECK(LoadUnaligned<double, Endianness::kLittle>(buffer.data() + 1) == 1.0);

    StoreUnaligned<double, Endianness::kBig>(buffer.data() + 1, 1.0);
    ExpectBytes(buffer.data() + 1,
                {0x3FU, 0xF0U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U});
    CHECK(LoadUnaligned<double, Endianness::kBig>(buffer.data() + 1) == 1.0);

    std::array<std::byte, 16> raw{};
    raw[1] = std::byte{0x34};
    raw[2] = std::byte{0x12};
    CHECK(LoadUnaligned<std::uint16_t, Endianness::kLittle>(raw.data() + 1) == 0x1234U);

    raw[5] = std::byte{0x12};
    raw[6] = std::byte{0x34};
    CHECK(LoadUnaligned<std::uint16_t, Endianness::kBig>(raw.data() + 5) == 0x1234U);
}

template <typename T, typename Raw, te::sbe::Endianness Order>
void CheckFloatPatternAtOffset(Raw pattern, std::size_t offset) {
    static_assert(sizeof(T) == sizeof(Raw));
    static_assert(std::is_floating_point_v<T>);

    const T value = std::bit_cast<T>(pattern);
    std::array<std::byte, 64> buffer{};
    buffer.fill(kSentinel);
    te::sbe::StoreUnaligned<T, Order>(buffer.data() + offset, value);

    for (std::size_t i = 0; i < sizeof(Raw); ++i) {
        const std::size_t shift =
            (Order == te::sbe::Endianness::kLittle)
                ? (8U * i)
                : (8U * (sizeof(Raw) - 1U - i));
        const unsigned expected = static_cast<unsigned>(
            (pattern >> shift) & static_cast<Raw>(0xFFU));
        CHECK(std::to_integer<unsigned>(buffer[offset + i]) == expected);
    }
    for (std::size_t i = 0; i < offset; ++i) {
        CHECK(buffer[i] == kSentinel);
    }
    for (std::size_t i = offset + sizeof(Raw); i < buffer.size(); ++i) {
        CHECK(buffer[i] == kSentinel);
    }

    const T loaded = te::sbe::LoadUnaligned<T, Order>(buffer.data() + offset);
    CHECK(BitsOf<Raw>(loaded) == pattern);
    CHECK(SameBits(loaded, value));
}

template <typename T, typename Raw, te::sbe::Endianness Order>
void CheckFloatPatternsForOrder(std::initializer_list<Raw> patterns) {
    for (const Raw pattern : patterns) {
        CheckFloatPatternAtOffset<T, Raw, Order>(pattern, 1);
        CheckFloatPatternAtOffset<T, Raw, Order>(pattern, 3);
        CheckFloatPatternAtOffset<T, Raw, Order>(pattern, 7);
    }
}

template <typename T, typename Raw>
void CheckFloatPatterns(std::initializer_list<Raw> patterns) {
    CheckFloatPatternsForOrder<T, Raw, te::sbe::Endianness::kLittle>(patterns);
    CheckFloatPatternsForOrder<T, Raw, te::sbe::Endianness::kBig>(patterns);
}

void TestFloatSpecialBitPatterns() {
    using te::sbe::Endianness;

    CheckFloatPatterns<float, std::uint32_t>({
        0x7F800001U,  // sNaN
        0xFF800001U,  // -sNaN
        0x7FA00000U,  // sNaN with payload
        0xFFBFFFFFU,  // -sNaN with payload
        0x7FC00000U,  // qNaN
        0xFFC00001U,  // -qNaN
        0x00000000U,  // +0.0
        0x80000000U,  // -0.0
        0x7F800000U,  // +inf
        0xFF800000U,  // -inf
        0x00000001U,  // min subnormal
        0x007FFFFFU,  // max subnormal
        0x80000001U,  // -subnormal
        0x3F800000U,  // 1.0f
        0x7F7FFFFFU,  // max finite
        0xFF7FFFFFU,  // lowest
    });

    CheckFloatPatterns<double, std::uint64_t>({
        0x7FF0000000000001ULL,  // sNaN
        0xFFF0000000000001ULL,  // -sNaN
        0x7FF4000000000000ULL,  // sNaN with payload
        0xFFF7FFFFFFFFFFFFULL,  // -sNaN with payload
        0x7FF8000000000000ULL,  // qNaN
        0xFFF8000000000001ULL,  // -qNaN
        0x0000000000000000ULL,  // +0.0
        0x8000000000000000ULL,  // -0.0
        0x7FF0000000000000ULL,  // +inf
        0xFFF0000000000000ULL,  // -inf
        0x0000000000000001ULL,  // min subnormal
        0x000FFFFFFFFFFFFFULL,  // max subnormal
        0x8000000000000001ULL,  // -subnormal
        0x3FF0000000000000ULL,  // 1.0
        0x7FEFFFFFFFFFFFFFULL,  // max finite
        0xFFEFFFFFFFFFFFFFULL,  // lowest
    });

    std::array<std::byte, 16> buffer{};

    const float float_snan = std::bit_cast<float>(0x7F800001U);
    te::sbe::StoreUnaligned<float, Endianness::kLittle>(buffer.data() + 1, float_snan);
    ExpectBytes(buffer.data() + 1, {0x01U, 0x00U, 0x80U, 0x7FU});
    te::sbe::StoreUnaligned<float, Endianness::kBig>(buffer.data() + 1, float_snan);
    ExpectBytes(buffer.data() + 1, {0x7FU, 0x80U, 0x00U, 0x01U});

    const double double_snan = std::bit_cast<double>(0x7FF0000000000001ULL);
    te::sbe::StoreUnaligned<double, Endianness::kLittle>(buffer.data() + 1, double_snan);
    ExpectBytes(buffer.data() + 1,
                {0x01U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xF0U, 0x7FU});
    te::sbe::StoreUnaligned<double, Endianness::kBig>(buffer.data() + 1, double_snan);
    ExpectBytes(buffer.data() + 1,
                {0x7FU, 0xF0U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x01U});
}

void TestCodecStatus() {
    using te::sbe::CodecStatus;

    static_assert(std::is_enum_v<te::sbe::Endianness>);
    static_assert(std::is_enum_v<CodecStatus>);
    static_assert(
        std::is_same_v<std::underlying_type_t<te::sbe::Endianness>, std::uint8_t>);
    static_assert(std::is_same_v<std::underlying_type_t<CodecStatus>, std::uint8_t>);
    static_assert(static_cast<std::uint8_t>(CodecStatus::kOk) == 0);
    static_assert(static_cast<std::uint8_t>(CodecStatus::kDivideByZero) == 12);
    static_assert(noexcept(te::sbe::ToString(CodecStatus::kOk)));

    struct StatusCase {
        CodecStatus status;
        const char* name;
    };

    const std::array<StatusCase, 13> cases{{
        {CodecStatus::kOk, "kOk"},
        {CodecStatus::kNeedMoreData, "kNeedMoreData"},
        {CodecStatus::kTruncated, "kTruncated"},
        {CodecStatus::kOverflow, "kOverflow"},
        {CodecStatus::kInvalidLength, "kInvalidLength"},
        {CodecStatus::kInvalidMagic, "kInvalidMagic"},
        {CodecStatus::kVersionMismatch, "kVersionMismatch"},
        {CodecStatus::kSchemaMismatch, "kSchemaMismatch"},
        {CodecStatus::kTemplateMismatch, "kTemplateMismatch"},
        {CodecStatus::kChecksumMismatch, "kChecksumMismatch"},
        {CodecStatus::kGroupCountOverflow, "kGroupCountOverflow"},
        {CodecStatus::kMaxDepthExceeded, "kMaxDepthExceeded"},
        {CodecStatus::kDivideByZero, "kDivideByZero"},
    }};

    std::uint8_t expected_value = 0;
    for (const StatusCase& entry : cases) {
        CHECK(static_cast<std::uint8_t>(entry.status) == expected_value);
        ++expected_value;

        const char* text = te::sbe::ToString(entry.status);
        CHECK(text != nullptr);
        CHECK(std::strcmp(text, entry.name) == 0);
    }
}

template <typename T>
concept CanLoad = requires(const std::byte* ptr) {
    { te::sbe::LoadUnaligned<T>(ptr) } -> std::same_as<T>;
};

template <typename T>
concept CanStore = requires(std::byte* ptr, T value) {
    te::sbe::StoreUnaligned<T>(ptr, value);
};

struct NotScalar {};

void TestTypeConstraints() {
    static_assert(CanLoad<std::int8_t>);
    static_assert(CanLoad<std::uint8_t>);
    static_assert(CanLoad<char>);
    static_assert(CanLoad<std::byte>);
    static_assert(CanLoad<std::int16_t>);
    static_assert(CanLoad<std::uint16_t>);
    static_assert(CanLoad<std::int32_t>);
    static_assert(CanLoad<std::uint32_t>);
    static_assert(CanLoad<std::int64_t>);
    static_assert(CanLoad<std::uint64_t>);
    static_assert(CanLoad<float>);
    static_assert(CanLoad<double>);
    static_assert(CanStore<std::uint64_t>);
    static_assert(CanStore<std::byte>);
    static_assert(CanStore<double>);

    static_assert(!CanLoad<bool>);
    static_assert(!CanStore<bool>);
    static_assert(!CanLoad<long double>);
    static_assert(!CanStore<long double>);
    static_assert(!CanLoad<NotScalar>);
    static_assert(!CanStore<NotScalar>);

    static_assert(te::sbe::detail::kIsSupportedScalar<std::uint32_t>);
    static_assert(te::sbe::detail::kIsSupportedScalar<std::byte>);
    static_assert(te::sbe::detail::kIsSupportedScalar<float>);
    static_assert(!te::sbe::detail::kIsSupportedScalar<bool>);
    static_assert(!te::sbe::detail::kIsSupportedScalar<long double>);
    static_assert(!te::sbe::detail::kIsSupportedScalar<NotScalar>);

    static_assert(noexcept(
        te::sbe::LoadUnaligned<std::uint32_t>(static_cast<const std::byte*>(nullptr))));
    static_assert(noexcept(
        te::sbe::StoreUnaligned<std::uint32_t>(static_cast<std::byte*>(nullptr), 0U)));
}

}  // namespace

int main() {
    TestByteSwapAndNativeEndianness();
    TestUnalignedScalarRoundTrip();
    TestExplicitByteOrder();
    TestFloatSpecialBitPatterns();
    TestCodecStatus();
    TestTypeConstraints();

    if (g_failures != 0) {
        std::fprintf(stderr, "te_sbe_endian_test: %d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("te_sbe_endian_test: all checks passed\n");
    return 0;
}
