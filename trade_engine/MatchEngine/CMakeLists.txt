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
    src/auction/call_auction.cc
    src/book/order_book.cc
    src/engine/egress_router.cc
    src/ha/leader_lease_client.cc
    src/ha/standby_runner.cc
    src/persist/kv_snapshot_store.cc
    src/session/trading_session_fsm.cc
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

option(
  MATCHCORE_BUILD_RAFTPD_ADAPTER
  "Build the RaftPD trade ID range adapter"
  OFF
)
option(
  MATCHCORE_BUILD_RAFTKV_SNAPSHOT
  "Build the RaftKV snapshot KV adapter"
  OFF
)
option(
  MATCHCORE_ENABLE_TCMALLOC_LITE
  "Enable optional te::tcmalloc_lite allocator adapter for MatchEngine"
  OFF
)
set(
  RAFTPD_SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../../raft_storage/RaftPD"
  CACHE PATH
  "RaftPD source directory for the trade ID range adapter"
)

if(MATCHCORE_BUILD_RAFTPD_ADAPTER)
  if(NOT EXISTS "${RAFTPD_SOURCE_DIR}/CMakeLists.txt")
    message(
      FATAL_ERROR
      "RaftPD not found at ${RAFTPD_SOURCE_DIR}; "
      "set RAFTPD_SOURCE_DIR to its source directory"
    )
  endif()
  if(NOT RAFTKV_SOURCE_DIR)
    if(EXISTS "${RAFTPD_SOURCE_DIR}/../RaftKV/CMakeLists.txt")
      set(
        RAFTKV_SOURCE_DIR
        "${RAFTPD_SOURCE_DIR}/../RaftKV"
        CACHE PATH
        "RaftKV source directory used by RaftPD"
      )
    elseif(EXISTS "${RAFTPD_SOURCE_DIR}/../KV-store/CMakeLists.txt")
      set(
        RAFTKV_SOURCE_DIR
        "${RAFTPD_SOURCE_DIR}/../KV-store"
        CACHE PATH
        "RaftKV source directory used by RaftPD"
      )
    else()
      message(
        FATAL_ERROR
        "RaftKV not found next to ${RAFTPD_SOURCE_DIR}; "
        "set RAFTKV_SOURCE_DIR to its source directory"
      )
    endif()
  endif()
  if(NOT EXISTS "${RAFTKV_SOURCE_DIR}/CMakeLists.txt")
    message(
      FATAL_ERROR
      "RaftKV not found at ${RAFTKV_SOURCE_DIR}; "
      "set RAFTKV_SOURCE_DIR to its source directory"
    )
  endif()

  include(ExternalProject)
  set(MATCHCORE_RAFTPD_BUILD_DIR "${CMAKE_BINARY_DIR}/_deps/raftpd")
  set(
    MATCHCORE_RAFTPD_METADATA_LIBRARY
    "${MATCHCORE_RAFTPD_BUILD_DIR}/libraftpd_metadata.a"
  )
  set(MATCHCORE_RAFTPD_CMAKE_ARGS
    "-DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
    "-DRAFTKV_SOURCE_DIR=${RAFTKV_SOURCE_DIR}"
    "-DVCPKG_MANIFEST_INSTALL=OFF"
  )
  if(CMAKE_TOOLCHAIN_FILE)
    list(APPEND MATCHCORE_RAFTPD_CMAKE_ARGS
      "-DCMAKE_TOOLCHAIN_FILE=${CMAKE_TOOLCHAIN_FILE}"
    )
  endif()
  if(VCPKG_INSTALLED_DIR)
    list(APPEND MATCHCORE_RAFTPD_CMAKE_ARGS
      "-DVCPKG_INSTALLED_DIR=${VCPKG_INSTALLED_DIR}"
    )
  endif()

  ExternalProject_Add(
    matchcore_raftpd_external
    SOURCE_DIR "${RAFTPD_SOURCE_DIR}"
    BINARY_DIR "${MATCHCORE_RAFTPD_BUILD_DIR}"
    CMAKE_ARGS ${MATCHCORE_RAFTPD_CMAKE_ARGS}
    BUILD_COMMAND
      "${CMAKE_COMMAND}" --build <BINARY_DIR>
      --config <CONFIG> --target raftpd_metadata
    BUILD_BYPRODUCTS "${MATCHCORE_RAFTPD_METADATA_LIBRARY}"
    INSTALL_COMMAND ""
    UPDATE_COMMAND ""
    EXCLUDE_FROM_ALL
  )

  add_library(matchcore_raftpd_metadata STATIC IMPORTED GLOBAL)
  set_target_properties(
    matchcore_raftpd_metadata
    PROPERTIES
      IMPORTED_LOCATION "${MATCHCORE_RAFTPD_METADATA_LIBRARY}"
  )
  target_include_directories(
    matchcore_raftpd_metadata
    INTERFACE
      "${RAFTPD_SOURCE_DIR}/include"
      "${RAFTKV_SOURCE_DIR}/include"
  )

  add_library(
    matchcore_raftpd_adapter
    STATIC
      src/integration/raft_trade_id_adapter.cc
  )
  add_library(matchcore::raftpd_adapter ALIAS matchcore_raftpd_adapter)
  target_compile_features(matchcore_raftpd_adapter PUBLIC cxx_std_20)
  target_link_libraries(
    matchcore_raftpd_adapter
    PUBLIC
      matchcore::matchcore
      matchcore_raftpd_metadata
  )
  target_compile_options(
    matchcore_raftpd_adapter
    PRIVATE
      -Wall
      -Wextra
      -Wpedantic
      -Werror
  )
  add_dependencies(
    matchcore_raftpd_adapter
    matchcore_raftpd_external
  )
