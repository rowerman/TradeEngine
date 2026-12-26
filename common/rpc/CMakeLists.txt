cmake_minimum_required(VERSION 3.20)
project(
    te_rpc
    VERSION 0.1.0
    DESCRIPTION "Lightweight coroutine-based RPC library"
    LANGUAGES CXX
)

option(TE_RPC_ENABLE_ASAN "Enable AddressSanitizer" OFF)
option(TE_RPC_ENABLE_TSAN "Enable ThreadSanitizer" OFF)
option(TE_RPC_ENABLE_UBSAN "Enable UndefinedBehaviorSanitizer" OFF)
option(TE_RPC_BUILD_TESTS "Build te_rpc tests when embedded in another project" OFF)

if(TE_RPC_ENABLE_ASAN AND TE_RPC_ENABLE_TSAN)
    message(FATAL_ERROR "TE_RPC_ENABLE_ASAN and TE_RPC_ENABLE_TSAN cannot be enabled together")
endif()

if(TARGET te::net OR TARGET te::coro)
    if(TE_RPC_ENABLE_ASAN
       AND ((TARGET te::net AND TE_NET_ENABLE_TSAN)
            OR (TARGET te::coro AND TE_CORO_ENABLE_TSAN)))
        message(FATAL_ERROR "TE_RPC_ENABLE_ASAN conflicts with ThreadSanitizer in embedded dependencies")
    endif()
    if(TE_RPC_ENABLE_TSAN
       AND ((TARGET te::net AND TE_NET_ENABLE_ASAN)
            OR (TARGET te::coro AND TE_CORO_ENABLE_ASAN)))
        message(FATAL_ERROR "TE_RPC_ENABLE_TSAN conflicts with AddressSanitizer in embedded dependencies")
    endif()
    if(TE_RPC_ENABLE_TSAN
       AND ((TARGET te::net AND NOT TE_NET_ENABLE_TSAN)
            OR (TARGET te::coro AND NOT TE_CORO_ENABLE_TSAN)))
        message(WARNING "TE_RPC_ENABLE_TSAN is enabled without ThreadSanitizer in an embedded dependency")
    endif()
endif()

set(TE_RPC_SANITIZER_COMPILE_OPTIONS "")
set(TE_RPC_SANITIZER_LINK_OPTIONS "")

if(TE_RPC_ENABLE_ASAN)
    list(APPEND TE_RPC_SANITIZER_COMPILE_OPTIONS -fsanitize=address -fno-omit-frame-pointer)
    list(APPEND TE_RPC_SANITIZER_LINK_OPTIONS -fsanitize=address)
endif()
if(TE_RPC_ENABLE_TSAN)
    list(APPEND TE_RPC_SANITIZER_COMPILE_OPTIONS -fsanitize=thread -fno-omit-frame-pointer)
    list(APPEND TE_RPC_SANITIZER_LINK_OPTIONS -fsanitize=thread)
endif()
if(TE_RPC_ENABLE_UBSAN)
    list(APPEND TE_RPC_SANITIZER_COMPILE_OPTIONS -fsanitize=undefined -fno-omit-frame-pointer)
    list(APPEND TE_RPC_SANITIZER_LINK_OPTIONS -fsanitize=undefined)
endif()

if(NOT TARGET te::net)
    if(TE_RPC_ENABLE_ASAN)
        set(TE_NET_ENABLE_ASAN ON)
    endif()
    if(TE_RPC_ENABLE_TSAN)
        set(TE_NET_ENABLE_TSAN ON)
    endif()
    if(TE_RPC_ENABLE_UBSAN)
        set(TE_NET_ENABLE_UBSAN ON)
    endif()
    add_subdirectory(
        "${CMAKE_CURRENT_SOURCE_DIR}/../net"
        "${CMAKE_CURRENT_BINARY_DIR}/te_net_build"
    )
endif()

if(NOT TARGET te::coro)
    if(TE_RPC_ENABLE_ASAN)
        set(TE_CORO_ENABLE_ASAN ON)
    endif()
    if(TE_RPC_ENABLE_TSAN)
        set(TE_CORO_ENABLE_TSAN ON)
    endif()
    if(TE_RPC_ENABLE_UBSAN)
        set(TE_CORO_ENABLE_UBSAN ON)
    endif()
    add_subdirectory(
        "${CMAKE_CURRENT_SOURCE_DIR}/../coro"
        "${CMAKE_CURRENT_BINARY_DIR}/te_coro_build"
    )
endif()

add_library(
    te_rpc
    STATIC
        src/version.cc
        src/circuit_breaker.cc
        src/codec.cc
        src/connection_pool.cc
        src/event_loop_executor.cc
        src/load_balancer.cc
        src/pending_call_table.cc
        src/retry_policy.cc
        src/rpc_channel.cc
        src/rpc_client.cc
        src/rpc_server.cc
)
add_library(te::rpc ALIAS te_rpc)
set_target_properties(te_rpc PROPERTIES CXX_EXTENSIONS OFF)
target_compile_features(te_rpc PUBLIC cxx_std_20)
target_include_directories(
    te_rpc
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)
target_link_libraries(te_rpc PUBLIC te::net te::coro)

if(TE_RPC_SANITIZER_COMPILE_OPTIONS)
    target_compile_options(te_rpc PUBLIC $<BUILD_INTERFACE:${TE_RPC_SANITIZER_COMPILE_OPTIONS}>)
    target_link_options(te_rpc INTERFACE $<BUILD_INTERFACE:${TE_RPC_SANITIZER_LINK_OPTIONS}>)
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(te_rpc PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()

if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    include(CTest)
endif()
if((CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR AND BUILD_TESTING) OR TE_RPC_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
