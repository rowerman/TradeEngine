cmake_minimum_required(VERSION 3.20)

project(
  AlgoEngine
  VERSION 0.1.0
  DESCRIPTION "Event-driven algo execution engine for TradeEngine"
  LANGUAGES CXX
)

if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
  set(CMAKE_CXX_STANDARD 20)
  set(CMAKE_CXX_STANDARD_REQUIRED ON)
  set(CMAKE_CXX_EXTENSIONS OFF)
  set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
  include(CTest)
endif()

if(NOT TARGET trading_common::trading_common)
  add_subdirectory(
    "${CMAKE_CURRENT_SOURCE_DIR}/../trading_common"
    "${CMAKE_BINARY_DIR}/_deps/trading_common"
  )
endif()

add_library(
  algo_engine
  STATIC
    src/algo_engine.cc
    src/chase_policy.cc
    src/child_order_tracker.cc
    src/executors/iceberg_executor.cc
    src/executors/pov_executor.cc
    src/executors/sniper_executor.cc
    src/executors/twap_executor.cc
    src/executors/vwap_executor.cc
    src/execution_metrics.cc
    src/parent_order_manager.cc
    src/risk_guard.cc
    src/timer_wheel.cc
    src/version.cc
)
add_library(algo::engine ALIAS algo_engine)

set_target_properties(algo_engine PROPERTIES CXX_EXTENSIONS OFF)

target_compile_features(algo_engine PUBLIC cxx_std_20)
target_include_directories(
  algo_engine
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(
  algo_engine
  PUBLIC
    trading_common::trading_common
)
target_compile_options(
  algo_engine
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR AND BUILD_TESTING)
  find_package(GTest CONFIG REQUIRED)
  add_subdirectory(tests)
endif()
