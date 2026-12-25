cmake_minimum_required(VERSION 3.20)

project(
  TradeEngine
  VERSION 0.2.0
  DESCRIPTION "Low-latency trading engine and Raft storage workspace"
  LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(CTest)

option(BUILD_TELEMETRY "Build the telemetry module" OFF)
option(BUILD_EVENT_BUS "Build the shared-memory event bus module" OFF)
option(BUILD_GATEWAY "Build the external gateway module" OFF)
option(BUILD_NET "Build the common/net Reactor networking library (te::net)" OFF)
option(BUILD_CORO "Build the common/coro C++20 coroutine library (te::coro)" OFF)
option(BUILD_TCMALLOC_LITE "Build the common/tcmalloc_lite memory allocator (te::tcmalloc_lite)" OFF)

# 公共数据结构库（供 common / raft_storage / trade_engine 共同复用）
if(NOT TARGET common_ds::common_ds)
  add_subdirectory(common/common_ds)
endif()

if(BUILD_NET)
  if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/common/net/CMakeLists.txt")
    message(
      FATAL_ERROR
      "BUILD_NET is ON but common/net/CMakeLists.txt does not exist"
    )
  endif()
  if(NOT TARGET te::net)
    add_subdirectory(common/net)
  endif()
endif()

if(BUILD_CORO)
  if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/common/coro/CMakeLists.txt")
    message(
      FATAL_ERROR
      "BUILD_CORO is ON but common/coro/CMakeLists.txt does not exist"
    )
  endif()
  if(NOT TARGET te::coro)
    add_subdirectory(common/coro)
  endif()
endif()

if(BUILD_TCMALLOC_LITE)
  if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/common/tcmalloc_lite/CMakeLists.txt")
    message(
      FATAL_ERROR
      "BUILD_TCMALLOC_LITE is ON but common/tcmalloc_lite/CMakeLists.txt does not exist"
    )
  endif()
  if(NOT TARGET te::tcmalloc_lite)
    add_subdirectory(common/tcmalloc_lite)
  endif()
endif()

if(BUILD_EVENT_BUS)
  if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/trade_engine/event_bus/CMakeLists.txt")
    message(
      FATAL_ERROR
      "BUILD_EVENT_BUS is ON but trade_engine/event_bus/CMakeLists.txt does not exist"
    )
  endif()
  add_subdirectory(trade_engine/event_bus)
endif()

if(BUILD_TELEMETRY)
  if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/common/telemetry/CMakeLists.txt")
    message(
      FATAL_ERROR
      "BUILD_TELEMETRY is ON but common/telemetry/CMakeLists.txt does not exist"
    )
  endif()
  add_subdirectory(common/telemetry)
endif()

add_subdirectory(trade_engine/bridge)

if(BUILD_TELEMETRY AND TARGET matchcore::matchcore AND
   NOT TARGET telemetry_latency_baseline)
  add_executable(
    telemetry_latency_baseline
    common/telemetry/tools/latency_baseline_benchmark.cc
  )
  set_target_properties(
    telemetry_latency_baseline
    PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/telemetry"
  )
  target_link_libraries(
    telemetry_latency_baseline
    PRIVATE
      telemetry::telemetry
      matchcore::matchcore
  )
  target_compile_options(
    telemetry_latency_baseline
    PRIVATE
      -Wall
      -Wextra
      -Wpedantic
      -Werror
  )
endif()

if(BUILD_GATEWAY)
  if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/trade_engine/gateway/CMakeLists.txt")
    message(
      FATAL_ERROR
      "BUILD_GATEWAY is ON but trade_engine/gateway/CMakeLists.txt does not exist"
    )
  endif()
  add_subdirectory(trade_engine/gateway)
endif()
