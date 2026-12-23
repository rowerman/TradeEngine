cmake_minimum_required(VERSION 3.20)

project(
  omsledger
  VERSION 0.1.0
  DESCRIPTION "Authoritative OMS order and clearing ledger"
  LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(
  TRADING_COMMON_SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../trading_common"
  CACHE PATH
  "trading_common source directory"
)

set(
  OMSLEDGER_EVENT_BUS_SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../event_bus"
  CACHE PATH
  "Shared-memory event bus source directory"
)

set(
  OMSLEDGER_MATCHCORE_SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../MatchEngine"
  CACHE PATH
  "MatchCore source directory"
)

set(
  OMSLEDGER_RISKGATE_SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../PretradeRisk"
  CACHE PATH
  "RiskGate source directory"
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

if(NOT TARGET event_bus::event_bus)
  if(NOT EXISTS "${OMSLEDGER_EVENT_BUS_SOURCE_DIR}/CMakeLists.txt")
    message(
      FATAL_ERROR
      "event_bus not found at ${OMSLEDGER_EVENT_BUS_SOURCE_DIR}; "
      "set OMSLEDGER_EVENT_BUS_SOURCE_DIR to its source directory"
    )
  endif()
  add_subdirectory(
    "${OMSLEDGER_EVENT_BUS_SOURCE_DIR}"
    "${CMAKE_BINARY_DIR}/_deps/event_bus"
    EXCLUDE_FROM_ALL
  )
endif()

if(NOT EXISTS
   "${OMSLEDGER_MATCHCORE_SOURCE_DIR}/include/matchcore/engine/egress_router.h")
  message(
    FATAL_ERROR
    "MatchCore headers not found at ${OMSLEDGER_MATCHCORE_SOURCE_DIR}; "
    "set OMSLEDGER_MATCHCORE_SOURCE_DIR to its source directory"
  )
endif()

if(NOT EXISTS
   "${OMSLEDGER_RISKGATE_SOURCE_DIR}/include/riskgate/account/account_context.h")
  message(
    FATAL_ERROR
    "RiskGate headers not found at ${OMSLEDGER_RISKGATE_SOURCE_DIR}; "
    "set OMSLEDGER_RISKGATE_SOURCE_DIR to its source directory"
  )
endif()

option(OMSLEDGER_ENABLE_ASAN "Enable AddressSanitizer" OFF)
option(OMSLEDGER_ENABLE_TSAN "Enable ThreadSanitizer" OFF)
option(
  OMSLEDGER_ENABLE_FULL_CLUSTER_TEST
  "Enable real RaftPD/RaftKV settlement integration tests"
  ON
)
option(
  OMSLEDGER_BUILD_BENCHMARKS
  "Build OmsLedger performance benchmarks"
  OFF
)

if(OMSLEDGER_ENABLE_ASAN AND OMSLEDGER_ENABLE_TSAN)
  message(
    FATAL_ERROR
    "OMSLEDGER_ENABLE_ASAN and OMSLEDGER_ENABLE_TSAN are mutually exclusive"
  )
endif()

add_library(omsledger_build_options INTERFACE)

if(OMSLEDGER_ENABLE_ASAN OR OMSLEDGER_ENABLE_TSAN)
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    message(FATAL_ERROR "omsledger sanitizers require GCC or Clang")
  endif()

  if(OMSLEDGER_ENABLE_ASAN)
    set(omsledger_sanitizer_flags -fsanitize=address)
  else()
    set(omsledger_sanitizer_flags -fsanitize=thread)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
       CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
      set(CMAKE_CROSSCOMPILING_EMULATOR setarch x86_64 -R)
    endif()
  endif()

  target_compile_options(
    omsledger_build_options
    INTERFACE
      ${omsledger_sanitizer_flags}
      -fno-omit-frame-pointer
  )
  target_link_options(
    omsledger_build_options
    INTERFACE
      ${omsledger_sanitizer_flags}
  )
  if(OMSLEDGER_ENABLE_TSAN)
    # 事件总线按设计使用显式 fence，GCC 需要关闭对应的 TSan 编译告警。
    target_compile_options(
      omsledger_build_options
      INTERFACE
        -Wno-tsan
    )
  endif()
endif()

set(
  OMSLEDGER_RAFTPROXY_SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../../raft_storage/RaftProxy"
  CACHE PATH
  "RaftProxy source directory"
)

if(NOT TARGET raftproxy_txn)
  if(NOT EXISTS "${OMSLEDGER_RAFTPROXY_SOURCE_DIR}/CMakeLists.txt")
    message(
      FATAL_ERROR
      "RaftProxy not found at ${OMSLEDGER_RAFTPROXY_SOURCE_DIR}; "
      "set OMSLEDGER_RAFTPROXY_SOURCE_DIR to its source directory"
    )
  endif()

  set(
    ENABLE_ASAN
    "${OMSLEDGER_ENABLE_ASAN}"
    CACHE BOOL
    "RaftProxy AddressSanitizer option"
    FORCE
  )
  set(
    ENABLE_TSAN
    "${OMSLEDGER_ENABLE_TSAN}"
    CACHE BOOL
    "RaftProxy ThreadSanitizer option"
    FORCE
  )
  set(
    RAFTKV_SOURCE_DIR
    "${OMSLEDGER_RAFTPROXY_SOURCE_DIR}/../RaftKV"
    CACHE PATH
    "RaftKV source directory used by RaftProxy"
    FORCE
  )
  set(
    RAFTPD_SOURCE_DIR
    "${OMSLEDGER_RAFTPROXY_SOURCE_DIR}/../RaftPD"
    CACHE PATH
    "RaftPD source directory used by RaftProxy"
    FORCE
  )
  set(
    RAFTPROXY_ENABLE_FULL_CLUSTER_TEST
    OFF
    CACHE BOOL
    "Build RaftProxy full-cluster integration tests"
  )

  add_subdirectory(
    "${OMSLEDGER_RAFTPROXY_SOURCE_DIR}"
    "${CMAKE_BINARY_DIR}/_deps/raftproxy"
    EXCLUDE_FROM_ALL
  )
endif()

set(
  OMSLEDGER_RAFTPD_SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../../raft_storage/RaftPD"
  CACHE PATH
  "RaftPD source directory"
)
set(
  OMSLEDGER_RAFTKV_SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../../raft_storage/RaftKV"
  CACHE PATH
  "RaftKV source directory"
)

if(TARGET raftpd_metadata)
  set(OMSLEDGER_RAFTPD_METADATA_TARGET raftpd_metadata)
else()
  if(NOT EXISTS "${OMSLEDGER_RAFTPD_SOURCE_DIR}/CMakeLists.txt")
    message(
      FATAL_ERROR
      "RaftPD not found at ${OMSLEDGER_RAFTPD_SOURCE_DIR}; "
      "set OMSLEDGER_RAFTPD_SOURCE_DIR to its source directory"
    )
  endif()
  if(NOT EXISTS "${OMSLEDGER_RAFTKV_SOURCE_DIR}/CMakeLists.txt")
    message(
      FATAL_ERROR
      "RaftKV not found at ${OMSLEDGER_RAFTKV_SOURCE_DIR}; "
      "set OMSLEDGER_RAFTKV_SOURCE_DIR to its source directory"
    )
  endif()

  include(ExternalProject)
  set(
    OMSLEDGER_RAFTPD_BUILD_DIR
    "${CMAKE_BINARY_DIR}/_deps/omsledger_raftpd"
  )
  set(
    OMSLEDGER_RAFTPD_METADATA_LIBRARY
    "${OMSLEDGER_RAFTPD_BUILD_DIR}/libraftpd_metadata.a"
  )
  set(
    OMSLEDGER_RAFTPD_CMAKE_ARGS
    "-DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
    "-DRAFTKV_SOURCE_DIR=${OMSLEDGER_RAFTKV_SOURCE_DIR}"
    "-DENABLE_ASAN=${OMSLEDGER_ENABLE_ASAN}"
    "-DENABLE_TSAN=${OMSLEDGER_ENABLE_TSAN}"
    "-DVCPKG_MANIFEST_INSTALL=OFF"
  )
  if(CMAKE_TOOLCHAIN_FILE)
    list(APPEND OMSLEDGER_RAFTPD_CMAKE_ARGS
      "-DCMAKE_TOOLCHAIN_FILE=${CMAKE_TOOLCHAIN_FILE}"
    )
  endif()
  if(VCPKG_INSTALLED_DIR)
    list(APPEND OMSLEDGER_RAFTPD_CMAKE_ARGS
      "-DVCPKG_INSTALLED_DIR=${VCPKG_INSTALLED_DIR}"
    )
  endif()

  ExternalProject_Add(
    omsledger_raftpd_external
    SOURCE_DIR "${OMSLEDGER_RAFTPD_SOURCE_DIR}"
    BINARY_DIR "${OMSLEDGER_RAFTPD_BUILD_DIR}"
    CMAKE_ARGS ${OMSLEDGER_RAFTPD_CMAKE_ARGS}
    BUILD_COMMAND
      "${CMAKE_COMMAND}" --build <BINARY_DIR>
      --config <CONFIG> --target raftpd_metadata
    BUILD_BYPRODUCTS "${OMSLEDGER_RAFTPD_METADATA_LIBRARY}"
    INSTALL_COMMAND ""
    UPDATE_COMMAND ""
    EXCLUDE_FROM_ALL
  )

  add_library(omsledger_raftpd_metadata STATIC IMPORTED GLOBAL)
  set_target_properties(
    omsledger_raftpd_metadata
    PROPERTIES
      IMPORTED_LOCATION "${OMSLEDGER_RAFTPD_METADATA_LIBRARY}"
  )
  target_include_directories(
    omsledger_raftpd_metadata
    INTERFACE
      "${OMSLEDGER_RAFTPD_SOURCE_DIR}/include"
      "${OMSLEDGER_RAFTKV_SOURCE_DIR}/include"
  )
  add_dependencies(
    omsledger_raftpd_metadata
    omsledger_raftpd_external
  )
  set(OMSLEDGER_RAFTPD_METADATA_TARGET omsledger_raftpd_metadata)
endif()

add_library(
  omsledger
  STATIC
    src/clearing/eod_reconciler.cc
    src/clearing/ledger_records.cc
    src/clearing/raftproxy_transaction_factory.cc
    src/clearing/settlement_engine.cc
    src/clearing/state_exporter.cc
    src/coro/order_pipeline.cc
    src/coro/report_dispatcher.cc
    src/coro/risk_awaiter.cc
    src/integration/matchcore_event_adapter.cc
    src/state/state_machine.cc
    src/state/idempotency.cc
    src/storage/async_persistence_worker.cc
    src/storage/ledger_working_order_store.cc
)
add_library(omsledger::omsledger ALIAS omsledger)
set_source_files_properties(
  src/clearing/eod_reconciler.cc
  PROPERTIES COMPILE_OPTIONS "-Wno-missing-field-initializers"
)

target_compile_features(omsledger PUBLIC cxx_std_20)
target_include_directories(
  omsledger
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
    $<BUILD_INTERFACE:${OMSLEDGER_MATCHCORE_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${OMSLEDGER_RISKGATE_SOURCE_DIR}/include>
)
target_link_libraries(
  omsledger
  PUBLIC
    trading_common::trading_common
    event_bus::event_bus
    raftproxy_txn
    ${OMSLEDGER_RAFTPD_METADATA_TARGET}
    omsledger_build_options
)
target_compile_options(
  omsledger
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

include(CTest)
if(BUILD_TESTING)
  find_package(GTest CONFIG REQUIRED)
  add_subdirectory(tests)
endif()

if(OMSLEDGER_BUILD_BENCHMARKS)
  add_executable(
    risk_awaiter_bench
    tests/bench/risk_awaiter_bench.cc
  )
  target_link_libraries(
    risk_awaiter_bench
    PRIVATE
      omsledger::omsledger
  )
  target_compile_options(
    risk_awaiter_bench
    PRIVATE
      -Wall
      -Wextra
      -Wpedantic
      -Werror
  )

  add_executable(
    report_dispatcher_bench
    tests/bench/report_dispatcher_bench.cc
  )
  target_link_libraries(
    report_dispatcher_bench
    PRIVATE
      omsledger::omsledger
  )
  target_compile_options(
    report_dispatcher_bench
    PRIVATE
      -Wall
      -Wextra
      -Wpedantic
      -Werror
  )
endif()
