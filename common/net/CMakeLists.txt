cmake_minimum_required(VERSION 3.20)
project(te_net VERSION 0.1.0 DESCRIPTION "Lightweight Reactor networking library" LANGUAGES CXX)

option(TE_NET_ENABLE_ASAN "Enable AddressSanitizer" OFF)
option(TE_NET_ENABLE_TSAN "Enable ThreadSanitizer" OFF)
option(TE_NET_ENABLE_UBSAN "Enable UndefinedBehaviorSanitizer" OFF)
option(TE_NET_BUILD_TESTS "Build te_net tests when embedded in another project" OFF)

if(TE_NET_ENABLE_ASAN AND TE_NET_ENABLE_TSAN)
    message(FATAL_ERROR "TE_NET_ENABLE_ASAN and TE_NET_ENABLE_TSAN cannot be enabled together")
endif()

set(TE_NET_SANITIZER_COMPILE_OPTIONS "")
set(TE_NET_SANITIZER_LINK_OPTIONS "")

if(TE_NET_ENABLE_ASAN)
    list(APPEND TE_NET_SANITIZER_COMPILE_OPTIONS -fsanitize=address -fno-omit-frame-pointer)
    list(APPEND TE_NET_SANITIZER_LINK_OPTIONS -fsanitize=address)
endif()
if(TE_NET_ENABLE_TSAN)
    list(APPEND TE_NET_SANITIZER_COMPILE_OPTIONS -fsanitize=thread -fno-omit-frame-pointer)
    list(APPEND TE_NET_SANITIZER_LINK_OPTIONS -fsanitize=thread)
endif()
if(TE_NET_ENABLE_UBSAN)
    list(APPEND TE_NET_SANITIZER_COMPILE_OPTIONS -fsanitize=undefined -fno-omit-frame-pointer)
    list(APPEND TE_NET_SANITIZER_LINK_OPTIONS -fsanitize=undefined)
endif()

set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)

add_library(te_net STATIC
    src/acceptor.cc
    src/base/async_logging.cc
    src/base/countdown_latch.cc
    src/base/current_thread.cc
    src/base/file_util.cc
    src/base/log_file.cc
    src/base/log_stream.cc
    src/base/logging.cc
    src/base/thread.cc
    src/base/thread_pool.cc
    src/base/timestamp.cc
    src/buffer.cc
    src/channel.cc
    src/connector.cc
    src/epoll_poller.cc
    src/event_loop.cc
    src/event_loop_thread.cc
    src/event_loop_thread_pool.cc
    src/http/http_context.cc
    src/http/http_response.cc
    src/http/http_server.cc
    src/inet_address.cc
    src/poll_poller.cc
    src/poller.cc
    src/socket.cc
    src/sockets_ops.cc
    src/tcp_client.cc
    src/tcp_connection.cc
    src/tcp_server.cc
    src/timer.cc
    src/timer_queue.cc
    src/udp_socket.cc
    src/version.cc
)
add_library(te::net ALIAS te_net)
set_target_properties(te_net PROPERTIES CXX_EXTENSIONS OFF)

target_compile_features(te_net PUBLIC cxx_std_17)
target_include_directories(te_net
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)
target_link_libraries(te_net PUBLIC Threads::Threads)
target_compile_options(te_net PRIVATE -Wall -Wextra -Wpedantic -Werror)

if(TE_NET_SANITIZER_COMPILE_OPTIONS)
    target_compile_options(te_net PUBLIC ${TE_NET_SANITIZER_COMPILE_OPTIONS})
    target_link_options(te_net INTERFACE ${TE_NET_SANITIZER_LINK_OPTIONS})
endif()

if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    include(CTest)
endif()
if((CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR AND BUILD_TESTING) OR TE_NET_BUILD_TESTS)
    add_subdirectory(tests)
endif()
