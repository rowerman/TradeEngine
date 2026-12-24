#include "internal/object_pool.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>

namespace {

using te::mem::internal::GetOsAllocatedBytes;
using te::mem::internal::GetOsFreedBytes;
using te::mem::internal::ObjectPool;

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

struct Node {
    static std::size_t constructs;
    static std::size_t destructs;

    explicit Node(std::size_t input) : value(input) {
        ++constructs;
    }

    ~Node() {
        ++destructs;
    }

    std::size_t value;
};

std::size_t Node::constructs = 0;
std::size_t Node::destructs = 0;

void TestRandomAllocationAndReuse() {
    constexpr std::size_t kAllocations = 100'000;
    Node::constructs = 0;
    Node::destructs = 0;

    ObjectPool<Node, 16 * 1024> pool;
    std::vector<Node*> nodes;
    nodes.reserve(kAllocations);
    for (std::size_t i = 0; i < kAllocations; ++i) {
        Node* const node = pool.New(i);
        CHECK(node != nullptr);
        if (node != nullptr) {
            nodes.push_back(node);
        }
    }

    CHECK(nodes.size() == kAllocations);
    CHECK(Node::constructs == kAllocations);
    CHECK(Node::destructs == 0);
    CHECK(pool.block_count() < kAllocations / 100);

    const std::size_t original_block_count = pool.block_count();
    std::mt19937 generator(0x5EED1234U);
    std::shuffle(nodes.begin(), nodes.end(), generator);
    for (Node* const node : nodes) {
        pool.Delete(node);
    }

    CHECK(Node::constructs == kAllocations);
    CHECK(Node::destructs == kAllocations);
    CHECK(pool.freelist_size() == kAllocations);

    Node* const expected_reuse = nodes.back();
    Node* const reused = pool.New(kAllocations);
    CHECK(reused == expected_reuse);
    CHECK(pool.block_count() == original_block_count);
    CHECK(pool.freelist_size() == kAllocations - 1);
    pool.Delete(reused);

    CHECK(Node::constructs == Node::destructs);
}

struct Tiny {
    unsigned char value;
};

struct Normal {
    std::uint64_t first;
    std::uint64_t second;
};

struct alignas(64) Aligned64 {
    unsigned char bytes[65];
};

template <typename T>
void CheckTypeAlignment(std::size_t count) {
    ObjectPool<T, 4 * 1024> pool;
    std::vector<T*> objects;
    objects.reserve(count);
    constexpr std::size_t kExpectedAlignment =
        alignof(T) > alignof(void*) ? alignof(T) : alignof(void*);

    for (std::size_t i = 0; i < count; ++i) {
        T* const object = pool.New();
        CHECK(object != nullptr);
        if (object != nullptr) {
            CHECK(reinterpret_cast<std::uintptr_t>(object) %
                      kExpectedAlignment ==
                  0);
            objects.push_back(object);
        }
    }
    for (T* const object : objects) {
        pool.Delete(object);
    }
}

void TestSlotSizesAndAlignment() {
    static_assert(sizeof(Tiny) < sizeof(void*));
    static_assert(alignof(Aligned64) == 64);

    CheckTypeAlignment<Tiny>(1200);
    CheckTypeAlignment<Normal>(300);
    CheckTypeAlignment<Aligned64>(100);
}

struct ConstructionFailure {};

struct Throwing {
    static std::size_t attempts;
    static std::size_t constructs;
    static std::size_t destructs;

    Throwing(bool should_throw, int input) : value(input) {
        ++attempts;
        if (should_throw) {
            throw ConstructionFailure{};
        }
        ++constructs;
    }

    ~Throwing() {
        ++destructs;
    }

    int value;
};

std::size_t Throwing::attempts = 0;
std::size_t Throwing::constructs = 0;
std::size_t Throwing::destructs = 0;

void TestConstructorExceptionSafety() {
    Throwing::attempts = 0;
    Throwing::constructs = 0;
    Throwing::destructs = 0;

    ObjectPool<Throwing> pool;
    bool threw = false;
    try {
        (void)pool.New(true, 1);
    } catch (const ConstructionFailure&) {
        threw = true;
    }

    CHECK(threw);
    CHECK(Throwing::attempts == 1);
    CHECK(Throwing::constructs == 0);
    CHECK(Throwing::destructs == 0);
    CHECK(pool.block_count() == 1);
    CHECK(pool.freelist_size() == 1);

    Throwing* const object = pool.New(false, 2);
    CHECK(object != nullptr);
    if (object != nullptr) {
        CHECK(pool.block_count() == 1);
        CHECK(pool.freelist_size() == 0);
        CHECK(object->value == 2);
        pool.Delete(object);
    }

    CHECK(Throwing::attempts == 2);
    CHECK(Throwing::constructs == 1);
    CHECK(Throwing::destructs == 1);
    CHECK(pool.freelist_size() == 1);
}

void TestDeleteNull() {
    ObjectPool<Tiny> pool;
    pool.Delete(nullptr);
    CHECK(pool.block_count() == 0);
    CHECK(pool.freelist_size() == 0);

    Tiny* const object = pool.New();
    CHECK(object != nullptr);
    if (object != nullptr) {
        const std::size_t block_count = pool.block_count();
        const std::size_t freelist_size = pool.freelist_size();
        pool.Delete(nullptr);
        CHECK(pool.block_count() == block_count);
        CHECK(pool.freelist_size() == freelist_size);
        pool.Delete(object);
    }
}

struct Large {
    std::array<std::uint64_t, 16> values;
};

void TestDestructorFreesAllBlocks() {
    CHECK(GetOsAllocatedBytes() - GetOsFreedBytes() == 0);

    {
        ObjectPool<Large, 4 * 1024> pool;
        std::vector<Large*> objects;
        objects.reserve(100);
        for (std::size_t i = 0; i < 100; ++i) {
            Large* const object = pool.New();
            CHECK(object != nullptr);
            if (object != nullptr) {
                objects.push_back(object);
            }
        }
        for (Large* const object : objects) {
            pool.Delete(object);
        }
        CHECK(GetOsAllocatedBytes() > GetOsFreedBytes());
    }

    CHECK(GetOsAllocatedBytes() - GetOsFreedBytes() == 0);
}

}  // namespace

int main() {
    TestRandomAllocationAndReuse();
    TestSlotSizesAndAlignment();
    TestConstructorExceptionSafety();
    TestDeleteNull();
    TestDestructorFreesAllBlocks();
    return g_failures == 0 ? 0 : 1;
}
