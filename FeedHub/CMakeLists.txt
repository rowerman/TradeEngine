cmake_minimum_required(VERSION 3.20)

project(
  feedhub
  VERSION 0.1.0
  DESCRIPTION "Market data feed handler and bar aggregator"
  LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(Threads REQUIRED)

set(
  FEEDHUB_TRADING_COMMON_SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../trading_common"
  CACHE PATH
  "trading_common source directory"
)

if(NOT TARGET trading_common::trading_common)
  if(NOT EXISTS "${FEEDHUB_TRADING_COMMON_SOURCE_DIR}/CMakeLists.txt")
    message(
      FATAL_ERROR
      "trading_common not found at ${FEEDHUB_TRADING_COMMON_SOURCE_DIR}; "
      "set FEEDHUB_TRADING_COMMON_SOURCE_DIR to its source directory"
    )
  endif()
  add_subdirectory(
    "${FEEDHUB_TRADING_COMMON_SOURCE_DIR}"
    "${CMAKE_BINARY_DIR}/_deps/trading_common"
  )
endif()

set(
  FEEDHUB_MATCHCORE_SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../MatchEngine"
  CACHE PATH
  "MatchCore source directory"
)

if(NOT TARGET matchcore::matchcore)
  if(NOT EXISTS "${FEEDHUB_MATCHCORE_SOURCE_DIR}/CMakeLists.txt")
    message(
      FATAL_ERROR
      "MatchCore not found at ${FEEDHUB_MATCHCORE_SOURCE_DIR}; "
      "set FEEDHUB_MATCHCORE_SOURCE_DIR to its source directory"
    )
  endif()
  # FeedHub 只复用 MatchCore 库，不构建其测试。
  set(feedhub_saved_build_testing "${BUILD_TESTING}")
  set(BUILD_TESTING OFF)
  add_subdirectory(
    "${FEEDHUB_MATCHCORE_SOURCE_DIR}"
    "${CMAKE_BINARY_DIR}/_deps/matchcore"
  )
  set(BUILD_TESTING "${feedhub_saved_build_testing}")
  unset(feedhub_saved_build_testing)
endif()

option(FEEDHUB_WITH_DUCKDB "Enable the local DuckDB data source" OFF)
set(
  FEEDHUB_DUCKDB_INCLUDE_DIR
  ""
  CACHE PATH
  "DuckDB include directory (contains duckdb.hpp)"
)
set(
  FEEDHUB_DUCKDB_LIBRARY
  ""
  CACHE FILEPATH
  "DuckDB library file"
)

option(FEEDHUB_WITH_KV_STORE "Enable the local KV-store client" OFF)
set(
  FEEDHUB_KV_STORE_SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../../Raft/RaftKV"
  CACHE PATH
  "KV-store client source directory"
)

option(FEEDHUB_WITH_RAFT_PROXY "Enable the local RaftProxy client" OFF)
set(
  FEEDHUB_RAFT_PROXY_SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../../Raft/RaftProxy"
  CACHE PATH
  "RaftProxy source directory"
)

if(FEEDHUB_WITH_DUCKDB)
  if(
    NOT EXISTS "${FEEDHUB_DUCKDB_INCLUDE_DIR}/duckdb.hpp"
    OR NOT EXISTS "${FEEDHUB_DUCKDB_LIBRARY}"
  )
    message(
      FATAL_ERROR
      "DuckDB is enabled but FEEDHUB_DUCKDB_INCLUDE_DIR or "
      "FEEDHUB_DUCKDB_LIBRARY is invalid"
    )
  endif()
endif()

if(
  FEEDHUB_WITH_KV_STORE
  AND NOT EXISTS "${FEEDHUB_KV_STORE_SOURCE_DIR}/CMakeLists.txt"
)
  message(
    FATAL_ERROR
    "KV-store not found at ${FEEDHUB_KV_STORE_SOURCE_DIR}; "
    "set FEEDHUB_KV_STORE_SOURCE_DIR to its source directory"
  )
endif()

if(
  FEEDHUB_WITH_RAFT_PROXY
  AND NOT EXISTS "${FEEDHUB_RAFT_PROXY_SOURCE_DIR}/CMakeLists.txt"
)
  message(
    FATAL_ERROR
    "RaftProxy not found at ${FEEDHUB_RAFT_PROXY_SOURCE_DIR}; "
    "set FEEDHUB_RAFT_PROXY_SOURCE_DIR to its source directory"
  )
endif()

add_library(feedhub_build_options INTERFACE)
target_compile_options(
  feedhub_build_options
  INTERFACE
    $<$<COMPILE_LANG_AND_ID:CXX,GNU,Clang>:-Wall>
    $<$<COMPILE_LANG_AND_ID:CXX,GNU,Clang>:-Wextra>
    $<$<COMPILE_LANG_AND_ID:CXX,GNU,Clang>:-Wpedantic>
    $<$<COMPILE_LANG_AND_ID:CXX,GNU,Clang>:-Werror>
)

add_library(
  feedhub
  STATIC
    src/aggregator/bar_aggregator.cc
    src/book/l2_order_book.cc
    src/integration/matchcore_feed_sink.cc
)
add_library(feedhub::feedhub ALIAS feedhub)
target_compile_features(feedhub PUBLIC cxx_std_20)
target_include_directories(
  feedhub
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(
  feedhub
  PUBLIC
    matchcore::matchcore
    Threads::Threads
  PRIVATE
    feedhub_build_options
)

include(CTest)
if(BUILD_TESTING)
  find_package(GTest CONFIG REQUIRED)
  add_subdirectory(tests)
endif()

message(
  STATUS
  "FeedHub optional dependencies: DuckDB=${FEEDHUB_WITH_DUCKDB}, "
  "KV-store=${FEEDHUB_WITH_KV_STORE}, "
  "RaftProxy=${FEEDHUB_WITH_RAFT_PROXY}"
)

