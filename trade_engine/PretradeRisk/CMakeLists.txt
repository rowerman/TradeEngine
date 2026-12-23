cmake_minimum_required(VERSION 3.20)

project(
  riskgate
  VERSION 0.1.0
  DESCRIPTION "In-memory pre-trade risk gateway"
  LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(Threads REQUIRED)

set(
  TRADING_COMMON_SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../trading_common"
  CACHE PATH
  "trading_common source directory"
)

set(
  MATCHCORE_SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}/../MatchEngine"
  CACHE PATH
  "MatchCore source directory"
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

if(NOT EXISTS "${MATCHCORE_SOURCE_DIR}/include/matchcore/common/mpsc_queue.h")
  message(
    FATAL_ERROR
    "MatchCore headers not found at ${MATCHCORE_SOURCE_DIR}; "
    "set MATCHCORE_SOURCE_DIR to its source directory"
  )
endif()

option(RISKGATE_ENABLE_ASAN "Enable AddressSanitizer" OFF)
option(RISKGATE_ENABLE_TSAN "Enable ThreadSanitizer" OFF)

if(RISKGATE_ENABLE_ASAN AND RISKGATE_ENABLE_TSAN)
  message(FATAL_ERROR "RISKGATE_ENABLE_ASAN and RISKGATE_ENABLE_TSAN are mutually exclusive")
endif()

add_library(riskgate_build_options INTERFACE)

if(RISKGATE_ENABLE_ASAN OR RISKGATE_ENABLE_TSAN)
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    message(FATAL_ERROR "riskgate sanitizers require GCC or Clang")
  endif()

  if(RISKGATE_ENABLE_ASAN)
    set(riskgate_sanitizer_flags -fsanitize=address)
  else()
    set(riskgate_sanitizer_flags -fsanitize=thread)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
       CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
      # 新内核高熵 ASLR 会与 TSan 影子内存映射冲突。
      set(CMAKE_CROSSCOMPILING_EMULATOR setarch x86_64 -R)
    endif()
  endif()

  target_compile_options(
    riskgate_build_options
    INTERFACE
      ${riskgate_sanitizer_flags}
      -fno-omit-frame-pointer
  )
  target_link_options(
    riskgate_build_options
    INTERFACE
      ${riskgate_sanitizer_flags}
  )
endif()

add_library(
  riskgate
  STATIC
    src/account/account_context.cc
    src/gateway/matchcore_event_adapter.cc
)
add_library(riskgate::riskgate ALIAS riskgate)

target_compile_features(riskgate PUBLIC cxx_std_20)
target_include_directories(
  riskgate
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
    $<BUILD_INTERFACE:${MATCHCORE_SOURCE_DIR}/include>
)
target_link_libraries(
  riskgate
  PUBLIC
    trading_common::trading_common
    Threads::Threads
    riskgate_build_options
)

target_compile_options(
  riskgate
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
