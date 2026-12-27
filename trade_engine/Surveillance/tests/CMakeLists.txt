include(GoogleTest)

function(add_surveillance_test target source)
  add_executable(${target} ${source})
  target_compile_features(${target} PRIVATE cxx_std_20)
  target_link_libraries(
    ${target}
    PRIVATE
      surveillance::engine
      Threads::Threads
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

add_surveillance_test(surveillance_smoke_test smoke_test.cc)
add_surveillance_test(surveillance_types_test types_test.cc)
add_surveillance_test(surveillance_config_test config_test.cc)
add_surveillance_test(surveillance_alert_dispatcher_test alert_dispatcher_test.cc)
add_surveillance_test(surveillance_event_feed_adapter_test event_feed_adapter_test.cc)
add_surveillance_test(surveillance_window_state_test window_state_test.cc)
add_surveillance_test(surveillance_spoofing_detector_test spoofing_detector_test.cc)
add_surveillance_test(surveillance_wash_trade_detector_test wash_trade_detector_test.cc)
add_surveillance_test(surveillance_layering_detector_test layering_detector_test.cc)
add_surveillance_test(surveillance_momentum_detector_test momentum_detector_test.cc)
add_surveillance_test(surveillance_cancel_ratio_detector_test cancel_ratio_detector_test.cc)
add_surveillance_test(surveillance_auction_detector_test auction_detector_test.cc)
add_surveillance_test(surveillance_audit_log_test audit_log_test.cc)
add_surveillance_test(surveillance_offline_rescan_test offline_rescan_test.cc)
add_surveillance_test(surveillance_scenario_accuracy_test scenario_accuracy_test.cc)

add_executable(surveillance_bench bench/surveillance_bench.cc)
set_target_properties(surveillance_bench PROPERTIES CXX_EXTENSIONS OFF)
target_compile_features(surveillance_bench PRIVATE cxx_std_20)
target_link_libraries(
  surveillance_bench
  PRIVATE
    surveillance::engine
    Threads::Threads
)
target_compile_options(
  surveillance_bench
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)
