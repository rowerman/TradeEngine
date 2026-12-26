include(GoogleTest)

function(add_backtest_test target source)
  add_executable(${target} ${source})
  target_compile_features(${target} PRIVATE cxx_std_20)
  target_link_libraries(
    ${target}
    PRIVATE
      backtest::engine
      GTest::gtest_main
  )
  target_compile_options(
    ${target}
    PRIVATE
      -Wall
      -Wextra
      -Wpedantic
      -Werror
  )
  gtest_discover_tests(${target})
endfunction()

add_backtest_test(backtest_smoke_test smoke_test.cc)
add_backtest_test(backtest_event_queue_test event_queue_test.cc)
add_backtest_test(backtest_data_feed_test data_feed_test.cc)
target_include_directories(
  backtest_event_queue_test
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../src"
)
add_backtest_test(backtest_multi_symbol_merger_test multi_symbol_merger_test.cc)
add_backtest_test(backtest_latency_model_test latency_model_test.cc)
add_backtest_test(backtest_fee_and_constraint_test fee_and_constraint_test.cc)
target_include_directories(
  backtest_latency_model_test
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../src"
)
find_package(Threads REQUIRED)
target_link_libraries(backtest_multi_symbol_merger_test PRIVATE Threads::Threads)

add_backtest_test(backtest_matcher_test matcher_test.cc)
target_include_directories(
  backtest_matcher_test
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../src"
)
add_backtest_test(backtest_slippage_model_test slippage_model_test.cc)
add_backtest_test(backtest_portfolio_test portfolio_test.cc)
add_backtest_test(backtest_parameter_sweep_test parameter_sweep_test.cc)
add_backtest_test(backtest_performance_analyzer_test performance_analyzer_test.cc)
add_backtest_test(backtest_report_exporter_test report_exporter_test.cc)
add_backtest_test(backtest_walk_forward_test walk_forward_test.cc)
add_backtest_test(
  backtest_example_strategies_test
  example_strategies_test.cc
)
target_include_directories(
  backtest_example_strategies_test
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../src"
)

add_executable(backtest_bench bench/backtest_bench.cc)
target_compile_features(backtest_bench PRIVATE cxx_std_20)
target_include_directories(
  backtest_bench
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../src"
)
target_link_libraries(
  backtest_bench
  PRIVATE
    backtest::engine
    Threads::Threads
)
target_compile_options(
  backtest_bench
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

option(
  BACKTEST_ENABLE_MATCHCORE_CROSS_CHECK
  "Build optional matchcore cross-check test"
  OFF
)
if(BACKTEST_ENABLE_MATCHCORE_CROSS_CHECK)
  if(NOT EXISTS
     "${CMAKE_CURRENT_SOURCE_DIR}/../../MatchEngine/CMakeLists.txt")
    message(
      FATAL_ERROR
        "BACKTEST_ENABLE_MATCHCORE_CROSS_CHECK=ON but MatchEngine/CMakeLists.txt was not found: ${CMAKE_CURRENT_SOURCE_DIR}/../../MatchEngine/CMakeLists.txt"
    )
  endif()
  if(NOT TARGET matchcore::matchcore)
    set(_backtest_saved_build_testing "${BUILD_TESTING}")
    set(BUILD_TESTING OFF)
    add_subdirectory(
      "${CMAKE_CURRENT_SOURCE_DIR}/../../MatchEngine"
      "${CMAKE_BINARY_DIR}/_deps/MatchEngine"
      EXCLUDE_FROM_ALL
    )
    set(BUILD_TESTING "${_backtest_saved_build_testing}")
  endif()
  add_executable(backtest_cross_check_test cross_check_test.cc)
  target_compile_features(backtest_cross_check_test PRIVATE cxx_std_20)
  target_include_directories(
    backtest_cross_check_test
    PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/../src"
  )
  target_link_libraries(
    backtest_cross_check_test
    PRIVATE
      backtest::engine
      matchcore::matchcore
      GTest::gtest_main
  )
  target_compile_options(
    backtest_cross_check_test
    PRIVATE
      -Wall
      -Wextra
      -Wpedantic
      -Werror
  )
  gtest_discover_tests(backtest_cross_check_test)
endif()