endif()

if(MATCHCORE_BUILD_RAFTKV_SNAPSHOT)
  if(NOT RAFTKV_SOURCE_DIR)
    set(
      RAFTKV_SOURCE_DIR
      "${CMAKE_CURRENT_SOURCE_DIR}/../../raft_storage/RaftKV"
      CACHE PATH
      "RaftKV source directory used by the snapshot adapter"
    )
  endif()
  if(NOT EXISTS "${RAFTKV_SOURCE_DIR}/CMakeLists.txt")
    message(
      FATAL_ERROR
      "RaftKV not found at ${RAFTKV_SOURCE_DIR}; "
      "set RAFTKV_SOURCE_DIR to its source directory"
    )
  endif()

  find_package(Protobuf REQUIRED)
  find_package(Threads REQUIRED)

  include(ExternalProject)
  set(MATCHCORE_RAFTKV_SNAPSHOT_BUILD_DIR
    "${CMAKE_BINARY_DIR}/_deps/snapshot_raftkv")
  set(MATCHCORE_RAFTKV_SNAPSHOT_LIBRARIES
    raftkv_client
    raftkv_rpc
    raftkv_net
    raftkv_proto
    raftkv_common
  )
  set(MATCHCORE_RAFTKV_SNAPSHOT_BYPRODUCTS "")
  foreach(library_name IN LISTS MATCHCORE_RAFTKV_SNAPSHOT_LIBRARIES)
    list(APPEND MATCHCORE_RAFTKV_SNAPSHOT_BYPRODUCTS
      "${MATCHCORE_RAFTKV_SNAPSHOT_BUILD_DIR}/lib${library_name}.a")
  endforeach()

  set(MATCHCORE_RAFTKV_SNAPSHOT_CMAKE_ARGS
    "-DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
    "-DVCPKG_MANIFEST_INSTALL=OFF"
  )
  if(CMAKE_TOOLCHAIN_FILE)
    list(APPEND MATCHCORE_RAFTKV_SNAPSHOT_CMAKE_ARGS
      "-DCMAKE_TOOLCHAIN_FILE=${CMAKE_TOOLCHAIN_FILE}"
    )
  endif()
  if(VCPKG_INSTALLED_DIR)
    list(APPEND MATCHCORE_RAFTKV_SNAPSHOT_CMAKE_ARGS
      "-DVCPKG_INSTALLED_DIR=${VCPKG_INSTALLED_DIR}"
    )
  endif()

  ExternalProject_Add(
    matchcore_raftkv_snapshot_external
    SOURCE_DIR "${RAFTKV_SOURCE_DIR}"
    BINARY_DIR "${MATCHCORE_RAFTKV_SNAPSHOT_BUILD_DIR}"
    CMAKE_ARGS ${MATCHCORE_RAFTKV_SNAPSHOT_CMAKE_ARGS}
    BUILD_COMMAND
      "${CMAKE_COMMAND}" --build <BINARY_DIR>
      --config <CONFIG> --target raftkv_client
    BUILD_BYPRODUCTS ${MATCHCORE_RAFTKV_SNAPSHOT_BYPRODUCTS}
    INSTALL_COMMAND ""
    UPDATE_COMMAND ""
    EXCLUDE_FROM_ALL
  )

  foreach(library_name IN LISTS MATCHCORE_RAFTKV_SNAPSHOT_LIBRARIES)
    add_library(
      "matchcore_snapshot_${library_name}"
      STATIC
      IMPORTED
      GLOBAL
    )
    set_target_properties(
      "matchcore_snapshot_${library_name}"
      PROPERTIES
        IMPORTED_LOCATION
          "${MATCHCORE_RAFTKV_SNAPSHOT_BUILD_DIR}/lib${library_name}.a"
    )
  endforeach()

  add_library(matchcore_raftkv_snapshot_dependencies INTERFACE)
  add_dependencies(
    matchcore_raftkv_snapshot_dependencies
    matchcore_raftkv_snapshot_external
  )
  target_include_directories(
    matchcore_raftkv_snapshot_dependencies
    INTERFACE
      "${RAFTKV_SOURCE_DIR}/include"
      "${MATCHCORE_RAFTKV_SNAPSHOT_BUILD_DIR}"
  )
  target_link_libraries(
    matchcore_raftkv_snapshot_dependencies
    INTERFACE
      matchcore_snapshot_raftkv_client
      matchcore_snapshot_raftkv_rpc
      matchcore_snapshot_raftkv_net
      matchcore_snapshot_raftkv_proto
      matchcore_snapshot_raftkv_common
      protobuf::libprotobuf
      Threads::Threads
  )

  add_library(
    matchcore_raftkv_snapshot
    STATIC
      src/integration/raftkv_snapshot_kv_client.cc
  )
  add_library(
    matchcore::raftkv_snapshot
    ALIAS matchcore_raftkv_snapshot
  )
  target_compile_features(matchcore_raftkv_snapshot PUBLIC cxx_std_20)
  target_link_libraries(
    matchcore_raftkv_snapshot
    PUBLIC
      matchcore::matchcore
      matchcore_raftkv_snapshot_dependencies
  )
  target_compile_options(
    matchcore_raftkv_snapshot
    PRIVATE
      -Wall
      -Wextra
      -Wpedantic
      -Werror
  )
