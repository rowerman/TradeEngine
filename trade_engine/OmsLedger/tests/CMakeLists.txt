add_executable(
  smoke_test
  smoke_test.cc
)

target_link_libraries(
  smoke_test
  PRIVATE
    omsledger::omsledger
    GTest::gtest_main
)

target_compile_options(
  smoke_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

include(GoogleTest)
gtest_discover_tests(smoke_test)

add_executable(
  order_state_test
  state/order_state_test.cc
)

target_link_libraries(
  order_state_test
  PRIVATE
    omsledger::omsledger
    GTest::gtest_main
)

target_compile_options(
  order_state_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(order_state_test)

add_executable(
  state_machine_test
  state/state_machine_test.cc
)

target_link_libraries(
  state_machine_test
  PRIVATE
    omsledger::omsledger
    GTest::gtest_main
)

target_compile_options(
  state_machine_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(state_machine_test)

add_executable(
  idempotency_test
  state/idempotency_test.cc
)

target_link_libraries(
  idempotency_test
  PRIVATE
    omsledger::omsledger
    GTest::gtest_main
)

target_compile_options(
  idempotency_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(idempotency_test)

add_executable(
  risk_awaiter_test
  coro/risk_awaiter_test.cc
)

target_link_libraries(
  risk_awaiter_test
  PRIVATE
    omsledger::omsledger
    GTest::gtest_main
)

target_compile_options(
  risk_awaiter_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(risk_awaiter_test)

add_executable(
  order_pipeline_test
  coro/order_pipeline_test.cc
)

target_link_libraries(
  order_pipeline_test
  PRIVATE
    omsledger::omsledger
    GTest::gtest_main
)

target_compile_options(
  order_pipeline_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(order_pipeline_test)

add_executable(
  report_dispatcher_test
  coro/report_dispatcher_test.cc
)

target_link_libraries(
  report_dispatcher_test
  PRIVATE
    omsledger::omsledger
    GTest::gtest_main
)

target_compile_options(
  report_dispatcher_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(report_dispatcher_test)

add_executable(
  matchcore_event_adapter_test
  integration/matchcore_event_adapter_test.cc
)

target_link_libraries(
  matchcore_event_adapter_test
  PRIVATE
    omsledger::omsledger
    GTest::gtest_main
)

target_compile_options(
  matchcore_event_adapter_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(matchcore_event_adapter_test)

add_executable(
  settlement_engine_test
  clearing/settlement_engine_test.cc
)

target_link_libraries(
  settlement_engine_test
  PRIVATE
    omsledger::omsledger
    GTest::gtest_main
)

target_compile_options(
  settlement_engine_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(settlement_engine_test)

add_executable(
  ledger_working_order_store_test
  storage/ledger_working_order_store_test.cc
)

target_link_libraries(
  ledger_working_order_store_test
  PRIVATE
    omsledger::omsledger
    GTest::gtest_main
)

target_compile_options(
  ledger_working_order_store_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(ledger_working_order_store_test)

add_executable(
  async_persistence_worker_test
  storage/async_persistence_worker_test.cc
)

target_link_libraries(
  async_persistence_worker_test
  PRIVATE
    omsledger::omsledger
    GTest::gtest_main
)

target_compile_options(
  async_persistence_worker_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(async_persistence_worker_test)

add_executable(
  eod_reconciler_test
  clearing/eod_reconciler_test.cc
)

target_link_libraries(
  eod_reconciler_test
  PRIVATE
    omsledger::omsledger
    GTest::gtest_main
)

target_compile_options(
  eod_reconciler_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(eod_reconciler_test)

if(NOT TARGET riskgate::riskgate)
  set(omsledger_saved_build_testing "${BUILD_TESTING}")
  set(RISKGATE_ENABLE_ASAN "${OMSLEDGER_ENABLE_ASAN}")
  set(RISKGATE_ENABLE_TSAN "${OMSLEDGER_ENABLE_TSAN}")
  set(BUILD_TESTING OFF)
  add_subdirectory(
    "${OMSLEDGER_RISKGATE_SOURCE_DIR}"
    "${CMAKE_BINARY_DIR}/_deps/riskgate"
    EXCLUDE_FROM_ALL
  )
  set(BUILD_TESTING "${omsledger_saved_build_testing}")
endif()

add_executable(
  state_exporter_test
  clearing/state_exporter_test.cc
)

target_link_libraries(
  state_exporter_test
  PRIVATE
    omsledger::omsledger
    riskgate::riskgate
    GTest::gtest_main
)

target_compile_options(
  state_exporter_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(state_exporter_test)

add_executable(
  settlement_engine_integration_test
  integration/settlement_engine_integration_test.cc
)

target_link_libraries(
  settlement_engine_integration_test
  PRIVATE
    omsledger::omsledger
)

target_compile_options(
  settlement_engine_integration_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

if(OMSLEDGER_ENABLE_FULL_CLUSTER_TEST)
  add_test(
    NAME settlement_cluster_integration
    COMMAND
      bash
      "${CMAKE_CURRENT_SOURCE_DIR}/integration/run_settlement_cluster.sh"
  )
  set_tests_properties(
    settlement_cluster_integration
    PROPERTIES
      LABELS "integration"
      RUN_SERIAL TRUE
      TIMEOUT 900
  )
endif()
