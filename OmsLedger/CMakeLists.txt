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

option(OMSLEDGER_ENABLE_ASAN "Enable AddressSanitizer" OFF)
option(OMSLEDGER_ENABLE_TSAN "Enable ThreadSanitizer" OFF)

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
endif()

set(
  OMSLEDGER_RAFTPROXY_SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../../Raft/RaftProxy"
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

add_library(
  omsledger
  STATIC
    src/state/state_machine.cc
)
add_library(omsledger::omsledger ALIAS omsledger)

target_compile_features(omsledger PUBLIC cxx_std_20)
target_include_directories(
  omsledger
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(
  omsledger
  PUBLIC
    trading_common::trading_common
    raftproxy_txn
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