endif()

if(MATCHCORE_ENABLE_TCMALLOC_LITE)
  if(NOT TARGET te::tcmalloc_lite)
    set(
      TE_TCMALLOC_LITE_SOURCE_DIR
      "${CMAKE_CURRENT_SOURCE_DIR}/../../common/tcmalloc_lite"
      CACHE PATH
      "common/tcmalloc_lite source directory"
    )
    if(NOT EXISTS "${TE_TCMALLOC_LITE_SOURCE_DIR}/CMakeLists.txt")
      message(
        FATAL_ERROR
        "te::tcmalloc_lite not found at ${TE_TCMALLOC_LITE_SOURCE_DIR}; "
        "set TE_TCMALLOC_LITE_SOURCE_DIR to its source directory"
      )
    endif()
    add_subdirectory(
      "${TE_TCMALLOC_LITE_SOURCE_DIR}"
      "${CMAKE_BINARY_DIR}/_deps/te_tcmalloc_lite"
    )
  endif()

  add_library(matchcore_tcmalloc_lite INTERFACE)
  add_library(matchcore::tcmalloc_lite ALIAS matchcore_tcmalloc_lite)
  target_compile_features(matchcore_tcmalloc_lite INTERFACE cxx_std_20)
  target_link_libraries(
    matchcore_tcmalloc_lite
    INTERFACE
      matchcore::matchcore
      te::tcmalloc_lite
  )

  find_package(Threads REQUIRED)
  add_executable(
    allocator_four_way_bench
    tests/bench/allocator_four_way_bench.cc
  )
  target_link_libraries(
    allocator_four_way_bench
    PRIVATE
      matchcore::tcmalloc_lite
      Threads::Threads
  )
  target_compile_options(
    allocator_four_way_bench
    PRIVATE
      -Wall
      -Wextra
      -Wpedantic
      -Werror
  )
endif()

include(CTest)
if(BUILD_TESTING)
  find_package(GTest CONFIG REQUIRED)
  add_subdirectory(tests)
endif()

if(MATCHCORE_BUILD_BENCHMARKS)
  find_package(Threads REQUIRED)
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

  add_executable(
    phase2_order_book_bench
    tests/bench/phase2_order_book_bench.cc
  )
  target_link_libraries(
    phase2_order_book_bench
    PRIVATE
      matchcore::matchcore
  )
  target_compile_options(
    phase2_order_book_bench
    PRIVATE
      -Wall
      -Wextra
      -Wpedantic
      -Werror
  )

  add_executable(
    spin_wait_bench
    tests/bench/spin_wait_bench.cc
  )
  target_link_libraries(
    spin_wait_bench
    PRIVATE
      matchcore::matchcore
      Threads::Threads
  )
  target_compile_options(
    spin_wait_bench
    PRIVATE
      -Wall
      -Wextra
      -Wpedantic
      -Werror
  )
endif()
