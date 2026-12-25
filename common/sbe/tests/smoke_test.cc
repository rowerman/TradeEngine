#include <bit>
#include <concepts>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>

#include <te/sbe/version.h>

namespace {

int g_failures = 0;

void Check(bool condition, const char* expression, const char* file, int line) {
    if (!condition) {
        std::fprintf(stderr, "%s:%d: check failed: %s\n", file, line, expression);
        ++g_failures;
    }
}

}  // namespace

#define CHECK(expr) Check(static_cast<bool>(expr), #expr, __FILE__, __LINE__)

namespace {

template <std::integral T>
constexpr T DoubleValue(T value) {
    return value + value;
}

template <typename T>
concept HasValue = requires(const T& value) { value.Value(); };

struct WithValue {
    constexpr int Value() const noexcept { return 7; }
};

struct WithoutValue {};

void TestSpan() {
    int storage[4] = {10, 20, 30, 40};
    std::span<int> view{storage};
    CHECK(view.size() == 4);
    CHECK(view[0] == 10);
    CHECK(view.back() == 40);

    std::span<int> slice = view.subspan(1, 2);
    CHECK(slice.size() == 2);
    CHECK(slice[0] == 20);
    CHECK(slice[1] == 30);

    std::span<const int> const_view{storage, 2};
    CHECK(const_view.size() == 2);
}

void TestBitCast() {
    const float value = 1.0f;
    const std::uint32_t bits = std::bit_cast<std::uint32_t>(value);
    CHECK(bits == 0x3f800000u);
    const float roundtrip = std::bit_cast<float>(bits);
    CHECK(roundtrip == 1.0f);

    const std::uint64_t double_bits = std::bit_cast<std::uint64_t>(1.0);
    CHECK(double_bits == 0x3ff0000000000000ULL);

    const std::uint32_t pattern = 0x7fc00001u;
    const float nan_value = std::bit_cast<float>(pattern);
    const std::uint32_t nan_bits = std::bit_cast<std::uint32_t>(nan_value);
    CHECK(nan_bits == pattern);
}

void TestConcepts() {
    static_assert(std::integral<int>);
    static_assert(!std::integral<float>);
    static_assert(std::unsigned_integral<std::uint32_t>);
    static_assert(HasValue<WithValue>);
    static_assert(!HasValue<WithoutValue>);

    constexpr int doubled = DoubleValue(21);
    static_assert(doubled == 42);
    CHECK(doubled == 42);
}

void TestVersionHeader() {
    static_assert(te::sbe::kVersionMajor == 0);
    static_assert(te::sbe::kVersionMinor == 1);
    static_assert(te::sbe::kVersionPatch == 0);
    CHECK(te::sbe::kVersionString != nullptr);
    CHECK(std::strcmp(te::sbe::kVersionString, "0.1.0") == 0);
}

}  // namespace

int main() {
    TestSpan();
    TestBitCast();
    TestConcepts();
    TestVersionHeader();

    if (g_failures != 0) {
        std::fprintf(stderr, "te_sbe_smoke_test: %d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("te_sbe_smoke_test: all checks passed\n");
    return 0;
}
