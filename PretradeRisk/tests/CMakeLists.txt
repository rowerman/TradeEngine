add_executable(
  smoke_test
  smoke_test.cc
)

target_link_libraries(
  smoke_test
  PRIVATE
    riskgate::riskgate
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

add_executable(
  double_buffer_test
  common/double_buffer_test.cc
)

target_link_libraries(
  double_buffer_test
  PRIVATE
    riskgate::riskgate
    GTest::gtest_main
)

target_compile_options(
  double_buffer_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_executable(
  config_kv_store_test
  gateway/config_kv_store_test.cc
)

target_link_libraries(
  config_kv_store_test
  PRIVATE
    riskgate::riskgate
    GTest::gtest_main
)

target_compile_options(
  config_kv_store_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_executable(
  sliding_window_test
  common/sliding_window_test.cc
)

target_link_libraries(
  sliding_window_test
  PRIVATE
    riskgate::riskgate
    GTest::gtest_main
)

target_compile_options(
  sliding_window_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_executable(
  pipeline_test
  rules/pipeline_test.cc
)

target_link_libraries(
  pipeline_test
  PRIVATE
    riskgate::riskgate
    GTest::gtest_main
)

target_compile_options(
  pipeline_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_executable(
  price_limit_rule_test
  rules/price_limit_rule_test.cc
)

target_link_libraries(
  price_limit_rule_test
  PRIVATE
    riskgate::riskgate
    GTest::gtest_main
)

target_compile_options(
  price_limit_rule_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_executable(
  stp_rule_test
  rules/stp_rule_test.cc
)

target_link_libraries(
  stp_rule_test
  PRIVATE
    riskgate::riskgate
    GTest::gtest_main
)

target_compile_options(
  stp_rule_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_executable(
  rate_limit_rule_test
  rules/rate_limit_rule_test.cc
)

target_link_libraries(
  rate_limit_rule_test
  PRIVATE
    riskgate::riskgate
    GTest::gtest_main
)

target_compile_options(
  rate_limit_rule_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_executable(
  extended_rules_test
  extended_rules_test.cc
)

target_link_libraries(
  extended_rules_test
  PRIVATE
    riskgate::riskgate
    GTest::gtest_main
)

target_compile_options(
  extended_rules_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_executable(
  balance_rule_test
  rules/balance_rule_test.cc
)

target_link_libraries(
  balance_rule_test
  PRIVATE
    riskgate::riskgate
    GTest::gtest_main
)

target_compile_options(
  balance_rule_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_executable(
  account_context_test
  account/account_context_test.cc
)

target_link_libraries(
  account_context_test
  PRIVATE
    riskgate::riskgate
    GTest::gtest_main
)

target_compile_options(
  account_context_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_executable(
  risk_shard_test
  account/risk_shard_test.cc
)

target_link_libraries(
  risk_shard_test
  PRIVATE
    riskgate::riskgate
    GTest::gtest_main
)

target_compile_options(
  risk_shard_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_executable(
  risk_gateway_test
  gateway/risk_gateway_test.cc
)

target_link_libraries(
  risk_gateway_test
  PRIVATE
    riskgate::riskgate
    GTest::gtest_main
)

target_compile_options(
  risk_gateway_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

add_executable(
  matchcore_event_adapter_test
  integration/matchcore_event_adapter_test.cc
)

target_link_libraries(
  matchcore_event_adapter_test
  PRIVATE
    riskgate::riskgate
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

add_executable(
  pipeline_bench
  bench/pipeline_bench.cc
)

target_link_libraries(
  pipeline_bench
  PRIVATE
    riskgate::riskgate
)

target_compile_options(
  pipeline_bench
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(
    pipeline_bench
    PRIVATE
      -O3
      -DNDEBUG
      -fno-devirtualize
      -fno-devirtualize-speculatively
  )
endif()

include(GoogleTest)
gtest_discover_tests(account_context_test)
gtest_discover_tests(balance_rule_test)
gtest_discover_tests(double_buffer_test)
gtest_discover_tests(config_kv_store_test)
gtest_discover_tests(extended_rules_test)
gtest_discover_tests(matchcore_event_adapter_test)
gtest_discover_tests(pipeline_test)
gtest_discover_tests(price_limit_rule_test)
gtest_discover_tests(rate_limit_rule_test)
gtest_discover_tests(risk_gateway_test)
gtest_discover_tests(risk_shard_test)
gtest_discover_tests(sliding_window_test)
gtest_discover_tests(smoke_test)
gtest_discover_tests(stp_rule_test)
