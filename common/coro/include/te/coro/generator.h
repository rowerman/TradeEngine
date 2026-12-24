#pragma once

#include <cassert>
#include <coroutine>
#include <cstddef>
#include <exception>
#include <iterator>
#include <memory>
#include <ranges>
#include <type_traits>
#include <utility>

namespace te::coro {

namespace detail {

template <typename RawValueType, bool IsMutableLValueRef>
struct GeneratorYieldBase;

template <typename RawValueType>
struct GeneratorYieldBase<RawValueType, true> {
    std::suspend_always yield_value(RawValueType& value) noexcept {
        current_value_ = std::addressof(value);
        return {};
    }

    std::suspend_always yield_value(const RawValueType&) = delete;

    void ClearValue() noexcept { current_value_ = nullptr; }

    [[nodiscard]] RawValueType* value() const noexcept {
        return current_value_;
    }

private:
    RawValueType* current_value_{nullptr};
};

template <typename RawValueType>
struct GeneratorYieldBase<RawValueType, false> {
    std::suspend_always yield_value(const RawValueType& value) noexcept {
        current_value_ = std::addressof(value);
        return {};
    }

    void ClearValue() noexcept { current_value_ = nullptr; }

    [[nodiscard]] const RawValueType* value() const noexcept {
        return current_value_;
    }

private:
    const RawValueType* current_value_{nullptr};
};

}  // namespace detail

// Lazy single-pass sequence generator driven by `co_yield`.
//
// Design notes:
// - `initial_suspend()` returns `std::suspend_always{}` so the coroutine body
//   does not start until `begin()` is called.
// - `final_suspend()` returns `std::suspend_always{}` (`noexcept`) so checking
//   `handle_.done()` and rethrowing captured exceptions after resume remain
//   memory-safe.
// - For value types `U`, `const U`, and `const U&`, `yield_value` accepts
//   `const U&` and stores `std::addressof(value)`. Any temporary created in a
//   `co_yield` full-expression stays alive in the suspended coroutine frame
//   until the next resume or frame destruction.
// - For non-const lvalue reference `U&`, `yield_value` accepts only `U&` and
//   deletes `const U&` to prevent binding to temporaries or const objects.
// - `co_await` is disabled inside generator bodies.
// - Strictly move-only; destroying a `Generator` before exhaustion safely
//   destroys the suspended coroutine frame and unwinds local RAII objects.
// - Calling `begin()` again on an already-started `Generator` advances to the
//   next yielded value and invalidates any previously obtained iterator.
template <typename T>
class [[nodiscard]] Generator {
    static_assert(!std::is_void_v<T>, "Generator<void> is not supported");
    static_assert(!std::is_rvalue_reference_v<T>,
                  "Generator<T&&> is not supported");

    using RawValueType = std::remove_reference_t<T>;
    static constexpr bool kIsMutableLValueRef =
        std::is_lvalue_reference_v<T> && !std::is_const_v<RawValueType>;

    using StoredPointer = std::conditional_t<kIsMutableLValueRef,
                                             RawValueType*,
                                             const RawValueType*>;
    using Reference = std::conditional_t<kIsMutableLValueRef,
                                         RawValueType&,
                                         const RawValueType&>;
    using IterValueType = std::remove_cvref_t<T>;

public:
    class promise_type;
    using handle_type = std::coroutine_handle<promise_type>;

    class promise_type
        : public detail::GeneratorYieldBase<RawValueType, kIsMutableLValueRef> {
    public:
        Generator get_return_object() noexcept {
            return Generator{handle_type::from_promise(*this)};
        }

        std::suspend_always initial_suspend() const noexcept { return {}; }
        std::suspend_always final_suspend() const noexcept { return {}; }
        void return_void() const noexcept {}

        template <typename Awaitable>
        void await_transform(Awaitable&&) = delete;

        void unhandled_exception() noexcept {
            exception_ = std::current_exception();
        }

        void RethrowIfException() {
            if (exception_) {
                std::rethrow_exception(std::exchange(exception_, nullptr));
            }
        }

    private:
        std::exception_ptr exception_{};
    };

    class Iterator {
    public:
        using iterator_concept = std::input_iterator_tag;
        using value_type = IterValueType;
        using difference_type = std::ptrdiff_t;
        using reference = Reference;
        using pointer = StoredPointer;

        Iterator() noexcept = default;
        explicit Iterator(handle_type handle) noexcept : handle_(handle) {}

        Iterator(const Iterator&) = delete;
        Iterator& operator=(const Iterator&) = delete;

        Iterator(Iterator&& other) noexcept
            : handle_(std::exchange(other.handle_, nullptr)) {}

        Iterator& operator=(Iterator&& other) noexcept {
            if (this != &other) {
                handle_ = std::exchange(other.handle_, nullptr);
            }
            return *this;
        }

        ~Iterator() = default;

        Iterator& operator++() {
            assert(handle_ && !handle_.done());
            handle_.promise().ClearValue();
            handle_.resume();
            handle_.promise().RethrowIfException();
            return *this;
        }

        void operator++(int) { ++(*this); }

        [[nodiscard]] reference operator*() const noexcept {
            assert(handle_ && !handle_.done());
            const pointer ptr = handle_.promise().value();
            assert(ptr != nullptr);
            return *ptr;
        }

        [[nodiscard]] pointer operator->() const noexcept {
            assert(handle_ && !handle_.done());
            const pointer ptr = handle_.promise().value();
            assert(ptr != nullptr);
            return ptr;
        }

        [[nodiscard]] friend bool operator==(
            const Iterator& it, std::default_sentinel_t) noexcept {
            return !it.handle_ || it.handle_.done();
        }

    private:
        handle_type handle_{};
    };

    using iterator = Iterator;

    Generator() noexcept = default;

    Generator(const Generator&) = delete;
    Generator& operator=(const Generator&) = delete;

    Generator(Generator&& other) noexcept
        : handle_(std::exchange(other.handle_, nullptr)) {}

    Generator& operator=(Generator&& other) noexcept {
        if (this != &other) {
            if (handle_) {
                handle_.destroy();
            }
            handle_ = std::exchange(other.handle_, nullptr);
        }
        return *this;
    }

    ~Generator() {
        if (handle_) {
            handle_.destroy();
        }
    }

    [[nodiscard]] bool valid() const noexcept {
        return static_cast<bool>(handle_);
    }

    [[nodiscard]] bool done() const noexcept {
        return !handle_ || handle_.done();
    }

    // Advances to the first yielded value and returns an iterator pointing to
    // it, or a sentinel-equal iterator if empty/already completed.
    [[nodiscard]] Iterator begin() {
        if (!handle_ || handle_.done()) {
            return Iterator{};
        }
        handle_.promise().ClearValue();
        handle_.resume();
        handle_.promise().RethrowIfException();
        return Iterator{handle_};
    }

    [[nodiscard]] std::default_sentinel_t end() const noexcept { return {}; }

private:
    explicit Generator(handle_type handle) noexcept : handle_(handle) {}

    handle_type handle_{};
};

}  // namespace te::coro

template <typename T>
inline constexpr bool std::ranges::enable_view<te::coro::Generator<T>> = true;
