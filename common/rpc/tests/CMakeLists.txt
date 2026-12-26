add_executable(te_rpc_smoke_test smoke_test.cc)
set_target_properties(te_rpc_smoke_test PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(te_rpc_smoke_test PRIVATE te::rpc)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(te_rpc_smoke_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()

add_executable(te_rpc_protocol_test protocol_test.cc)
set_target_properties(te_rpc_protocol_test PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(te_rpc_protocol_test PRIVATE te::rpc)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(te_rpc_protocol_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()

add_executable(te_rpc_codec_test codec_test.cc)
set_target_properties(te_rpc_codec_test PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(te_rpc_codec_test PRIVATE te::rpc)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(te_rpc_codec_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()

add_executable(te_rpc_event_loop_executor_test event_loop_executor_test.cc)
set_target_properties(te_rpc_event_loop_executor_test PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(te_rpc_event_loop_executor_test PRIVATE te::rpc)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(
        te_rpc_event_loop_executor_test
        PRIVATE -Wall -Wextra -Wpedantic -Werror
    )
endif()

add_executable(
    te_rpc_pending_call_table_test
    pending_call_table_test.cc
)
set_target_properties(
    te_rpc_pending_call_table_test
    PROPERTIES CXX_EXTENSIONS OFF
)
target_link_libraries(
    te_rpc_pending_call_table_test
    PRIVATE te::rpc
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(
        te_rpc_pending_call_table_test
        PRIVATE -Wall -Wextra -Wpedantic -Werror
    )
endif()

add_executable(te_rpc_race_stress_test race_stress_test.cc)
set_target_properties(
    te_rpc_race_stress_test
    PROPERTIES CXX_EXTENSIONS OFF
)
target_link_libraries(
    te_rpc_race_stress_test
    PRIVATE te::rpc
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(
        te_rpc_race_stress_test
        PRIVATE -Wall -Wextra -Wpedantic -Werror
    )
endif()

add_executable(te_rpc_rpc_channel_test rpc_channel_test.cc)
set_target_properties(
    te_rpc_rpc_channel_test
    PROPERTIES CXX_EXTENSIONS OFF
)
target_link_libraries(
    te_rpc_rpc_channel_test
    PRIVATE te::rpc
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(
        te_rpc_rpc_channel_test
        PRIVATE -Wall -Wextra -Wpedantic -Werror
    )
endif()

add_executable(te_rpc_rpc_server_test rpc_server_test.cc)
set_target_properties(
    te_rpc_rpc_server_test
    PROPERTIES CXX_EXTENSIONS OFF
)
target_link_libraries(
    te_rpc_rpc_server_test
    PRIVATE te::rpc
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(
        te_rpc_rpc_server_test
        PRIVATE -Wall -Wextra -Wpedantic -Werror
    )
endif()

add_executable(te_rpc_rpc_client_test rpc_client_test.cc)
set_target_properties(
    te_rpc_rpc_client_test
    PROPERTIES CXX_EXTENSIONS OFF
)
target_link_libraries(
    te_rpc_rpc_client_test
    PRIVATE te::rpc
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(
        te_rpc_rpc_client_test
        PRIVATE -Wall -Wextra -Wpedantic -Werror
    )
endif()

add_executable(
    te_rpc_connection_pool_test
    connection_pool_test.cc
)
set_target_properties(
    te_rpc_connection_pool_test
    PROPERTIES CXX_EXTENSIONS OFF
)
target_link_libraries(
    te_rpc_connection_pool_test
    PRIVATE te::rpc
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(
        te_rpc_connection_pool_test
        PRIVATE -Wall -Wextra -Wpedantic -Werror
    )
endif()

add_executable(
    te_rpc_retry_policy_test
    retry_policy_test.cc
)
set_target_properties(
    te_rpc_retry_policy_test
    PROPERTIES CXX_EXTENSIONS OFF
)
target_link_libraries(
    te_rpc_retry_policy_test
    PRIVATE te::rpc
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(
        te_rpc_retry_policy_test
        PRIVATE -Wall -Wextra -Wpedantic -Werror
    )
endif()

add_executable(
    te_rpc_circuit_breaker_load_balancer_test
    circuit_breaker_load_balancer_test.cc
)
set_target_properties(
    te_rpc_circuit_breaker_load_balancer_test
    PROPERTIES CXX_EXTENSIONS OFF
)
target_link_libraries(
    te_rpc_circuit_breaker_load_balancer_test
    PRIVATE te::rpc
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(
        te_rpc_circuit_breaker_load_balancer_test
        PRIVATE -Wall -Wextra -Wpedantic -Werror
    )
endif()

add_executable(
    te_rpc_cluster_fault_test
    cluster_fault_test.cc
)
set_target_properties(
    te_rpc_cluster_fault_test
    PROPERTIES CXX_EXTENSIONS OFF
)
target_link_libraries(
    te_rpc_cluster_fault_test
    PRIVATE te::rpc
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(
        te_rpc_cluster_fault_test
        PRIVATE -Wall -Wextra -Wpedantic -Werror
    )
endif()

add_executable(
    te_rpc_bench
    bench/rpc_bench.cc
)
set_target_properties(
    te_rpc_bench
    PROPERTIES CXX_EXTENSIONS OFF
)
target_link_libraries(
    te_rpc_bench
    PRIVATE te::rpc
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(
        te_rpc_bench
        PRIVATE -Wall -Wextra -Wpedantic -Werror
    )
endif()

if(TE_RPC_ENABLE_TSAN
   AND CMAKE_SYSTEM_NAME STREQUAL "Linux"
   AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|amd64")
    add_test(
        NAME te_rpc_smoke_test
        COMMAND setarch x86_64 -R $<TARGET_FILE:te_rpc_smoke_test>
    )
    add_test(
        NAME te_rpc_protocol_test
        COMMAND setarch x86_64 -R $<TARGET_FILE:te_rpc_protocol_test>
    )
    add_test(
        NAME te_rpc_codec_test
        COMMAND setarch x86_64 -R $<TARGET_FILE:te_rpc_codec_test>
    )
    add_test(
        NAME te_rpc_event_loop_executor_test
        COMMAND setarch x86_64 -R $<TARGET_FILE:te_rpc_event_loop_executor_test>
    )
    add_test(
        NAME te_rpc_pending_call_table_test
        COMMAND setarch x86_64 -R $<TARGET_FILE:te_rpc_pending_call_table_test>
    )
    add_test(
        NAME te_rpc_race_stress_test
        COMMAND setarch x86_64 -R $<TARGET_FILE:te_rpc_race_stress_test>
    )
    add_test(
        NAME te_rpc_rpc_channel_test
        COMMAND setarch x86_64 -R $<TARGET_FILE:te_rpc_rpc_channel_test>
    )
    add_test(
        NAME te_rpc_rpc_server_test
        COMMAND setarch x86_64 -R $<TARGET_FILE:te_rpc_rpc_server_test>
    )
    add_test(
        NAME te_rpc_rpc_client_test
        COMMAND setarch x86_64 -R $<TARGET_FILE:te_rpc_rpc_client_test>
    )
    add_test(
        NAME te_rpc_connection_pool_test
        COMMAND setarch x86_64 -R $<TARGET_FILE:te_rpc_connection_pool_test>
    )
    add_test(
        NAME te_rpc_retry_policy_test
        COMMAND setarch x86_64 -R $<TARGET_FILE:te_rpc_retry_policy_test>
    )
    add_test(
        NAME te_rpc_circuit_breaker_load_balancer_test
        COMMAND
            setarch x86_64 -R
            $<TARGET_FILE:te_rpc_circuit_breaker_load_balancer_test>
    )
    add_test(
        NAME te_rpc_cluster_fault_test
        COMMAND setarch x86_64 -R $<TARGET_FILE:te_rpc_cluster_fault_test>
    )
else()
    add_test(NAME te_rpc_smoke_test COMMAND te_rpc_smoke_test)
    add_test(NAME te_rpc_protocol_test COMMAND te_rpc_protocol_test)
    add_test(NAME te_rpc_codec_test COMMAND te_rpc_codec_test)
    add_test(
        NAME te_rpc_event_loop_executor_test
        COMMAND te_rpc_event_loop_executor_test
    )
    add_test(
        NAME te_rpc_pending_call_table_test
        COMMAND te_rpc_pending_call_table_test
    )
    add_test(
        NAME te_rpc_race_stress_test
        COMMAND te_rpc_race_stress_test
    )
    add_test(
        NAME te_rpc_rpc_channel_test
        COMMAND te_rpc_rpc_channel_test
    )
    add_test(
        NAME te_rpc_rpc_server_test
        COMMAND te_rpc_rpc_server_test
    )
    add_test(
        NAME te_rpc_rpc_client_test
        COMMAND te_rpc_rpc_client_test
    )
    add_test(
        NAME te_rpc_connection_pool_test
        COMMAND te_rpc_connection_pool_test
    )
    add_test(
        NAME te_rpc_retry_policy_test
        COMMAND te_rpc_retry_policy_test
    )
    add_test(
        NAME te_rpc_circuit_breaker_load_balancer_test
        COMMAND te_rpc_circuit_breaker_load_balancer_test
    )
    add_test(
        NAME te_rpc_cluster_fault_test
        COMMAND te_rpc_cluster_fault_test
    )
endif()
