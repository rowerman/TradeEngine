add_executable(
  trading_runtime_test
  runtime/trading_runtime_test.cc
)

target_link_libraries(
  trading_runtime_test
  PRIVATE
    tradebridge::runtime
    GTest::gtest_main
)

target_compile_options(
  trading_runtime_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_test(NAME trading_runtime_test COMMAND trading_runtime_test)
set_tests_properties(
  trading_runtime_test
  PROPERTIES
    ENVIRONMENT
      "TRADEBRIDGE_RESULT_FILE=${CMAKE_CURRENT_SOURCE_DIR}/../results/20261210-1.json"
    TIMEOUT 120
)

add_executable(
  fast_journal_runtime_test
  runtime/fast_journal_runtime_test.cc
)

target_link_libraries(
  fast_journal_runtime_test
  PRIVATE
    tradebridge::runtime
    GTest::gtest_main
)

target_compile_options(
  fast_journal_runtime_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_test(
  NAME fast_journal_runtime_test
  COMMAND fast_journal_runtime_test
)
set_tests_properties(
  fast_journal_runtime_test
  PROPERTIES
    ENVIRONMENT
      "TRADEBRIDGE_F43_RESULT_FILE=${CMAKE_CURRENT_SOURCE_DIR}/../results/20261217-f43.json"
    TIMEOUT 180
)

add_executable(
  runtime_traits_test
  runtime/runtime_traits_test.cc
)

target_link_libraries(
  runtime_traits_test
  PRIVATE
    tradebridge::runtime
    GTest::gtest_main
)

target_compile_options(
  runtime_traits_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_test(NAME runtime_traits_test COMMAND runtime_traits_test)

add_executable(
  feed_bridge_test
  runtime/feed_bridge_test.cc
)

target_link_libraries(
  feed_bridge_test
  PRIVATE
    tradebridge::runtime
    GTest::gtest_main
)

target_compile_options(
  feed_bridge_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_test(NAME feed_bridge_test COMMAND feed_bridge_test)
set_tests_properties(
  feed_bridge_test
  PROPERTIES
    ENVIRONMENT
      "TRADEBRIDGE_F1_2_RESULT_FILE=${CMAKE_CURRENT_SOURCE_DIR}/../results/20261210-2.json;TRADEBRIDGE_RESULT_SUFFIX=normal"
    TIMEOUT 180
)

add_executable(
  recovery_orchestrator_test
  runtime/recovery_orchestrator_test.cc
)

target_link_libraries(
  recovery_orchestrator_test
  PRIVATE
    tradebridge::runtime
    GTest::gtest_main
)

target_compile_options(
  recovery_orchestrator_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_test(NAME recovery_orchestrator_test COMMAND recovery_orchestrator_test)
set_tests_properties(
  recovery_orchestrator_test
  PROPERTIES
    ENVIRONMENT
      "TRADEBRIDGE_F3_1_RESULT_FILE=${CMAKE_CURRENT_SOURCE_DIR}/../results/20261210-5.json"
    TIMEOUT 120
)

add_executable(
  ashare_replay_driver_test
  replay/ashare_replay_driver_test.cc
)

target_link_libraries(
  ashare_replay_driver_test
  PRIVATE
    tradebridge::replay
    GTest::gtest_main
)

target_compile_options(
  ashare_replay_driver_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_test(NAME ashare_replay_driver_test COMMAND ashare_replay_driver_test)
set_tests_properties(
  ashare_replay_driver_test
  PROPERTIES
    ENVIRONMENT
      "TRADEBRIDGE_F2_1_RESULT_FILE=${CMAKE_CURRENT_SOURCE_DIR}/../results/20261210-3.json"
    TIMEOUT 180
)

add_executable(
  session_auction_integration_test
  session_auction_integration_test.cc
)

target_link_libraries(
  session_auction_integration_test
  PRIVATE
    tradebridge::replay
    tradebridge::audit
    GTest::gtest_main
)

target_compile_options(
  session_auction_integration_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_test(
  NAME session_auction_integration_test
  COMMAND session_auction_integration_test
)
set_tests_properties(
  session_auction_integration_test
  PROPERTIES
    ENVIRONMENT
      "TRADEBRIDGE_F3_4_RESULT_FILE=${CMAKE_CURRENT_SOURCE_DIR}/../results/20261216-f34.json"
    TIMEOUT 180
)

add_executable(
  system_invariant_auditor_test
  audit/system_invariant_auditor_test.cc
)

target_link_libraries(
  system_invariant_auditor_test
  PRIVATE
    tradebridge::audit
    GTest::gtest_main
)

target_compile_options(
  system_invariant_auditor_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_test(
  NAME system_invariant_auditor_test
  COMMAND system_invariant_auditor_test
)
set_tests_properties(
  system_invariant_auditor_test
  PROPERTIES
    ENVIRONMENT
      "TRADEBRIDGE_F2_2_RESULT_FILE=${CMAKE_CURRENT_SOURCE_DIR}/../results/20261210-4.json"
    TIMEOUT 300
)

add_executable(
  full_cluster_chaos_test
  chaos/full_cluster_chaos_test.cc
)

target_link_libraries(
  full_cluster_chaos_test
  PRIVATE
    tradebridge::runtime
    GTest::gtest_main
)

target_compile_options(
  full_cluster_chaos_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_test(
  NAME full_cluster_chaos_test
  COMMAND full_cluster_chaos_test
)
set_tests_properties(
  full_cluster_chaos_test
  PROPERTIES
    TIMEOUT 120
)

if(TRADEBRIDGE_ENABLE_TELEMETRY)
  add_executable(
    telemetry_integration_test
    telemetry_integration_test.cc
  )

  target_link_libraries(
    telemetry_integration_test
    PRIVATE
      feedhub_duckdb_daily_bar_source
      GTest::gtest_main
  )
  target_include_directories(
    telemetry_integration_test
    SYSTEM PRIVATE
      "${FEEDHUB_DUCKDB_INCLUDE_DIR}"
  )

  target_compile_options(
    telemetry_integration_test
    PRIVATE
      -Wall
      -Wextra
      -Wpedantic
      -Werror
  )

  add_test(
    NAME telemetry_integration_test
    COMMAND telemetry_integration_test
  )
  set_tests_properties(
    telemetry_integration_test
    PROPERTIES
      LABELS integration
      RUN_SERIAL TRUE
      TIMEOUT 180
  )
endif()

add_executable(
  ha_failover_chaos_test
  ha_failover_chaos_test.cc
)

target_link_libraries(
  ha_failover_chaos_test
  PRIVATE
    tradebridge::runtime
    matchcore::matchcore
    GTest::gtest_main
)

target_compile_options(
  ha_failover_chaos_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_test(
  NAME ha_failover_chaos_test
  COMMAND ha_failover_chaos_test
)
set_tests_properties(
  ha_failover_chaos_test
  PROPERTIES
    TIMEOUT 60
)
