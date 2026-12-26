set(_te_tracing_test_compile_options)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  list(APPEND _te_tracing_test_compile_options -Wall -Wextra -Wpedantic -Werror)
  if(TE_TRACING_ENABLE_TSAN
     AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU"
     AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 13)
    list(APPEND _te_tracing_test_compile_options -Wno-tsan)
  endif()
endif()

find_package(Threads REQUIRED)

add_executable(te_tracing_cpp17_smoke_test smoke_cpp17_test.cc)
set_target_properties(
  te_tracing_cpp17_smoke_test
  PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_compile_features(te_tracing_cpp17_smoke_test PRIVATE cxx_std_17)
target_link_libraries(te_tracing_cpp17_smoke_test PRIVATE te::tracing_core)
if(_te_tracing_test_compile_options)
  target_compile_options(
    te_tracing_cpp17_smoke_test
    PRIVATE ${_te_tracing_test_compile_options}
  )
endif()

add_executable(te_tracing_cpp20_smoke_test smoke_cpp20_test.cc)
set_target_properties(
  te_tracing_cpp20_smoke_test
  PROPERTIES
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_link_libraries(te_tracing_cpp20_smoke_test PRIVATE te::tracing)
if(_te_tracing_test_compile_options)
  target_compile_options(
    te_tracing_cpp20_smoke_test
    PRIVATE ${_te_tracing_test_compile_options}
  )
endif()

add_executable(
  te_tracing_id_and_types_test
  id_and_types_test.cc
  id_generator_tu_helper.cc
)
set_target_properties(
  te_tracing_id_and_types_test
  PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_compile_features(te_tracing_id_and_types_test PRIVATE cxx_std_17)
target_link_libraries(
  te_tracing_id_and_types_test
  PRIVATE te::tracing_core Threads::Threads
)
if(_te_tracing_test_compile_options)
  target_compile_options(
    te_tracing_id_and_types_test
    PRIVATE ${_te_tracing_test_compile_options}
  )
endif()

add_executable(te_tracing_context_test context_test.cc)
set_target_properties(
  te_tracing_context_test
  PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_compile_features(te_tracing_context_test PRIVATE cxx_std_17)
target_link_libraries(
  te_tracing_context_test
  PRIVATE te::tracing_core Threads::Threads
)
if(_te_tracing_test_compile_options)
  target_compile_options(
    te_tracing_context_test
    PRIVATE ${_te_tracing_test_compile_options}
  )
endif()

add_executable(te_tracing_clock_test clock_test.cc)
set_target_properties(
  te_tracing_clock_test
  PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_compile_features(te_tracing_clock_test PRIVATE cxx_std_17)
target_link_libraries(
  te_tracing_clock_test
  PRIVATE te::tracing_core Threads::Threads
)
if(_te_tracing_test_compile_options)
  target_compile_options(
    te_tracing_clock_test
    PRIVATE ${_te_tracing_test_compile_options}
  )
endif()

add_executable(te_tracing_thread_buffer_test thread_buffer_test.cc)
set_target_properties(
  te_tracing_thread_buffer_test
  PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_compile_features(te_tracing_thread_buffer_test PRIVATE cxx_std_17)
target_link_libraries(
  te_tracing_thread_buffer_test
  PRIVATE te::tracing_core Threads::Threads
)
if(_te_tracing_test_compile_options)
  target_compile_options(
    te_tracing_thread_buffer_test
    PRIVATE ${_te_tracing_test_compile_options}
  )
endif()

add_executable(te_tracing_aggregator_test aggregator_test.cc)
set_target_properties(
  te_tracing_aggregator_test
  PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_compile_features(te_tracing_aggregator_test PRIVATE cxx_std_17)
target_link_libraries(
  te_tracing_aggregator_test
  PRIVATE te::tracing_core Threads::Threads
)
if(_te_tracing_test_compile_options)
  target_compile_options(
    te_tracing_aggregator_test
    PRIVATE ${_te_tracing_test_compile_options}
  )
endif()

add_executable(te_tracing_flight_recorder_test flight_recorder_test.cc)
set_target_properties(
  te_tracing_flight_recorder_test
  PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_compile_features(te_tracing_flight_recorder_test PRIVATE cxx_std_17)
target_link_libraries(
  te_tracing_flight_recorder_test
  PRIVATE te::tracing_core Threads::Threads
)
if(_te_tracing_test_compile_options)
  target_compile_options(
    te_tracing_flight_recorder_test
    PRIVATE ${_te_tracing_test_compile_options}
  )
endif()

add_executable(
  te_tracing_flight_recorder_unjoined_exit_test
  flight_recorder_unjoined_exit_test.cc
)
set_target_properties(
  te_tracing_flight_recorder_unjoined_exit_test
  PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_compile_features(
  te_tracing_flight_recorder_unjoined_exit_test
  PRIVATE cxx_std_17
)
target_link_libraries(
  te_tracing_flight_recorder_unjoined_exit_test
  PRIVATE te::tracing_core Threads::Threads
)
if(_te_tracing_test_compile_options)
  target_compile_options(
    te_tracing_flight_recorder_unjoined_exit_test
    PRIVATE ${_te_tracing_test_compile_options}
  )
endif()

add_executable(
  te_tracing_mmap_ring_file_test
  mmap_ring_file_test.cc
)
set_target_properties(
  te_tracing_mmap_ring_file_test
  PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_compile_features(te_tracing_mmap_ring_file_test PRIVATE cxx_std_17)
target_include_directories(
  te_tracing_mmap_ring_file_test
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src
)
target_link_libraries(
  te_tracing_mmap_ring_file_test
  PRIVATE te::tracing_core Threads::Threads
)
if(_te_tracing_test_compile_options)
  target_compile_options(
    te_tracing_mmap_ring_file_test
    PRIVATE ${_te_tracing_test_compile_options}
  )
endif()

add_executable(
  te_tracing_mmap_crash_recovery_test
  mmap_crash_recovery_test.cc
)
set_target_properties(
  te_tracing_mmap_crash_recovery_test
  PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_compile_features(
  te_tracing_mmap_crash_recovery_test
  PRIVATE cxx_std_17
)
target_include_directories(
  te_tracing_mmap_crash_recovery_test
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src
)
target_link_libraries(
  te_tracing_mmap_crash_recovery_test
  PRIVATE te::tracing_core Threads::Threads
)
if(_te_tracing_test_compile_options)
  target_compile_options(
    te_tracing_mmap_crash_recovery_test
    PRIVATE ${_te_tracing_test_compile_options}
  )
endif()

add_executable(
  te_tracing_rolling_file_sink_test
  rolling_file_sink_test.cc
)
set_target_properties(
  te_tracing_rolling_file_sink_test
  PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_compile_features(
  te_tracing_rolling_file_sink_test
  PRIVATE cxx_std_17
)
target_include_directories(
  te_tracing_rolling_file_sink_test
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src
)
target_link_libraries(
  te_tracing_rolling_file_sink_test
  PRIVATE te::tracing_core Threads::Threads
)
if(_te_tracing_test_compile_options)
  target_compile_options(
    te_tracing_rolling_file_sink_test
    PRIVATE ${_te_tracing_test_compile_options}
  )
endif()

add_executable(te_tracing_decoder_test decoder_test.cc)
set_target_properties(
  te_tracing_decoder_test
  PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_compile_features(te_tracing_decoder_test PRIVATE cxx_std_17)
target_include_directories(
  te_tracing_decoder_test
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src
)
target_link_libraries(
  te_tracing_decoder_test
  PRIVATE te::tracing_core Threads::Threads
)
if(_te_tracing_test_compile_options)
  target_compile_options(
    te_tracing_decoder_test
    PRIVATE ${_te_tracing_test_compile_options}
  )
endif()

add_executable(te_tracing_attribution_test attribution_test.cc)
set_target_properties(
  te_tracing_attribution_test
  PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_compile_features(te_tracing_attribution_test PRIVATE cxx_std_17)
target_link_libraries(
  te_tracing_attribution_test
  PRIVATE te::tracing_core Threads::Threads
)
if(_te_tracing_test_compile_options)
  target_compile_options(
    te_tracing_attribution_test
    PRIVATE ${_te_tracing_test_compile_options}
  )
endif()

add_executable(
  te_tracing_trading_pipeline_trace_test
  integration/trading_pipeline_trace_test.cc
)
set_target_properties(
  te_tracing_trading_pipeline_trace_test
  PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_compile_features(
  te_tracing_trading_pipeline_trace_test
  PRIVATE cxx_std_17
)
target_include_directories(
  te_tracing_trading_pipeline_trace_test
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src
)
target_link_libraries(
  te_tracing_trading_pipeline_trace_test
  PRIVATE te::tracing_core Threads::Threads
)
if(_te_tracing_test_compile_options)
  target_compile_options(
    te_tracing_trading_pipeline_trace_test
    PRIVATE ${_te_tracing_test_compile_options}
  )
endif()

add_executable(
  te_tracing_rpc_trace_test
  integration/rpc_trace_test.cc
)
set_target_properties(
  te_tracing_rpc_trace_test
  PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_compile_features(
  te_tracing_rpc_trace_test
  PRIVATE cxx_std_17
)
target_link_libraries(
  te_tracing_rpc_trace_test
  PRIVATE te::tracing_core Threads::Threads
)
if(_te_tracing_test_compile_options)
  target_compile_options(
    te_tracing_rpc_trace_test
    PRIVATE ${_te_tracing_test_compile_options}
  )
endif()

if(TE_TRACING_ENABLED)
  set(_te_tracing_expected_enabled 1)
else()
  set(_te_tracing_expected_enabled 0)
endif()

set(_te_tracing_test_wrapper)
if(TE_TRACING_ENABLE_TSAN
   AND CMAKE_SYSTEM_NAME STREQUAL "Linux"
   AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
  find_program(_te_tracing_setarch setarch)
  if(NOT _te_tracing_setarch)
    message(FATAL_ERROR "TSan tests on Linux x86_64 require setarch")
  endif()
  list(APPEND _te_tracing_test_wrapper ${_te_tracing_setarch} x86_64 -R)
endif()

if(TE_TRACING_ENABLED)
  add_library(
    te_tracing_bench_enabled_object
    OBJECT bench/tracing_bench.cc
  )
  set_target_properties(
    te_tracing_bench_enabled_object
    PROPERTIES
      CXX_STANDARD 17
      CXX_STANDARD_REQUIRED ON
      CXX_EXTENSIONS OFF
  )
  target_include_directories(
    te_tracing_bench_enabled_object
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../include
  )
  target_compile_definitions(
    te_tracing_bench_enabled_object
    PRIVATE TE_TRACING_ENABLED=1
  )
  if(TARGET te_tracing_sanitizers)
    target_link_libraries(
      te_tracing_bench_enabled_object
      PRIVATE $<BUILD_INTERFACE:te_tracing_sanitizers>
    )
  endif()
  if(_te_tracing_test_compile_options)
    target_compile_options(
      te_tracing_bench_enabled_object
      PRIVATE ${_te_tracing_test_compile_options}
    )
  endif()

  add_executable(
    te_tracing_bench_enabled
    $<TARGET_OBJECTS:te_tracing_bench_enabled_object>
  )
  set_target_properties(
    te_tracing_bench_enabled
    PROPERTIES
      CXX_STANDARD 17
      CXX_STANDARD_REQUIRED ON
      CXX_EXTENSIONS OFF
  )
  target_link_libraries(
    te_tracing_bench_enabled
    PRIVATE te::tracing_core Threads::Threads
  )
  if(TARGET te_tracing_sanitizers)
    target_link_libraries(
      te_tracing_bench_enabled
      PRIVATE $<BUILD_INTERFACE:te_tracing_sanitizers>
    )
  endif()
endif()

add_library(
  te_tracing_bench_disabled_object
  OBJECT bench/tracing_bench.cc
)
set_target_properties(
  te_tracing_bench_disabled_object
  PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_include_directories(
  te_tracing_bench_disabled_object
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../include
)
target_compile_definitions(
  te_tracing_bench_disabled_object
  PRIVATE TE_TRACING_ENABLED=0
)
if(TARGET te_tracing_sanitizers)
  target_link_libraries(
    te_tracing_bench_disabled_object
    PRIVATE $<BUILD_INTERFACE:te_tracing_sanitizers>
  )
endif()
if(_te_tracing_test_compile_options)
  target_compile_options(
    te_tracing_bench_disabled_object
    PRIVATE ${_te_tracing_test_compile_options}
  )
endif()

add_executable(
  te_tracing_bench_disabled
  $<TARGET_OBJECTS:te_tracing_bench_disabled_object>
)
set_target_properties(
  te_tracing_bench_disabled
  PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_link_libraries(
  te_tracing_bench_disabled
  PRIVATE Threads::Threads
)
if(TARGET te_tracing_sanitizers)
  target_link_libraries(
    te_tracing_bench_disabled
    PRIVATE $<BUILD_INTERFACE:te_tracing_sanitizers>
  )
endif()

add_executable(
  te_tracing_span_and_macros_disabled_test
  span_and_macros_disabled_test.cc
)
set_target_properties(
  te_tracing_span_and_macros_disabled_test
  PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_compile_features(
  te_tracing_span_and_macros_disabled_test
  PRIVATE cxx_std_17
)
target_include_directories(
  te_tracing_span_and_macros_disabled_test
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../include
)
target_compile_definitions(
  te_tracing_span_and_macros_disabled_test
  PRIVATE TE_TRACING_ENABLED=0
)
if(TARGET te_tracing_sanitizers)
  target_link_libraries(
    te_tracing_span_and_macros_disabled_test
    PRIVATE $<BUILD_INTERFACE:te_tracing_sanitizers>
  )
endif()
if(_te_tracing_test_compile_options)
  target_compile_options(
    te_tracing_span_and_macros_disabled_test
    PRIVATE ${_te_tracing_test_compile_options}
  )
endif()

if(TE_TRACING_ENABLED)
  add_executable(
    te_tracing_span_and_macros_enabled_test
    span_and_macros_enabled_test.cc
  )
  set_target_properties(
    te_tracing_span_and_macros_enabled_test
    PROPERTIES
      CXX_STANDARD 17
      CXX_STANDARD_REQUIRED ON
      CXX_EXTENSIONS OFF
  )
  target_compile_features(
    te_tracing_span_and_macros_enabled_test
    PRIVATE cxx_std_17
  )
  target_link_libraries(
    te_tracing_span_and_macros_enabled_test
    PRIVATE te::tracing_core Threads::Threads
  )
  if(_te_tracing_test_compile_options)
    target_compile_options(
      te_tracing_span_and_macros_enabled_test
      PRIVATE ${_te_tracing_test_compile_options}
    )
  endif()
endif()

add_test(
  NAME te_tracing_cpp17_smoke_test
  COMMAND
    ${_te_tracing_test_wrapper}
    $<TARGET_FILE:te_tracing_cpp17_smoke_test>
    ${_te_tracing_expected_enabled}
)
add_test(
  NAME te_tracing_id_and_types_test
  COMMAND
    ${_te_tracing_test_wrapper}
    $<TARGET_FILE:te_tracing_id_and_types_test>
)
add_test(
  NAME te_tracing_context_test
  COMMAND
    ${_te_tracing_test_wrapper}
    $<TARGET_FILE:te_tracing_context_test>
)
add_test(
  NAME te_tracing_clock_test
  COMMAND
    ${_te_tracing_test_wrapper}
    $<TARGET_FILE:te_tracing_clock_test>
)
add_test(
  NAME te_tracing_thread_buffer_test
  COMMAND
    ${_te_tracing_test_wrapper}
    $<TARGET_FILE:te_tracing_thread_buffer_test>
)
add_test(
  NAME te_tracing_cpp20_smoke_test
  COMMAND
    ${_te_tracing_test_wrapper}
    $<TARGET_FILE:te_tracing_cpp20_smoke_test>
    ${_te_tracing_expected_enabled}
)
add_test(
  NAME te_tracing_aggregator_test
  COMMAND
    ${_te_tracing_test_wrapper}
    $<TARGET_FILE:te_tracing_aggregator_test>
)
add_test(
  NAME te_tracing_flight_recorder_test
  COMMAND
    ${_te_tracing_test_wrapper}
    $<TARGET_FILE:te_tracing_flight_recorder_test>
)
add_test(
  NAME te_tracing_flight_recorder_unjoined_exit_test
  COMMAND
    ${_te_tracing_test_wrapper}
    $<TARGET_FILE:te_tracing_flight_recorder_unjoined_exit_test>
)
add_test(
  NAME te_tracing_mmap_ring_file_test
  COMMAND
    ${_te_tracing_test_wrapper}
    $<TARGET_FILE:te_tracing_mmap_ring_file_test>
)
add_test(
  NAME te_tracing_mmap_crash_recovery_test
  COMMAND
    ${_te_tracing_test_wrapper}
    $<TARGET_FILE:te_tracing_mmap_crash_recovery_test>
)
add_test(
  NAME te_tracing_rolling_file_sink_test
  COMMAND
    ${_te_tracing_test_wrapper}
    $<TARGET_FILE:te_tracing_rolling_file_sink_test>
)
add_test(
  NAME te_tracing_decoder_test
  COMMAND
    ${_te_tracing_test_wrapper}
    $<TARGET_FILE:te_tracing_decoder_test>
    $<TARGET_FILE:te_trace_dump>
)
add_test(
  NAME te_tracing_attribution_test
  COMMAND
    ${_te_tracing_test_wrapper}
    $<TARGET_FILE:te_tracing_attribution_test>
)
add_test(
  NAME te_tracing_trading_pipeline_trace_test
  COMMAND
    ${_te_tracing_test_wrapper}
    $<TARGET_FILE:te_tracing_trading_pipeline_trace_test>
)
add_test(
  NAME te_tracing_rpc_trace_test
  COMMAND
    ${_te_tracing_test_wrapper}
    $<TARGET_FILE:te_tracing_rpc_trace_test>
)
add_test(
  NAME te_tracing_span_and_macros_disabled_test
  COMMAND
    ${_te_tracing_test_wrapper}
    $<TARGET_FILE:te_tracing_span_and_macros_disabled_test>
)
if(TE_TRACING_ENABLED)
  add_test(
    NAME te_tracing_span_and_macros_enabled_test
    COMMAND
      ${_te_tracing_test_wrapper}
      $<TARGET_FILE:te_tracing_span_and_macros_enabled_test>
  )
endif()
if(TE_TRACING_ENABLED)
  add_test(
    NAME te_tracing_bench_enabled_smoke
    COMMAND
      ${_te_tracing_test_wrapper}
      $<TARGET_FILE:te_tracing_bench_enabled>
      --smoke
  )
endif()
add_test(
  NAME te_tracing_bench_disabled_smoke
  COMMAND
    ${_te_tracing_test_wrapper}
    $<TARGET_FILE:te_tracing_bench_disabled>
    --smoke
)
