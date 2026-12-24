#include "te/coro/generator.h"

#include <coroutine>
#include <cstdio>
#include <iterator>
#include <ranges>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using te::coro::Generator;

struct MoveOnly {
    explicit MoveOnly(int v) : value(v) {}
    MoveOnly(const MoveOnly&) = delete;
    MoveOnly& operator=(const MoveOnly&) = delete;
    MoveOnly(MoveOnly&& other) noexcept : value(other.value) {
        other.value = -1;
    }
    MoveOnly& operator=(MoveOnly&& other) noexcept {
        if (this != &other) {
            value = other.value;
            other.value = -1;
        }
        return *this;
    }
    int value;
};

struct WeirdAddressOf {
    explicit WeirdAddressOf(int v) : value(v) {}
    int value;

    WeirdAddressOf* operator&() noexcept { return nullptr; }
    const WeirdAddressOf* operator&() const noexcept { return nullptr; }
};

struct ScopeCounter {
    explicit ScopeCounter(int& count) : alive(count) { ++alive; }
    ScopeCounter(const ScopeCounter&) = delete;
    ScopeCounter& operator=(const ScopeCounter&) = delete;
    ~ScopeCounter() { --alive; }
    int& alive;
};

template <typename Promise, typename Arg>
concept CanYieldValue = requires(Promise& p, Arg&& arg) {
    p.yield_value(std::forward<Arg>(arg));
};

template <typename Promise, typename Arg>
concept CanAwaitTransform = requires(Promise& p, Arg&& arg) {
    p.await_transform(std::forward<Arg>(arg));
};

// Compile-time contract checks.
static_assert(!std::is_copy_constructible_v<Generator<int>>);
static_assert(!std::is_copy_assignable_v<Generator<int>>);
static_assert(std::is_nothrow_move_constructible_v<Generator<int>>);
static_assert(std::is_nothrow_move_assignable_v<Generator<int>>);

static_assert(!std::is_copy_constructible_v<Generator<int&>>);
static_assert(!std::is_copy_assignable_v<Generator<int&>>);
static_assert(std::is_nothrow_move_constructible_v<Generator<int&>>);
static_assert(std::is_nothrow_move_assignable_v<Generator<int&>>);

static_assert(!std::is_copy_constructible_v<Generator<const int&>>);
static_assert(!std::is_copy_assignable_v<Generator<const int&>>);
static_assert(std::is_nothrow_move_constructible_v<Generator<const int&>>);
static_assert(std::is_nothrow_move_assignable_v<Generator<const int&>>);

static_assert(std::input_iterator<Generator<int>::Iterator>);
static_assert(
    std::sentinel_for<std::default_sentinel_t, Generator<int>::Iterator>);
static_assert(std::ranges::input_range<Generator<int>>);
static_assert(std::ranges::view<Generator<int>>);
static_assert(
    std::is_void_v<decltype(std::declval<Generator<int>::Iterator&>()++)>);

static_assert(std::input_iterator<Generator<int&>::Iterator>);
static_assert(std::ranges::input_range<Generator<int&>>);
static_assert(std::ranges::view<Generator<int&>>);
static_assert(std::is_same_v<std::iter_reference_t<Generator<int&>::Iterator>,
                             int&>);

static_assert(std::input_iterator<Generator<const int&>::Iterator>);
static_assert(std::ranges::input_range<Generator<const int&>>);
static_assert(std::ranges::view<Generator<const int&>>);
static_assert(
    std::is_same_v<std::iter_reference_t<Generator<const int&>::Iterator>,
                   const int&>);
static_assert(
    std::is_same_v<std::iter_value_t<Generator<const int&>::Iterator>, int>);

static_assert(std::input_iterator<Generator<const int>::Iterator>);
static_assert(std::ranges::input_range<Generator<const int>>);
static_assert(std::ranges::view<Generator<const int>>);
static_assert(
    std::is_same_v<std::iter_value_t<Generator<const int>::Iterator>, int>);

static_assert(std::input_iterator<Generator<std::string>::Iterator>);
static_assert(std::ranges::input_range<Generator<std::string>>);
static_assert(std::ranges::view<Generator<std::string>>);

static_assert(std::input_iterator<Generator<MoveOnly>::Iterator>);
static_assert(std::ranges::input_range<Generator<MoveOnly>>);
static_assert(std::ranges::view<Generator<MoveOnly>>);

static_assert(std::is_copy_constructible_v<Generator<int>::Iterator> == false);
static_assert(std::is_nothrow_move_constructible_v<Generator<int>::Iterator>);
static_assert(std::is_nothrow_move_assignable_v<Generator<int>::Iterator>);

// Yield constraints: Generator<int&> rejects const lvalues and rvalues.
static_assert(CanYieldValue<Generator<int&>::promise_type, int&>);
static_assert(!CanYieldValue<Generator<int&>::promise_type, const int&>);
static_assert(!CanYieldValue<Generator<int&>::promise_type, int>);
static_assert(!CanYieldValue<Generator<int&>::promise_type, int&&>);

