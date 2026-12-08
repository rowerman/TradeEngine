cmake_minimum_required(VERSION 3.20)

project(
  matchcore
  VERSION 0.1.0
  DESCRIPTION "Core matching engine for TradeEngine"
  LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(
  TRADING_COMMON_SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../trading_common"
  CACHE PATH
  "trading_common source directory"
)

if(NOT TARGET trading_common::trading_common)
  if(NOT EXISTS "${TRADING_COMMON_SOURCE_DIR}/CMakeLists.txt")
    message(
      FATAL_ERROR
      "trading_common not found at ${TRADING_COMMON_SOURCE_DIR}; "
      "set TRADING_COMMON_SOURCE_DIR to its source directory"
    )
  endif()
  add_subdirectory(
    "${TRADING_COMMON_SOURCE_DIR}"
    "${CMAKE_BINARY_DIR}/_deps/trading_common"
  )
endif()

add_library(
  matchcore
  STATIC
    src/book/order_book.cc
    src/engine/egress_router.cc
)
add_library(matchcore::matchcore ALIAS matchcore)

target_compile_features(matchcore PUBLIC cxx_std_20)
target_include_directories(
  matchcore
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(
  matchcore
  PUBLIC
    trading_common::trading_common
)
target_compile_options(
  matchcore
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

option(
  MATCHCORE_BUILD_BENCHMARKS
  "Build MatchCore performance benchmarks"
  OFF
)

include(CTest)
if(BUILD_TESTING)
  find_package(GTest CONFIG REQUIRED)
  add_subdirectory(tests)
endif()

if(MATCHCORE_BUILD_BENCHMARKS)
  add_executable(
    match_bench
    tests/bench/match_bench.cc
  )
  target_link_libraries(
    match_bench
    PRIVATE
      matchcore::matchcore
  )
  target_compile_options(
    match_bench
    PRIVATE
      -Wall
      -Wextra
      -Wpedantic
      -Werror
  )
endif()
