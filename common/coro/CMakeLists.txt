cmake_minimum_required(VERSION 3.20)
project(te_coro VERSION 0.1.0 DESCRIPTION "Lightweight stackless coroutine library" LANGUAGES CXX)

option(TE_CORO_ENABLE_ASAN "Enable AddressSanitizer" OFF)
option(TE_CORO_ENABLE_TSAN "Enable ThreadSanitizer" OFF)
option(TE_CORO_ENABLE_UBSAN "Enable UndefinedBehaviorSanitizer" OFF)
option(TE_CORO_BUILD_TESTS "Build te_coro tests when embedded in another project" OFF)

if(TE_CORO_ENABLE_ASAN AND TE_CORO_ENABLE_TSAN)
    message(FATAL_ERROR "TE_CORO_ENABLE_ASAN and TE_CORO_ENABLE_TSAN cannot be enabled together")
endif()

set(TE_CORO_SANITIZER_COMPILE_OPTIONS "")
set(TE_CORO_SANITIZER_LINK_OPTIONS "")

if(TE_CORO_ENABLE_ASAN)
    list(APPEND TE_CORO_SANITIZER_COMPILE_OPTIONS -fsanitize=address -fno-omit-frame-pointer)
    list(APPEND TE_CORO_SANITIZER_LINK_OPTIONS -fsanitize=address)
endif()
if(TE_CORO_ENABLE_TSAN)
    list(APPEND TE_CORO_SANITIZER_COMPILE_OPTIONS -fsanitize=thread -fno-omit-frame-pointer)
    list(APPEND TE_CORO_SANITIZER_LINK_OPTIONS -fsanitize=thread)
endif()
if(TE_CORO_ENABLE_UBSAN)
    list(APPEND TE_CORO_SANITIZER_COMPILE_OPTIONS -fsanitize=undefined -fno-omit-frame-pointer)
    list(APPEND TE_CORO_SANITIZER_LINK_OPTIONS -fsanitize=undefined)
endif()

set(_te_coro_probe_dir "${CMAKE_CURRENT_BINARY_DIR}/cmake_probe")
set(_te_coro_probe_src "${_te_coro_probe_dir}/check_coroutine.cc")
if(NOT DEFINED TE_CORO_HAS_COROUTINE)
    file(WRITE "${_te_coro_probe_src}" [=[
#include <coroutine>

struct Probe {
    struct promise_type {
        Probe get_return_object() noexcept {
            return Probe{std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() noexcept { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };

    std::coroutine_handle<promise_type> handle;
};

Probe MakeProbe() { co_return; }

int main() {
    auto probe = MakeProbe();
    probe.handle.resume();
    probe.handle.destroy();
    return 0;
}
]=])

    try_compile(TE_CORO_HAS_COROUTINE
        "${_te_coro_probe_dir}"
        "${_te_coro_probe_src}"
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
        OUTPUT_VARIABLE _te_coro_probe_output
    )
    if(NOT TE_CORO_HAS_COROUTINE)
        unset(TE_CORO_HAS_COROUTINE CACHE)
        message(FATAL_ERROR
            "C++20 <coroutine> support is required to build te_coro.\n${_te_coro_probe_output}")
    endif()
endif()

set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)

add_library(te_coro_headers INTERFACE)
add_library(te::coro_headers ALIAS te_coro_headers)
target_compile_features(te_coro_headers INTERFACE cxx_std_20)
target_include_directories(te_coro_headers
    INTERFACE
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)
target_link_libraries(te_coro_headers INTERFACE Threads::Threads)

if(TE_CORO_SANITIZER_COMPILE_OPTIONS)
    target_compile_options(te_coro_headers INTERFACE $<BUILD_INTERFACE:${TE_CORO_SANITIZER_COMPILE_OPTIONS}>)
    target_link_options(te_coro_headers INTERFACE $<BUILD_INTERFACE:${TE_CORO_SANITIZER_LINK_OPTIONS}>)
endif()

add_library(te_coro STATIC
    src/thread_pool_executor.cc
    src/version.cc
)
add_library(te::coro ALIAS te_coro)
set_target_properties(te_coro PROPERTIES CXX_EXTENSIONS OFF)
target_compile_features(te_coro PUBLIC cxx_std_20)
target_link_libraries(te_coro PUBLIC te_coro_headers)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(te_coro PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()

if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    include(CTest)
endif()
if((CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR AND BUILD_TESTING) OR TE_CORO_BUILD_TESTS)
    if(TE_CORO_BUILD_TESTS)
        enable_testing()
    endif()
    add_subdirectory(tests)
endif()
