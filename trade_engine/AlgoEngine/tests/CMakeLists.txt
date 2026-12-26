include(GoogleTest)

function(add_algo_test target source)
  add_executable(${target} ${source})
  target_compile_features(${target} PRIVATE cxx_std_20)
  target_link_libraries(
    ${target}
    PRIVATE
      algo::engine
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

add_algo_test(algo_smoke_test smoke_test.cc)
add_algo_test(algo_price_utils_test price_utils_test.cc)
add_algo_test(algo_contracts_test contracts_test.cc)
add_algo_test(algo_parent_order_manager_test parent_order_manager_test.cc)
add_algo_test(algo_child_order_tracker_test child_order_tracker_test.cc)
add_algo_test(algo_timer_wheel_test timer_wheel_test.cc)
add_algo_test(algo_engine_test algo_engine_test.cc)
add_algo_test(algo_twap_executor_test twap_executor_test.cc)
add_algo_test(algo_vwap_executor_test vwap_executor_test.cc)
add_algo_test(algo_pov_executor_test pov_executor_test.cc)
add_algo_test(algo_iceberg_executor_test iceberg_executor_test.cc)
add_algo_test(algo_sniper_executor_test sniper_executor_test.cc)
add_algo_test(algo_chase_policy_test chase_policy_test.cc)
add_algo_test(algo_risk_guard_test risk_guard_test.cc)
add_algo_test(algo_execution_metrics_test execution_metrics_test.cc)
add_algo_test(algo_invariant_fuzz_test invariant_fuzz_test.cc)
add_algo_test(algo_recovery_test recovery_test.cc)
add_algo_test(algo_quality_bench bench/algo_quality_bench.cc)

# The standalone AlgoEngine build does not include gateway targets, while a
# root build already defines gateway::protocol when gateway is enabled. Add the
# headers-only gateway project without its tests/other targets otherwise.
if(NOT TARGET gateway::protocol)
  set(_algo_saved_build_testing "${BUILD_TESTING}")
  set(BUILD_TESTING OFF)
  add_subdirectory(
    "${CMAKE_CURRENT_SOURCE_DIR}/../../gateway"
    "${CMAKE_BINARY_DIR}/_deps/gateway"
    EXCLUDE_FROM_ALL
  )
  set(BUILD_TESTING "${_algo_saved_build_testing}")
  unset(_algo_saved_build_testing)
endif()

if(TARGET gateway::protocol)
  add_executable(
    algo_gateway_adapter_test
    integration/gateway_adapter_test.cc
  )
  target_compile_features(algo_gateway_adapter_test PRIVATE cxx_std_20)
  target_link_libraries(
    algo_gateway_adapter_test
    PRIVATE
      algo::engine
      gateway::protocol
      GTest::gtest_main
  )
  target_compile_options(
    algo_gateway_adapter_test
    PRIVATE
      -Wall
      -Wextra
      -Wpedantic
      -Werror
  )
  gtest_discover_tests(algo_gateway_adapter_test)
endif()