// Generator<int> and Generator<const int&> accept lvalues, const lvalues, rvalues.
static_assert(CanYieldValue<Generator<int>::promise_type, int&>);
static_assert(CanYieldValue<Generator<int>::promise_type, const int&>);
static_assert(CanYieldValue<Generator<int>::promise_type, int>);
static_assert(CanYieldValue<Generator<const int&>::promise_type, int&>);
static_assert(CanYieldValue<Generator<const int&>::promise_type, const int&>);
static_assert(CanYieldValue<Generator<const int&>::promise_type, int>);

// co_await is disabled inside Generator coroutine bodies.
static_assert(!CanAwaitTransform<Generator<int>::promise_type,
                                 std::suspend_never>);
static_assert(!CanAwaitTransform<Generator<int&>::promise_type,
                                 std::suspend_always>);

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::fprintf(stderr, "CHECK FAILED at line %d: %s\n", line, expr);
        ++g_failures;
    }
}

#define CHECK(expr) Check(static_cast<bool>(expr), #expr, __LINE__)

Generator<int> Fibonacci() {
    int a = 0;
    int b = 1;
    while (true) {
        co_yield a;
        const int next = a + b;
        a = b;
        b = next;
    }
}

Generator<int> Empty() {
    co_return;
}

Generator<std::string> Strings() {
    co_yield "alpha";
    std::string local = "beta";
    co_yield local;
    co_yield std::string{"gamma"};
}

Generator<WeirdAddressOf> WeirdItems() {
    WeirdAddressOf a{11};
    co_yield a;
    co_yield WeirdAddressOf{22};
}

Generator<MoveOnly> MoveOnlyItems() {
    MoveOnly a{7};
    co_yield a;
    co_yield MoveOnly{9};
}

Generator<int&> MutateRefs(std::vector<int>& vec) {
    for (int& item : vec) {
        co_yield item;
    }
}

Generator<const int&> ReadConstRefs(const std::vector<int>& vec) {
    for (const int& item : vec) {
        co_yield item;
    }
    co_yield 999;
}

Generator<const int> ConstValues() {
    const int x = 5;
    co_yield x;
    co_yield 6;
}

Generator<int> LazyTracker(int& steps, int& alive) {
    ScopeCounter counter{alive};
    ++steps;
    co_yield 10;
    ++steps;
    co_yield 20;
    ++steps;
    co_yield 30;
}

Generator<int> ThrowImmediately() {
    throw std::runtime_error("boom-start");
    co_yield 1;
}

Generator<int> ThrowMidway(int& alive) {
    ScopeCounter counter{alive};
    co_yield 100;
    co_yield 200;
    throw std::runtime_error("boom-mid");
}

Generator<int> InfiniteWithGuard(int& alive) {
    ScopeCounter counter{alive};
    for (int i = 0;; ++i) {
        co_yield i;
    }
}

void TestFibonacciAndBreak() {
    auto gen = Fibonacci();
    std::vector<int> values;
    for (auto x : gen) {
        values.push_back(x);
        if (values.size() == 8) {
            break;
        }
    }
    const std::vector<int> expected{0, 1, 1, 2, 3, 5, 8, 13};
    CHECK(values == expected);
}

void TestRangesTake() {
    auto gen = Fibonacci();
    std::vector<int> values;
    for (auto x : std::move(gen) | std::views::take(6)) {
        values.push_back(x);
    }
    const std::vector<int> expected{0, 1, 1, 2, 3, 5};
    CHECK(values == expected);
}

void TestEmptyAndDefault() {
    Generator<int> default_gen;
    CHECK(!default_gen.valid());
    CHECK(default_gen.done());
    auto default_it = default_gen.begin();
    CHECK(default_it == default_gen.end());
    CHECK(default_gen.end() == default_it);

    int count = 0;
    for (auto x : default_gen) {
        (void)x;
        ++count;
    }
    CHECK(count == 0);

    auto empty_gen = Empty();
    CHECK(empty_gen.valid());
    CHECK(!empty_gen.done());
    for (auto x : empty_gen) {
        (void)x;
        ++count;
    }
    CHECK(count == 0);
    CHECK(empty_gen.done());
}

void TestStringsAndOverloadedAddressOf() {
    auto sgen = Strings();
    std::vector<std::string> out;
    for (const auto& s : sgen) {
        out.push_back(s);
    }
    CHECK(out.size() == 3);
    CHECK(out[0] == "alpha");
    CHECK(out[1] == "beta");
    CHECK(out[2] == "gamma");

    auto wgen = WeirdItems();
    int sum = 0;
    for (auto it = wgen.begin(); it != wgen.end(); it++) {
        sum += it->value;
    }
    CHECK(sum == 33);

    auto mgen = MoveOnlyItems();
    int msum = 0;
    for (const auto& item : mgen) {
        msum += item.value;
    }
    CHECK(msum == 16);
}

