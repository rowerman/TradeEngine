cmake_minimum_required(VERSION 3.20)

project(
  telemetry
  VERSION 0.1.0
  DESCRIPTION "Low-overhead latency telemetry for TradeEngine"
  LANGUAGES CXX
)

include(CTest)
find_package(Threads REQUIRED)

option(
  TELEMETRY_ENABLE_RDTSC
  "Use calibrated x86 RDTSC by default for latency timestamps"
  OFF
)

if(NOT TARGET trading_common::trading_common)
  set(_telemetry_build_testing "${BUILD_TESTING}")
  set(BUILD_TESTING OFF)
  add_subdirectory(
    "${CMAKE_CURRENT_SOURCE_DIR}/../../trade_engine/trading_common"
    "${CMAKE_BINARY_DIR}/_deps/trading_common"
  )
  set(BUILD_TESTING "${_telemetry_build_testing}")
endif()

add_library(
  telemetry_core
  STATIC
    src/clock.cc
    src/hdr_histogram.cc
    src/metrics_http_server.cc
    src/metrics_registry.cc
    src/thread_affinity.cc
)
add_library(telemetry::core ALIAS telemetry_core)

target_compile_features(telemetry_core PUBLIC cxx_std_17)
target_include_directories(
  telemetry_core
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(
  telemetry_core
  PUBLIC
    Threads::Threads
)
target_compile_options(
  telemetry_core
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

if(TELEMETRY_ENABLE_RDTSC)
  target_compile_definitions(
    telemetry_core
    PUBLIC
      TELEMETRY_ENABLE_RDTSC=1
  )
endif()

add_library(
  telemetry
  STATIC
    src/latency_histogram_set.cc
    src/latency_tracker.cc
)
add_library(telemetry::telemetry ALIAS telemetry)

target_compile_features(telemetry PUBLIC cxx_std_20)
target_link_libraries(
  telemetry
  PUBLIC
    telemetry::core
    trading_common::trading_common
)
target_compile_options(
  telemetry
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

if(BUILD_TESTING)
  add_subdirectory(tests)
endif()

if(TARGET matchcore::matchcore)
  add_executable(
    telemetry_latency_baseline
    tools/latency_baseline_benchmark.cc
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
