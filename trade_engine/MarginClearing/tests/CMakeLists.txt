include(GoogleTest)

function(add_margin_clearing_test target source)
  add_executable(${target} ${source})
  target_compile_features(${target} PRIVATE cxx_std_20)
  target_link_libraries(
    ${target}
    PRIVATE
      margin::clearing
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

add_margin_clearing_test(margin_clearing_smoke_test smoke_test.cc)
add_margin_clearing_test(margin_clearing_fixed_math_test fixed_math_test.cc)
add_margin_clearing_test(margin_clearing_cash_ledger_test cash_ledger_test.cc)
add_margin_clearing_test(margin_clearing_position_ledger_test position_ledger_test.cc)
add_margin_clearing_test(margin_clearing_mark_price_engine_test mark_price_engine_test.cc)
add_margin_clearing_test(margin_clearing_risk_tier_test risk_tier_test.cc)
add_margin_clearing_test(margin_clearing_margin_calculator_test margin_calculator_test.cc)
add_margin_clearing_test(margin_clearing_funding_settler_test funding_settler_test.cc)
add_margin_clearing_test(margin_clearing_liquidation_engine_test liquidation_engine_test.cc)
add_margin_clearing_test(margin_clearing_insurance_adl_test insurance_adl_test.cc)
add_margin_clearing_test(margin_clearing_clearing_auditor_test clearing_auditor_test.cc)
add_margin_clearing_test(margin_clearing_settlement_cycle_test settlement_cycle_test.cc)
add_margin_clearing_test(margin_clearing_snapshot_test snapshot_test.cc)
add_margin_clearing_test(margin_clearing_param_store_test param_store_test.cc)
add_margin_clearing_test(margin_clearing_gap_liquidation_chaos_test gap_liquidation_chaos_test.cc)

# Standalone throughput benchmark; intentionally not registered with CTest so
# sanitizer test suites remain fast.
add_executable(margin_clearing_mtm_bench bench/mtm_bench.cc)
set_target_properties(margin_clearing_mtm_bench PROPERTIES CXX_EXTENSIONS OFF)
target_compile_features(margin_clearing_mtm_bench PRIVATE cxx_std_20)
target_link_libraries(
  margin_clearing_mtm_bench
  PRIVATE
    margin::clearing
)
target_compile_options(
  margin_clearing_mtm_bench
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)