void TestReferencesAndConstValues() {
    std::vector<int> data{1, 2, 3, 4};
    for (int& ref : MutateRefs(data)) {
        ref *= 10;
    }
    const std::vector<int> expected{10, 20, 30, 40};
    CHECK(data == expected);

    std::vector<int> seen;
    for (const int& ref : ReadConstRefs(data)) {
        seen.push_back(ref);
    }
    const std::vector<int> expected_const{10, 20, 30, 40, 999};
    CHECK(seen == expected_const);

    std::vector<int> const_vals;
    for (auto v : ConstValues()) {
        const_vals.push_back(v);
    }
    const std::vector<int> expected_cv{5, 6};
    CHECK(const_vals == expected_cv);
}

void TestLazyStartAndEarlyBreakDestruction() {
    int steps = 0;
    int alive = 0;
    {
        auto gen = LazyTracker(steps, alive);
        CHECK(gen.valid());
        CHECK(!gen.done());
        CHECK(steps == 0);
        CHECK(alive == 0);

        auto it = gen.begin();
        CHECK(steps == 1);
        CHECK(alive == 1);
        CHECK(*it == 10);

        ++it;
        CHECK(steps == 2);
        CHECK(*it == 20);
    }
    CHECK(alive == 0);
    CHECK(steps == 2);

    {
        auto inf = InfiniteWithGuard(alive);
        CHECK(alive == 0);
        int last = -1;
        for (auto x : inf) {
            CHECK(alive == 1);
            last = x;
            if (x == 5) {
                break;
            }
        }
        CHECK(last == 5);
        CHECK(alive == 1);
    }
    CHECK(alive == 0);
}

void TestExceptions() {
    bool caught_start = false;
    auto start_gen = ThrowImmediately();
    try {
        (void)start_gen.begin();
    } catch (const std::runtime_error& e) {
        caught_start = std::string{e.what()} == "boom-start";
    }
    CHECK(caught_start);
    CHECK(start_gen.done());
    // Subsequent begin() returns sentinel without rethrowing.
    CHECK(start_gen.begin() == start_gen.end());

    int alive = 0;
    bool caught_mid = false;
    std::vector<int> values;
    {
        auto mid_gen = ThrowMidway(alive);
        try {
            for (auto x : mid_gen) {
                values.push_back(x);
            }
        } catch (const std::runtime_error& e) {
            caught_mid = std::string{e.what()} == "boom-mid";
        }
        CHECK(mid_gen.done());
    }
    CHECK(caught_mid);
    CHECK(alive == 0);
    const std::vector<int> expected{100, 200};
    CHECK(values == expected);
}

void TestMoveSemantics() {
    int alive = 0;
    {
        auto g1 = InfiniteWithGuard(alive);
        CHECK(g1.valid());
        auto g2 = std::move(g1);
        CHECK(!g1.valid());
        CHECK(g1.done());
        CHECK(g2.valid());

        // Self-move-assignment must be safe and preserve the active generator.
        auto* p = &g2;
        g2 = std::move(*p);
        CHECK(g2.valid());

        auto it = g2.begin();
        CHECK(alive == 1);
        CHECK(*it == 0);
        ++it;
        CHECK(*it == 1);

        // Move-assigning over an active generator must destroy the old frame.
        int alive2 = 0;
        {
            auto g3 = InfiniteWithGuard(alive2);
            auto it3 = g3.begin();
            CHECK(alive2 == 1);
            CHECK(*it3 == 0);
            g3 = std::move(g2);
            CHECK(alive2 == 0);
            CHECK(alive == 1);
            CHECK(!g2.valid());
            CHECK(g3.valid());

            auto it3_next = g3.begin();
            CHECK(*it3_next == 2);
        }
        CHECK(alive == 0);
        CHECK(alive2 == 0);
    }
    CHECK(alive == 0);

    // Move iterator.
    auto fib = Fibonacci();
    auto it1 = fib.begin();
    auto it2 = std::move(it1);
    CHECK(it1 == fib.end());
    CHECK(it2 != fib.end());
    CHECK(*it2 == 0);
    ++it2;
    CHECK(*it2 == 1);
}

}  // namespace

int main() {
    TestFibonacciAndBreak();
    TestRangesTake();
    TestEmptyAndDefault();
    TestStringsAndOverloadedAddressOf();
    TestReferencesAndConstValues();
    TestLazyStartAndEarlyBreakDestruction();
    TestExceptions();
    TestMoveSemantics();

    if (g_failures != 0) {
        std::fprintf(stderr, "Total failures: %d\n", g_failures);
        return 1;
    }
    std::printf("All te_coro_generator_test checks passed.\n");
    return 0;
}
