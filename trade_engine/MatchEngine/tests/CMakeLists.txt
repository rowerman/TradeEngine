add_executable(
  smoke_test
  trading_common_smoke_test.cc
)

target_link_libraries(
  smoke_test
  PRIVATE
    matchcore::matchcore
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
  spsc_queue_test
  common/spsc_queue_test.cc
)

target_link_libraries(
  spsc_queue_test
  PRIVATE
    matchcore::matchcore
    GTest::gtest_main
)

target_compile_options(
  spsc_queue_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(spsc_queue_test)

add_executable(
  mpsc_queue_test
  common/mpsc_queue_test.cc
)

target_link_libraries(
  mpsc_queue_test
  PRIVATE
    matchcore::matchcore
    GTest::gtest_main
)

target_compile_options(
  mpsc_queue_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(mpsc_queue_test)

add_executable(
  pmr_pool_test
  book/pmr_pool_test.cc
)

target_link_libraries(
  pmr_pool_test
  PRIVATE
    matchcore::matchcore
    GTest::gtest_main
)

target_compile_options(
  pmr_pool_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(pmr_pool_test)

add_executable(
  price_level_test
  book/price_level_test.cc
)

target_link_libraries(
  price_level_test
  PRIVATE
    matchcore::matchcore
    GTest::gtest_main
)

target_compile_options(
  price_level_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(price_level_test)

add_executable(
  flat_index_test
  book/flat_index_test.cc
)

target_link_libraries(
  flat_index_test
  PRIVATE
    matchcore::matchcore
    GTest::gtest_main
)

target_compile_options(
  flat_index_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(flat_index_test)

add_executable(
  order_book_test
  book/order_book_test.cc
)

target_link_libraries(
  order_book_test
  PRIVATE
    matchcore::matchcore
    GTest::gtest_main
)

target_compile_options(
  order_book_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(order_book_test)

add_executable(
  call_auction_test
  call_auction_test.cc
)

target_link_libraries(
  call_auction_test
  PRIVATE
    matchcore::matchcore
    GTest::gtest_main
)

target_compile_options(
  call_auction_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(call_auction_test)

add_executable(
  engine_pipeline_test
  engine/pipeline_test.cc
)

target_link_libraries(
  engine_pipeline_test
  PRIVATE
    matchcore::matchcore
    GTest::gtest_main
)

target_compile_options(
  engine_pipeline_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(engine_pipeline_test)

add_executable(
  trading_session_fsm_test
  session/trading_session_fsm_test.cc
)

target_link_libraries(
  trading_session_fsm_test
  PRIVATE
    matchcore::matchcore
    GTest::gtest_main
)

target_compile_options(
  trading_session_fsm_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(trading_session_fsm_test)

add_executable(
  egress_router_test
  engine/egress_router_test.cc
)

target_link_libraries(
  egress_router_test
  PRIVATE
    matchcore::matchcore
    GTest::gtest_main
)

target_compile_options(
  egress_router_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(egress_router_test)

add_executable(
  kv_snapshot_store_test
  persist/kv_snapshot_store_test.cc
)

target_link_libraries(
  kv_snapshot_store_test
  PRIVATE
    matchcore::matchcore
    GTest::gtest_main
)

target_compile_options(
  kv_snapshot_store_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(kv_snapshot_store_test)

add_executable(
  recovery_loader_test
  persist/recovery_loader_test.cc
)

target_link_libraries(
  recovery_loader_test
  PRIVATE
    matchcore::matchcore
    GTest::gtest_main
)

target_compile_options(
  recovery_loader_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(recovery_loader_test)

find_package(Threads REQUIRED)
add_executable(
  leader_lease_client_test
  ha/leader_lease_client_test.cc
)

target_link_libraries(
  leader_lease_client_test
  PRIVATE
    matchcore::matchcore
    Threads::Threads
    GTest::gtest_main
)

target_compile_options(
  leader_lease_client_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(leader_lease_client_test)

add_executable(
  standby_runner_test
  ha/standby_runner_test.cc
)

target_link_libraries(
  standby_runner_test
  PRIVATE
    matchcore::matchcore
    Threads::Threads
    GTest::gtest_main
)

target_compile_options(
  standby_runner_test
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
)

gtest_discover_tests(standby_runner_test)

if(MATCHCORE_BUILD_RAFTPD_ADAPTER)
  add_executable(
    raft_trade_id_adapter_test
    integration/raft_trade_id_adapter_test.cc
  )

  target_link_libraries(
    raft_trade_id_adapter_test
    PRIVATE
      matchcore::raftpd_adapter
      GTest::gtest_main
  )

  target_compile_options(
    raft_trade_id_adapter_test
    PRIVATE
      -Wall
      -Wextra
      -Wpedantic
      -Werror
  )

  gtest_discover_tests(raft_trade_id_adapter_test)
endif()

if(MATCHCORE_BUILD_RAFTKV_SNAPSHOT)
  add_executable(
    raftkv_snapshot_kv_client_test
    integration/raftkv_snapshot_kv_client_test.cc
  )

  target_link_libraries(
    raftkv_snapshot_kv_client_test
    PRIVATE
      matchcore::raftkv_snapshot
      GTest::gtest_main
  )

  target_compile_options(
    raftkv_snapshot_kv_client_test
    PRIVATE
      -Wall
      -Wextra
      -Wpedantic
      -Werror
  )

  gtest_discover_tests(raftkv_snapshot_kv_client_test)
endif()

if(MATCHCORE_ENABLE_TCMALLOC_LITE)
  add_executable(
    tcmalloc_order_book_test
    book/tcmalloc_order_book_test.cc
  )

  target_link_libraries(
    tcmalloc_order_book_test
    PRIVATE
      matchcore::tcmalloc_lite
      GTest::gtest_main
  )

  target_compile_options(
    tcmalloc_order_book_test
    PRIVATE
      -Wall
      -Wextra
      -Wpedantic
      -Werror
  )

  gtest_discover_tests(tcmalloc_order_book_test)
endif()
