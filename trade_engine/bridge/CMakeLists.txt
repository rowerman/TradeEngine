cmake_minimum_required(VERSION 3.20)

project(
  tradebridge
  VERSION 0.1.0
  DESCRIPTION "Trading module orchestration and system verification"
  LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(Threads REQUIRED)
include(CTest)

if(DEFINED BUILD_TELEMETRY)
  set(TRADEBRIDGE_ENABLE_TELEMETRY_DEFAULT "${BUILD_TELEMETRY}")
else()
  set(TRADEBRIDGE_ENABLE_TELEMETRY_DEFAULT OFF)
endif()
option(
  TRADEBRIDGE_ENABLE_TELEMETRY
  "Enable telemetry integration in TradeBridge"
  "${TRADEBRIDGE_ENABLE_TELEMETRY_DEFAULT}"
)

set(TRADEBRIDGE_BUILD_TESTING "${BUILD_TESTING}")
set(BUILD_TESTING OFF)

if(NOT TARGET trading_common::trading_common)
  add_subdirectory(
    "${CMAKE_CURRENT_SOURCE_DIR}/../trading_common"
    "${CMAKE_BINARY_DIR}/_deps/trading_common"
  )
endif()

if(NOT TARGET matchcore::matchcore)
  set(MATCHCORE_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
  set(MATCHCORE_BUILD_RAFTPD_ADAPTER OFF CACHE BOOL "" FORCE)
  set(MATCHCORE_BUILD_RAFTKV_SNAPSHOT OFF CACHE BOOL "" FORCE)
  add_subdirectory(
    "${CMAKE_CURRENT_SOURCE_DIR}/../MatchEngine"
    "${CMAKE_BINARY_DIR}/_deps/matchcore"
  )
endif()

set(RISKGATE_ENABLE_ASAN OFF CACHE BOOL "" FORCE)
set(RISKGATE_ENABLE_TSAN OFF CACHE BOOL "" FORCE)
add_subdirectory(
  "${CMAKE_CURRENT_SOURCE_DIR}/../PretradeRisk"
  "${CMAKE_BINARY_DIR}/_deps/riskgate"
)

set(FEEDHUB_WITH_DUCKDB ON CACHE BOOL "" FORCE)
set(FEEDHUB_WITH_KV_STORE OFF CACHE BOOL "" FORCE)
set(FEEDHUB_WITH_RAFT_PROXY OFF CACHE BOOL "" FORCE)
add_subdirectory(
  "${CMAKE_CURRENT_SOURCE_DIR}/../FeedHub"
  "${CMAKE_BINARY_DIR}/_deps/feedhub"
)

set(OMSLEDGER_ENABLE_ASAN OFF CACHE BOOL "" FORCE)
set(OMSLEDGER_ENABLE_TSAN OFF CACHE BOOL "" FORCE)
set(OMSLEDGER_ENABLE_FULL_CLUSTER_TEST OFF CACHE BOOL "" FORCE)
add_subdirectory(
  "${CMAKE_CURRENT_SOURCE_DIR}/../OmsLedger"
  "${CMAKE_BINARY_DIR}/_deps/omsledger"
)

if(TRADEBRIDGE_ENABLE_TELEMETRY AND NOT TARGET telemetry::telemetry)
  add_subdirectory(
    "${CMAKE_CURRENT_SOURCE_DIR}/../../common/telemetry"
    "${CMAKE_BINARY_DIR}/_deps/telemetry"
  )
endif()

set(BUILD_TESTING "${TRADEBRIDGE_BUILD_TESTING}")

add_library(
  tradebridge_runtime
  STATIC
    src/runtime/feed_bridge.cc
    src/runtime/recovery_orchestrator.cc
    src/runtime/trading_runtime.cc
)
add_library(tradebridge::runtime ALIAS tradebridge_runtime)

target_compile_features(tradebridge_runtime PUBLIC cxx_std_20)
target_include_directories(
  tradebridge_runtime
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(
  tradebridge_runtime
  PUBLIC
    matchcore::matchcore
    riskgate::riskgate
    feedhub::feedhub
    omsledger::omsledger
    Threads::Threads
)
if(TRADEBRIDGE_ENABLE_TELEMETRY)
  target_link_libraries(
    tradebridge_runtime
    PUBLIC
      telemetry::telemetry
  )
  target_compile_definitions(
    tradebridge_runtime
    PUBLIC
      TRADEBRIDGE_ENABLE_TELEMETRY=1
  )
else()
  target_compile_definitions(
    tradebridge_runtime
    PUBLIC
      TRADEBRIDGE_ENABLE_TELEMETRY=0
  )
endif()
target_compile_options(
  tradebridge_runtime
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_library(
  tradebridge_replay
  STATIC
    src/replay/ashare_replay_driver.cc
)
add_library(tradebridge::replay ALIAS tradebridge_replay)

target_compile_features(tradebridge_replay PUBLIC cxx_std_20)
target_include_directories(
  tradebridge_replay
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(
  tradebridge_replay
  PUBLIC
    tradebridge::runtime
  PRIVATE
    feedhub::duckdb_daily_bar_source
)
target_compile_options(
  tradebridge_replay
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_library(
  tradebridge_audit
  STATIC
    src/audit/system_invariant_auditor.cc
)
add_library(tradebridge::audit ALIAS tradebridge_audit)

target_compile_features(tradebridge_audit PUBLIC cxx_std_20)
target_include_directories(
  tradebridge_audit
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(
  tradebridge_audit
  PUBLIC
    tradebridge::runtime
)
target_compile_options(
  tradebridge_audit
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

find_package(Protobuf REQUIRED)
protobuf_generate_cpp(TRADECORE_PROTO_SRCS TRADECORE_PROTO_HEADERS
  proto/trade_core.proto
)

add_library(tradecore_proto STATIC ${TRADECORE_PROTO_SRCS})
target_include_directories(
  tradecore_proto
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}>
)
target_compile_definitions(
  tradecore_proto
  PUBLIC
    PROTOBUF_MESSAGE_GLOBALS_TEMPORARY_OPTOUT
)
target_link_libraries(
  tradecore_proto
  PUBLIC
    protobuf::libprotobuf
)

add_executable(
  tradebridge_cluster
  src/app/full_cluster_main.cc
)

target_compile_features(tradebridge_cluster PRIVATE cxx_std_20)
target_link_libraries(
  tradebridge_cluster
  PRIVATE
    tradebridge::replay
    tradebridge::audit
    raftproxy_pd_proto
    raftkv_rpc
    tradecore_proto
)
target_compile_options(
  tradebridge_cluster
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_executable(
  tradecore_server
  src/app/full_cluster_main.cc
)
target_compile_features(tradecore_server PRIVATE cxx_std_20)
target_link_libraries(
  tradecore_server
  PRIVATE
    tradebridge::replay
    tradebridge::audit
    raftproxy_pd_proto
    raftkv_rpc
    tradecore_proto
)
target_compile_options(
  tradecore_server
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_executable(
  trade_core_cli
  src/app/trade_core_cli.cc
)
target_compile_features(trade_core_cli PRIVATE cxx_std_20)
target_link_libraries(
  trade_core_cli
  PRIVATE
    raftkv_rpc
    tradecore_proto
)
target_include_directories(
  trade_core_cli
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(
  trade_core_cli
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

if(TRADEBRIDGE_BUILD_TESTING)
  enable_testing()
  find_package(GTest CONFIG REQUIRED)
  add_subdirectory(tests)
  if(TARGET te::net AND TARGET te::coro)
    add_executable(
      net_coro_integration_test
      tests/net_coro_integration_test.cc
    )
    target_compile_features(net_coro_integration_test PRIVATE cxx_std_20)
    target_link_libraries(
      net_coro_integration_test
      PRIVATE
        te::net
        te::coro
        GTest::gtest_main
    )
    target_compile_options(
      net_coro_integration_test
      PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Werror
    )
    add_test(NAME net_coro_integration_test COMMAND net_coro_integration_test)
    set_tests_properties(
      net_coro_integration_test
      PROPERTIES
        LABELS integration
        TIMEOUT 60
    )
  endif()
endif()
