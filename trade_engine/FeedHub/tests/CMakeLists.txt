add_executable(
  smoke_test
  smoke_test.cc
)

target_link_libraries(
  smoke_test
  PRIVATE
    feedhub::feedhub
    feedhub_build_options
    GTest::gtest_main
)

include(GoogleTest)
gtest_discover_tests(smoke_test)

add_executable(
  common_double_buffer_test
  common/double_buffer_test.cc
)

target_link_libraries(
  common_double_buffer_test
  PRIVATE
    feedhub::feedhub
    feedhub_build_options
    GTest::gtest_main
)

gtest_discover_tests(common_double_buffer_test)

add_executable(
  matchcore_feed_sink_test
  integration/matchcore_feed_sink_test.cc
)

target_link_libraries(
  matchcore_feed_sink_test
  PRIVATE
    feedhub::feedhub
    feedhub_build_options
    GTest::gtest_main
)

gtest_discover_tests(matchcore_feed_sink_test)

add_executable(
  protocol_decoder_test
  protocol/decoder_test.cc
)

target_link_libraries(
  protocol_decoder_test
  PRIVATE
    feedhub::feedhub
    feedhub_build_options
    GTest::gtest_main
)

gtest_discover_tests(protocol_decoder_test)

add_executable(
  protocol_gap_detector_test
  protocol/gap_detector_test.cc
)

target_link_libraries(
  protocol_gap_detector_test
  PRIVATE
    feedhub::feedhub
    feedhub_build_options
    GTest::gtest_main
)

gtest_discover_tests(protocol_gap_detector_test)

add_executable(
  bus_broadcast_ring_buffer_test
  bus/broadcast_ring_buffer_test.cc
)

target_link_libraries(
  bus_broadcast_ring_buffer_test
  PRIVATE
    feedhub::feedhub
    feedhub_build_options
    GTest::gtest_main
)

gtest_discover_tests(bus_broadcast_ring_buffer_test)

add_executable(
  book_l2_order_book_test
  book/l2_order_book_test.cc
)

target_link_libraries(
  book_l2_order_book_test
  PRIVATE
    feedhub::feedhub
    feedhub_build_options
    GTest::gtest_main
)

gtest_discover_tests(book_l2_order_book_test)

add_executable(
  aggregator_bar_aggregator_test
  aggregator/bar_aggregator_test.cc
)

target_link_libraries(
  aggregator_bar_aggregator_test
  PRIVATE
    feedhub::feedhub
    feedhub_build_options
    GTest::gtest_main
)

gtest_discover_tests(aggregator_bar_aggregator_test)

add_executable(
  recovery_recovery_manager_test
  recovery/recovery_manager_test.cc
)

target_link_libraries(
  recovery_recovery_manager_test
  PRIVATE
    feedhub::feedhub
    feedhub_build_options
    GTest::gtest_main
)

gtest_discover_tests(recovery_recovery_manager_test)

add_executable(
  integration_consumer_recovery_test
  integration/consumer_recovery_test.cc
)

target_link_libraries(
  integration_consumer_recovery_test
  PRIVATE
    feedhub::feedhub
    feedhub_build_options
    GTest::gtest_main
)

gtest_discover_tests(integration_consumer_recovery_test)

add_executable(
  storage_kv_market_store_test
  storage/kv_market_store_test.cc
)

target_link_libraries(
  storage_kv_market_store_test
  PRIVATE
    feedhub::feedhub
    feedhub_build_options
    GTest::gtest_main
)

gtest_discover_tests(storage_kv_market_store_test)

add_executable(
  storage_daily_bar_importer_test
  storage/daily_bar_importer_test.cc
)

target_link_libraries(
  storage_daily_bar_importer_test
  PRIVATE
    feedhub::feedhub
    feedhub_build_options
    GTest::gtest_main
)

gtest_discover_tests(storage_daily_bar_importer_test)

if(FEEDHUB_WITH_KV_STORE)
  add_executable(
    integration_raftkv_market_store_test
    integration/raftkv_market_store_integration_test.cc
  )

  target_link_libraries(
    integration_raftkv_market_store_test
    PRIVATE
      feedhub::raftkv_market_client
      feedhub_raftkv_server_dependencies
      feedhub_build_options
      GTest::gtest_main
  )

  gtest_discover_tests(integration_raftkv_market_store_test)
endif()

if(FEEDHUB_WITH_DUCKDB)
  add_executable(
    integration_ashare_verify_test
    integration/ashare_verify_test.cc
  )

  target_link_libraries(
    integration_ashare_verify_test
    PRIVATE
      feedhub::duckdb_daily_bar_source
      feedhub_build_options
      GTest::gtest_main
  )

  gtest_discover_tests(integration_ashare_verify_test)
endif()

