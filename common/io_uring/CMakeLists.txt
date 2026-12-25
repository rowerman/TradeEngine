cmake_minimum_required(VERSION 3.20)
project(te_io_uring VERSION 0.1.0 DESCRIPTION "Lightweight native Linux io_uring engine" LANGUAGES CXX)

option(TE_IO_URING_ENABLE_ASAN "Enable AddressSanitizer" OFF)
option(TE_IO_URING_ENABLE_TSAN "Enable ThreadSanitizer" OFF)
option(TE_IO_URING_ENABLE_UBSAN "Enable UndefinedBehaviorSanitizer" OFF)
option(TE_IO_URING_BUILD_TESTS "Build te_io_uring tests when embedded in another project" OFF)
option(TE_IO_URING_BUILD_NET_ADAPTER_TESTS "Build optional te::net IoUringPoller adapter tests" OFF)

if(TE_IO_URING_ENABLE_ASAN AND TE_IO_URING_ENABLE_TSAN)
    message(FATAL_ERROR
        "TE_IO_URING_ENABLE_ASAN and TE_IO_URING_ENABLE_TSAN cannot be enabled together")
endif()

set(TE_IO_URING_SANITIZER_COMPILE_OPTIONS "")
set(TE_IO_URING_SANITIZER_LINK_OPTIONS "")

if(TE_IO_URING_ENABLE_ASAN)
    list(APPEND TE_IO_URING_SANITIZER_COMPILE_OPTIONS
        -fsanitize=address
        -fno-omit-frame-pointer
    )
    list(APPEND TE_IO_URING_SANITIZER_LINK_OPTIONS -fsanitize=address)
endif()
if(TE_IO_URING_ENABLE_TSAN)
    list(APPEND TE_IO_URING_SANITIZER_COMPILE_OPTIONS
        -fsanitize=thread
        -fno-omit-frame-pointer
    )
    list(APPEND TE_IO_URING_SANITIZER_LINK_OPTIONS -fsanitize=thread)
endif()
if(TE_IO_URING_ENABLE_UBSAN)
    list(APPEND TE_IO_URING_SANITIZER_COMPILE_OPTIONS
        -fsanitize=undefined
        -fno-omit-frame-pointer
    )
    list(APPEND TE_IO_URING_SANITIZER_LINK_OPTIONS -fsanitize=undefined)
endif()

add_library(te_io_uring_sanitizers INTERFACE)
if(TE_IO_URING_SANITIZER_COMPILE_OPTIONS)
    target_compile_options(
        te_io_uring_sanitizers
        INTERFACE
            ${TE_IO_URING_SANITIZER_COMPILE_OPTIONS}
    )
    target_link_options(
        te_io_uring_sanitizers
        INTERFACE
            ${TE_IO_URING_SANITIZER_LINK_OPTIONS}
    )
endif()

add_library(te_io_uring STATIC
    src/buffer_ring.cc
    src/cqe.cc
    src/fixed_buffers.cc
    src/fixed_files.cc
    src/io_ring.cc
    src/ops_control.cc
    src/ops_file.cc
    src/ops_net.cc
    src/probe.cc
    src/ring_memory.cc
    src/sqe.cc
)
add_library(te::io_uring ALIAS te_io_uring)
set_target_properties(te_io_uring PROPERTIES CXX_EXTENSIONS OFF)
target_compile_features(te_io_uring PUBLIC cxx_std_17)
target_compile_options(te_io_uring PRIVATE -Wall -Wextra -Wpedantic -Werror)
if(TE_IO_URING_ENABLE_TSAN AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    # Avoid GCC -Werror=tsan on std::atomic_thread_fence.
    target_compile_options(te_io_uring PRIVATE -Wno-tsan)
endif()

target_include_directories(te_io_uring
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(
    te_io_uring
    PUBLIC
        $<BUILD_INTERFACE:te_io_uring_sanitizers>
)

if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    include(CTest)
endif()
if((CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR AND BUILD_TESTING)
    OR TE_IO_URING_BUILD_TESTS)
    add_subdirectory(tests)
endif()

if(TE_IO_URING_BUILD_NET_ADAPTER_TESTS)
    enable_testing()
    if(NOT TARGET te::net)
        add_subdirectory(
            ${CMAKE_CURRENT_SOURCE_DIR}/../net
            ${CMAKE_CURRENT_BINARY_DIR}/te_net_adapter_dep
        )
    endif()
    add_executable(
        te_io_uring_net_poller_test
        tests/net_io_uring_poller_test.cc
    )
    set_target_properties(
        te_io_uring_net_poller_test
        PROPERTIES CXX_EXTENSIONS OFF
    )
    target_compile_features(te_io_uring_net_poller_test PRIVATE cxx_std_17)
    target_link_libraries(
        te_io_uring_net_poller_test
        PRIVATE
            te::io_uring
            te::net
    )
    target_include_directories(
        te_io_uring_net_poller_test
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/adapters
    )
    target_compile_options(
        te_io_uring_net_poller_test
        PRIVATE
            -Wall
            -Wextra
            -Wpedantic
            -Werror
    )
    add_test(
        NAME te_io_uring_net_poller_test
        COMMAND te_io_uring_net_poller_test
    )
endif()
