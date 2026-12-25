cmake_minimum_required(VERSION 3.20)

project(
  te_tracing
  VERSION 0.1.0
  DESCRIPTION "Low-overhead Flight Recorder and distributed tracing"
  LANGUAGES CXX
)

if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
  include(CTest)
endif()

option(TE_TRACING_ENABLED "Enable tracing at compile time" ON)
option(TE_TRACING_ENABLE_ASAN "Enable AddressSanitizer" OFF)
option(TE_TRACING_ENABLE_UBSAN "Enable UndefinedBehaviorSanitizer" OFF)
option(TE_TRACING_ENABLE_TSAN "Enable ThreadSanitizer" OFF)

option(
  TE_TRACING_BUILD_TESTS
  "Build tracing tests when embedded in another project"
  OFF
)

if(TE_TRACING_ENABLE_ASAN AND TE_TRACING_ENABLE_TSAN)
  message(
    FATAL_ERROR
    "TE_TRACING_ENABLE_ASAN and TE_TRACING_ENABLE_TSAN cannot be enabled together"
  )
endif()

set(_te_tracing_sanitizer_compile_options)
set(_te_tracing_sanitizer_link_options)
if(TE_TRACING_ENABLE_ASAN)
  list(
    APPEND
    _te_tracing_sanitizer_compile_options
    -fsanitize=address
    -fno-omit-frame-pointer
  )
  list(APPEND _te_tracing_sanitizer_link_options -fsanitize=address)
endif()
if(TE_TRACING_ENABLE_UBSAN)
  list(
    APPEND
    _te_tracing_sanitizer_compile_options
    -fsanitize=undefined
    -fno-omit-frame-pointer
  )
  list(APPEND _te_tracing_sanitizer_link_options -fsanitize=undefined)
endif()
if(TE_TRACING_ENABLE_TSAN)
  list(
    APPEND
    _te_tracing_sanitizer_compile_options
    -fsanitize=thread
    -fno-omit-frame-pointer
  )
  list(APPEND _te_tracing_sanitizer_link_options -fsanitize=thread)
endif()

if(_te_tracing_sanitizer_compile_options
   AND NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  message(
    WARNING
    "TE_TRACING_ENABLE_{ASAN,UBSAN,TSAN} requires GNU or Clang; sanitizer options were not applied"
  )
endif()

if(NOT TARGET common_ds::common_ds)
  add_subdirectory(
    "${CMAKE_CURRENT_SOURCE_DIR}/../common_ds"
    "${CMAKE_CURRENT_BINARY_DIR}/common_ds_build"
  )
endif()

if(_te_tracing_sanitizer_compile_options
   AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  add_library(te_tracing_sanitizers INTERFACE)
  target_compile_options(
    te_tracing_sanitizers
    INTERFACE ${_te_tracing_sanitizer_compile_options}
  )
  target_link_options(
    te_tracing_sanitizers
    INTERFACE ${_te_tracing_sanitizer_link_options}
  )
endif()

add_library(
  te_tracing_core
  STATIC
    src/aggregator.cc
    src/attribution.cc
    src/clock.cc
    src/decoder.cc
    src/flight_recorder.cc
    src/mmap_ring_file.cc
    src/rolling_file_sink.cc
    src/thread_buffer.cc
    src/tracing_core.cc
)
add_library(te::tracing_core ALIAS te_tracing_core)

set_target_properties(
  te_tracing_core
  PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_compile_features(te_tracing_core PUBLIC cxx_std_17)
target_include_directories(
  te_tracing_core
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(te_tracing_core PUBLIC common_ds::common_ds)
if(TARGET te_tracing_sanitizers)
  target_link_libraries(
    te_tracing_core
    PUBLIC $<BUILD_INTERFACE:te_tracing_sanitizers>
  )
endif()

if(TE_TRACING_ENABLED)
  target_compile_definitions(te_tracing_core PUBLIC TE_TRACING_ENABLED=1)
else()
  target_compile_definitions(te_tracing_core PUBLIC TE_TRACING_ENABLED=0)
endif()

add_executable(te_trace_dump tools/trace_dump_main.cc)
set_target_properties(
  te_trace_dump
  PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_compile_features(te_trace_dump PRIVATE cxx_std_17)
target_link_libraries(te_trace_dump PRIVATE te::tracing_core)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(
    te_tracing_core
    PRIVATE
      -Wall
      -Wextra
      -Wpedantic
      -Werror
  )
  target_compile_options(
    te_trace_dump
    PRIVATE
      -Wall
      -Wextra
      -Wpedantic
      -Werror
  )
  if(TE_TRACING_ENABLE_TSAN
     AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU"
     AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 13)
    target_compile_options(te_tracing_core PRIVATE -Wno-tsan)
    target_compile_options(te_trace_dump PRIVATE -Wno-tsan)
  endif()
endif()

add_library(te_tracing INTERFACE)
add_library(te::tracing ALIAS te_tracing)
target_compile_features(te_tracing INTERFACE cxx_std_20)
target_link_libraries(te_tracing INTERFACE te::tracing_core)

if(TE_TRACING_BUILD_TESTS OR
   (CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR AND BUILD_TESTING))
  enable_testing()
  add_subdirectory(tests)
endif()
