cmake_minimum_required(VERSION 3.20)
project(te_sbe VERSION 0.1.0 DESCRIPTION "Zero-copy SBE binary codec library (header-only)" LANGUAGES CXX)

option(TE_SBE_BUILD_TESTS "Build te_sbe tests when embedded in another project" OFF)
option(TE_SBE_ENABLE_ASAN "Enable AddressSanitizer for te_sbe tests" OFF)
option(TE_SBE_ENABLE_UBSAN "Enable UndefinedBehaviorSanitizer for te_sbe tests" OFF)

set(_te_sbe_probe_dir "${CMAKE_CURRENT_BINARY_DIR}/cmake_probe")
file(MAKE_DIRECTORY "${_te_sbe_probe_dir}")

if(NOT DEFINED TE_SBE_HAS_SPAN)
    set(_te_sbe_probe_src "${_te_sbe_probe_dir}/check_span.cc")
    file(WRITE "${_te_sbe_probe_src}" [=[
#include <array>
#include <span>

int main() {
    std::array<int, 3> values{1, 2, 3};
    std::span<int> view{values};
    return view.size() == 3 && view[1] == 2 ? 0 : 1;
}
]=])
    try_compile(TE_SBE_HAS_SPAN
        "${_te_sbe_probe_dir}/span"
        "${_te_sbe_probe_src}"
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
        OUTPUT_VARIABLE _te_sbe_probe_output
    )
    if(NOT TE_SBE_HAS_SPAN)
        unset(TE_SBE_HAS_SPAN CACHE)
        message(FATAL_ERROR
            "Required C++20 feature 'std::span' is not supported by the compiler.\n${_te_sbe_probe_output}")
    endif()
endif()

if(NOT DEFINED TE_SBE_HAS_BIT_CAST)
    set(_te_sbe_probe_src "${_te_sbe_probe_dir}/check_bit_cast.cc")
    file(WRITE "${_te_sbe_probe_src}" [=[
#include <bit>
#include <cstdint>

int main() {
    const float value = 1.0f;
    const auto bits = std::bit_cast<std::uint32_t>(value);
    return bits == 0x3f800000u ? 0 : 1;
}
]=])
    try_compile(TE_SBE_HAS_BIT_CAST
        "${_te_sbe_probe_dir}/bit_cast"
        "${_te_sbe_probe_src}"
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
        OUTPUT_VARIABLE _te_sbe_probe_output
    )
    if(NOT TE_SBE_HAS_BIT_CAST)
        unset(TE_SBE_HAS_BIT_CAST CACHE)
        message(FATAL_ERROR
            "Required C++20 feature 'std::bit_cast' is not supported by the compiler.\n${_te_sbe_probe_output}")
    endif()
endif()

if(NOT DEFINED TE_SBE_HAS_CONCEPTS)
    set(_te_sbe_probe_src "${_te_sbe_probe_dir}/check_concepts.cc")
    file(WRITE "${_te_sbe_probe_src}" [=[
#include <concepts>

template <std::integral T>
constexpr T Twice(T value) {
    return value + value;
}

int main() {
    return Twice(21) == 42 ? 0 : 1;
}
]=])
    try_compile(TE_SBE_HAS_CONCEPTS
        "${_te_sbe_probe_dir}/concepts"
        "${_te_sbe_probe_src}"
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
        OUTPUT_VARIABLE _te_sbe_probe_output
    )
    if(NOT TE_SBE_HAS_CONCEPTS)
        unset(TE_SBE_HAS_CONCEPTS CACHE)
        message(FATAL_ERROR
            "Required C++20 feature 'concepts' is not supported by the compiler.\n${_te_sbe_probe_output}")
    endif()
endif()

set(TE_SBE_SANITIZER_COMPILE_OPTIONS "")
set(TE_SBE_SANITIZER_LINK_OPTIONS "")

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    if(TE_SBE_ENABLE_ASAN)
        list(APPEND TE_SBE_SANITIZER_COMPILE_OPTIONS -fsanitize=address)
        list(APPEND TE_SBE_SANITIZER_LINK_OPTIONS -fsanitize=address)
    endif()
    if(TE_SBE_ENABLE_UBSAN)
        list(APPEND TE_SBE_SANITIZER_COMPILE_OPTIONS -fsanitize=undefined)
        list(APPEND TE_SBE_SANITIZER_LINK_OPTIONS -fsanitize=undefined)
    endif()
    if(TE_SBE_ENABLE_ASAN OR TE_SBE_ENABLE_UBSAN)
        list(APPEND TE_SBE_SANITIZER_COMPILE_OPTIONS -fno-omit-frame-pointer)
    endif()
endif()

add_library(te_sbe INTERFACE)
add_library(te::sbe ALIAS te_sbe)
target_compile_features(te_sbe INTERFACE cxx_std_20)
target_include_directories(te_sbe
    INTERFACE
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    include(CTest)
endif()
if((CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR AND BUILD_TESTING)
    OR TE_SBE_BUILD_TESTS)
    if(TE_SBE_BUILD_TESTS)
        enable_testing()
    endif()
    add_subdirectory(tests)
endif()
