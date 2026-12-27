include(GoogleTest)

function(add_market_maker_test target source)
  add_executable(${target} ${source})
  target_compile_features(${target} PRIVATE cxx_std_20)
  target_link_libraries(
    ${target}
    PRIVATE
      mm::market_maker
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

add_market_maker_test(market_maker_smoke_test smoke_test.cc)
add_market_maker_test(market_maker_local_book_mirror_test local_book_mirror_test.cc)
add_market_maker_test(market_maker_quote_manager_test quote_manager_test.cc)
add_market_maker_test(market_maker_cancel_throttler_test cancel_throttler_test.cc)
add_market_maker_test(market_maker_strategy_client_test strategy_client_test.cc)
add_market_maker_test(market_maker_fair_value_test fair_value_test.cc)
add_market_maker_test(market_maker_as_pricer_test as_pricer_test.cc)
add_market_maker_test(market_maker_toxic_flow_detector_test toxic_flow_detector_test.cc)
add_market_maker_test(market_maker_kill_switch_test kill_switch_test.cc)
add_market_maker_test(market_maker_pnl_tracker_test pnl_tracker_test.cc)
add_market_maker_test(market_maker_multi_symbol_mm_test multi_symbol_mm_test.cc)
add_market_maker_test(market_maker_sim_mm_test sim_mm_test.cc)
add_market_maker_test(market_maker_gateway_mm_e2e_test integration/gateway_mm_e2e_test.cc)

add_executable(mm_param_bench bench/mm_param_bench.cc)
set_target_properties(mm_param_bench PROPERTIES CXX_EXTENSIONS OFF)
target_compile_features(mm_param_bench PRIVATE cxx_std_20)
target_link_libraries(mm_param_bench PRIVATE mm::market_maker)
target_compile_options(
  mm_param_bench
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)
