#include "internal/common.h"

#include <array>
#include <cstddef>
#include <cstdio>
#include <limits>

namespace {

using te::mem::internal::kMaxBytes;
using te::mem::internal::kNumFreeLists;
using te::mem::internal::kPageShift;
using te::mem::internal::SizeClass;

int g_failures = 0;

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) {                                                    \
            FailingCheck(__FILE__, __LINE__, #condition);                      \
        }                                                                      \
    } while (false)

void FailingCheck(const char* file, int line, const char* expression) {
    std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", file, line, expression);
    ++g_failures;
}

std::size_t AlignmentFor(std::size_t size) {
    if (size <= 128) {
        return 8;
    }
    if (size <= 1024) {
        return 16;
    }
    if (size <= 8 * 1024) {
        return 128;
    }
    if (size <= 64 * 1024) {
        return 1024;
    }
    return 8 * 1024;
}

std::size_t ExpectedRoundUp(std::size_t size) {
    const std::size_t alignment = AlignmentFor(size);
    return (size + alignment - 1) & ~(alignment - 1);
}

void TestAllSizeClasses() {
    std::array<bool, kNumFreeLists> seen{};
    std::size_t previous_index = 0;

    for (std::size_t size = 1; size <= kMaxBytes; ++size) {
        const std::size_t rounded = SizeClass::RoundUp(size);
        const std::size_t index = SizeClass::Index(size);
        const std::size_t expected = ExpectedRoundUp(size);
        const std::size_t alignment = AlignmentFor(size);

        CHECK(rounded >= size);
        CHECK(rounded <= kMaxBytes);
        CHECK(rounded == expected);
        CHECK(rounded % alignment == 0);
        if (size > alignment) {
            CHECK(rounded - alignment < size);
        }
        if (size > 128) {
            CHECK((rounded - size) * 8 <= size);
        }

        CHECK(index < kNumFreeLists);
        CHECK(index >= previous_index);
        if (size > 1 && index > previous_index) {
            CHECK(index == previous_index + 1);
        }
        if (index < kNumFreeLists) {
            seen[index] = true;
        }
        previous_index = index;
    }

    for (const bool hit : seen) {
        CHECK(hit);
    }
}

void TestBoundaryValues() {
    struct Expected {
        std::size_t size;
        std::size_t rounded;
        std::size_t index;
    };
    constexpr std::array<Expected, 14> kExpected{{
        {0, 8, 0},
        {1, 8, 0},
        {7, 8, 0},
        {8, 8, 0},
        {9, 16, 1},
        {128, 128, 15},
        {129, 144, 16},
        {1024, 1024, 71},
        {1025, 1152, 72},
        {8192, 8192, 127},
        {8193, 9216, 128},
        {65536, 65536, 183},
        {65537, 73728, 184},
        {262144, 262144, 207},
    }};

    for (const Expected& expected : kExpected) {
        CHECK(SizeClass::RoundUp(expected.size) == expected.rounded);
        CHECK(SizeClass::Index(expected.size) == expected.index);
    }
    CHECK(SizeClass::RoundUp(0) == SizeClass::RoundUp(1));
    CHECK(SizeClass::Index(0) == SizeClass::Index(1));
}

void TestNumMove() {
    constexpr std::array<std::size_t, 9> kSizes{{
        0,
        1,
        8,
        128,
        1024,
        8192,
        65536,
        262144,
        std::numeric_limits<std::size_t>::max(),
    }};

    for (const std::size_t size : kSizes) {
        const std::size_t count = SizeClass::NumMoveSize(size);
        const std::size_t pages = SizeClass::NumMovePage(size);
        CHECK(count >= 2);
        CHECK(count <= 512);
        CHECK(pages >= 1);
    }

    CHECK(SizeClass::NumMoveSize(0) == SizeClass::NumMoveSize(1));
    CHECK(SizeClass::NumMovePage(0) == SizeClass::NumMovePage(1));
    CHECK(SizeClass::NumMoveSize(1) == 512);
    CHECK(SizeClass::NumMoveSize(1024) == 256);
    CHECK(SizeClass::NumMoveSize(8192) == 32);
    CHECK(SizeClass::NumMoveSize(65536) == 4);
    CHECK(SizeClass::NumMoveSize(262144) == 2);
    CHECK(SizeClass::NumMoveSize(std::numeric_limits<std::size_t>::max()) ==
          2);
    CHECK(SizeClass::NumMovePage(1) == 1);
    CHECK(SizeClass::NumMovePage(262144) ==
          ((std::size_t{2} * 262144) >> kPageShift));
    CHECK(SizeClass::NumMovePage(std::numeric_limits<std::size_t>::max()) >=
          1);
}

}  // namespace

int main() {
    TestAllSizeClasses();
    TestBoundaryValues();
    TestNumMove();
    return g_failures == 0 ? 0 : 1;
}
