cmake_minimum_required(VERSION 3.20)

project(
  TradeEngine
  VERSION 0.2.0
  DESCRIPTION "Low-latency trading engine"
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

if(BUILD_EVENT_BUS)
  if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/event_bus/CMakeLists.txt")
    message(
      FATAL_ERROR
      "BUILD_EVENT_BUS is ON but event_bus/CMakeLists.txt does not exist"
    )
  endif()
  add_subdirectory(event_bus)
endif()

if(BUILD_TELEMETRY)
  if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/telemetry/CMakeLists.txt")
    message(
      FATAL_ERROR
      "BUILD_TELEMETRY is ON but telemetry/CMakeLists.txt does not exist"
    )
  endif()
  add_subdirectory(telemetry)
endif()

add_subdirectory(bridge)

if(BUILD_TELEMETRY AND TARGET matchcore::matchcore AND
   NOT TARGET telemetry_latency_baseline)
  add_executable(
    telemetry_latency_baseline
    telemetry/tools/latency_baseline_benchmark.cc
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
  if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/gateway/CMakeLists.txt")
    message(
      FATAL_ERROR
      "BUILD_GATEWAY is ON but gateway/CMakeLists.txt does not exist"
    )
  endif()
  add_subdirectory(gateway)
endif()
