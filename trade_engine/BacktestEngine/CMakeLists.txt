cmake_minimum_required(VERSION 3.20)

project(
  BacktestEngine
  VERSION 0.1.0
  DESCRIPTION "Event-driven quantitative backtesting engine for TradeEngine"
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

find_package(Threads REQUIRED)

add_library(
  backtest_engine
  STATIC
    src/version.cc
    src/csv_feed.cc
    src/binary_tick_feed.cc
    src/daily_bar_adapter.cc
    src/multi_symbol_merger.cc
    src/matching_simulator.cc
    src/fee_and_constraint.cc
    src/bar_matcher.cc
    src/l2_queue_matcher.cc
    src/slippage_model.cc
    src/portfolio.cc
    src/parameter_sweep.cc
    src/performance_analyzer.cc
    src/report_exporter.cc
    src/walk_forward.cc
)
add_library(backtest::engine ALIAS backtest_engine)

set_target_properties(backtest_engine PROPERTIES CXX_EXTENSIONS OFF)

target_compile_features(backtest_engine PUBLIC cxx_std_20)
target_include_directories(
  backtest_engine
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(
  backtest_engine
  PUBLIC
    trading_common::trading_common
  PRIVATE
    Threads::Threads
)
target_compile_options(
  backtest_engine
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
