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
  FEEDHUB_DUCKDB_ROOT_DIR
  "/home/devtools/duckdb/1.5.6"
  CACHE PATH
  "DuckDB SDK root directory"
)
set(
  FEEDHUB_DUCKDB_INCLUDE_DIR
  "${FEEDHUB_DUCKDB_ROOT_DIR}/include"
  CACHE PATH
  "DuckDB include directory (contains duckdb.hpp)"
)
set(
  FEEDHUB_DUCKDB_LIBRARY
  "${FEEDHUB_DUCKDB_ROOT_DIR}/lib/libduckdb.so"
  CACHE FILEPATH
  "DuckDB library file"
)

option(FEEDHUB_WITH_KV_STORE "Enable the local KV-store client" OFF)
set(
  FEEDHUB_KV_STORE_SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../../raft_storage/RaftKV"
  CACHE PATH
  "KV-store client source directory"
)

option(FEEDHUB_WITH_RAFT_PROXY "Enable the local RaftProxy client" OFF)
set(
  FEEDHUB_RAFT_PROXY_SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../../raft_storage/RaftProxy"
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

if(FEEDHUB_WITH_KV_STORE)
  find_package(Protobuf REQUIRED)
  include(ExternalProject)

  set(
    FEEDHUB_RAFTKV_BUILD_DIR
    "${CMAKE_BINARY_DIR}/_deps/feedhub_raftkv"
  )
  set(
    FEEDHUB_RAFTKV_LIBRARIES
    raftkv_client
    raftkv_server_lib
    raftkv_rpc
    raftkv_raft
    raftkv_storage
    raftkv_net
    raftkv_proto
    raftkv_common
  )
  set(FEEDHUB_RAFTKV_BYPRODUCTS "")
  foreach(raftkv_library IN LISTS FEEDHUB_RAFTKV_LIBRARIES)
    list(APPEND FEEDHUB_RAFTKV_BYPRODUCTS
      "${FEEDHUB_RAFTKV_BUILD_DIR}/lib${raftkv_library}.a"
    )
  endforeach()

  set(
    FEEDHUB_RAFTKV_CMAKE_ARGS
    "-DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
    "-DVCPKG_MANIFEST_INSTALL=OFF"
  )
  if(CMAKE_TOOLCHAIN_FILE)
    list(APPEND FEEDHUB_RAFTKV_CMAKE_ARGS
      "-DCMAKE_TOOLCHAIN_FILE=${CMAKE_TOOLCHAIN_FILE}"
    )
  endif()
  if(VCPKG_INSTALLED_DIR)
    list(APPEND FEEDHUB_RAFTKV_CMAKE_ARGS
      "-DVCPKG_INSTALLED_DIR=${VCPKG_INSTALLED_DIR}"
    )
  endif()

  ExternalProject_Add(
    feedhub_raftkv_external
    SOURCE_DIR "${FEEDHUB_KV_STORE_SOURCE_DIR}"
    BINARY_DIR "${FEEDHUB_RAFTKV_BUILD_DIR}"
    CMAKE_ARGS ${FEEDHUB_RAFTKV_CMAKE_ARGS}
    BUILD_COMMAND
      "${CMAKE_COMMAND}" --build <BINARY_DIR>
      --config <CONFIG>
      --target raftkv_client raftkv_server_lib
    BUILD_BYPRODUCTS ${FEEDHUB_RAFTKV_BYPRODUCTS}
    INSTALL_COMMAND ""
    UPDATE_COMMAND ""
    EXCLUDE_FROM_ALL
  )

  foreach(raftkv_library IN LISTS FEEDHUB_RAFTKV_LIBRARIES)
    add_library(
      "feedhub_${raftkv_library}"
      STATIC
      IMPORTED
      GLOBAL
    )
    set_target_properties(
      "feedhub_${raftkv_library}"
      PROPERTIES
        IMPORTED_LOCATION
          "${FEEDHUB_RAFTKV_BUILD_DIR}/lib${raftkv_library}.a"
    )
  endforeach()

  target_include_directories(
    feedhub_raftkv_proto
    INTERFACE
      "${FEEDHUB_KV_STORE_SOURCE_DIR}/include"
      "${FEEDHUB_RAFTKV_BUILD_DIR}"
  )
  target_compile_definitions(
    feedhub_raftkv_proto
    INTERFACE
      PROTOBUF_MESSAGE_GLOBALS_TEMPORARY_OPTOUT
  )

  add_library(feedhub_raftkv_client_dependencies INTERFACE)
  add_dependencies(
    feedhub_raftkv_client_dependencies
    feedhub_raftkv_external
  )
  target_include_directories(
    feedhub_raftkv_client_dependencies
    INTERFACE
      "${FEEDHUB_KV_STORE_SOURCE_DIR}/include"
      "${FEEDHUB_RAFTKV_BUILD_DIR}"
  )
  target_link_libraries(
    feedhub_raftkv_client_dependencies
    INTERFACE
      feedhub_raftkv_client
      feedhub_raftkv_rpc
      feedhub_raftkv_net
      feedhub_raftkv_proto
      feedhub_raftkv_common
      protobuf::libprotobuf
      Threads::Threads
  )

  add_library(feedhub_raftkv_server_dependencies INTERFACE)
  add_dependencies(
    feedhub_raftkv_server_dependencies
    feedhub_raftkv_external
  )
  target_include_directories(
    feedhub_raftkv_server_dependencies
    INTERFACE
      "${FEEDHUB_KV_STORE_SOURCE_DIR}/include"
      "${FEEDHUB_RAFTKV_BUILD_DIR}"
  )
  target_link_libraries(
    feedhub_raftkv_server_dependencies
    INTERFACE
      feedhub_raftkv_server_lib
      feedhub_raftkv_raft
      feedhub_raftkv_storage
      feedhub_raftkv_rpc
      feedhub_raftkv_net
      feedhub_raftkv_proto
      feedhub_raftkv_common
      protobuf::libprotobuf
      Threads::Threads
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
    src/recovery/recovery_manager.cc
    src/storage/daily_bar_importer.cc
    src/storage/kv_market_store.cc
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
    trading_common::trading_common
    Threads::Threads
  PRIVATE
    feedhub_build_options
)

option(
  FEEDHUB_BUILD_BENCHMARKS
  "Build FeedHub hot-path benchmarks"
  OFF
)

if(FEEDHUB_BUILD_BENCHMARKS)
  add_executable(
    feedhub_phase2_bench
    tests/bench/phase2_bench.cc
  )
  target_link_libraries(
    feedhub_phase2_bench
    PRIVATE
      feedhub::feedhub
      feedhub_build_options
  )
endif()

if(FEEDHUB_WITH_KV_STORE)
  add_library(
    feedhub_raftkv_market_client
    STATIC
      src/storage/raftkv_market_kv_client.cc
  )
  add_library(
    feedhub::raftkv_market_client
    ALIAS feedhub_raftkv_market_client
  )
  target_compile_features(
    feedhub_raftkv_market_client
    PUBLIC
      cxx_std_20
  )
  target_link_libraries(
    feedhub_raftkv_market_client
    PUBLIC
      feedhub::feedhub
      feedhub_raftkv_client_dependencies
    PRIVATE
      feedhub_build_options
  )
endif()

if(FEEDHUB_WITH_DUCKDB)
  add_library(
    feedhub_duckdb_daily_bar_source
    STATIC
      src/storage/duckdb_daily_bar_source.cc
  )
  add_library(
    feedhub::duckdb_daily_bar_source
    ALIAS feedhub_duckdb_daily_bar_source
  )
  target_compile_features(
    feedhub_duckdb_daily_bar_source
    PUBLIC
      cxx_std_20
  )
  target_include_directories(
    feedhub_duckdb_daily_bar_source
    SYSTEM
    PRIVATE
      "${FEEDHUB_DUCKDB_INCLUDE_DIR}"
  )
  target_link_libraries(
    feedhub_duckdb_daily_bar_source
    PUBLIC
      feedhub::feedhub
    PRIVATE
      feedhub_build_options
      "${FEEDHUB_DUCKDB_LIBRARY}"
  )
endif()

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

