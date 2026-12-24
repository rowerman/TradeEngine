add_executable(te_net_smoke_test smoke_test.cc)
target_link_libraries(te_net_smoke_test PRIVATE te::net)
target_compile_options(te_net_smoke_test PRIVATE -Wall -Wextra -Wpedantic -Werror)

if(TE_NET_ENABLE_TSAN)
    add_test(NAME te_net_smoke_test COMMAND setarch x86_64 -R $<TARGET_FILE:te_net_smoke_test>)
else()
    add_test(NAME te_net_smoke_test COMMAND te_net_smoke_test)
endif()

add_executable(te_net_timestamp_test base/timestamp_test.cc)
set_target_properties(te_net_timestamp_test PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(te_net_timestamp_test PRIVATE te::net)
target_compile_options(te_net_timestamp_test PRIVATE -Wall -Wextra -Wpedantic -Werror)

if(TE_NET_ENABLE_TSAN)
    add_test(NAME te_net_timestamp_test COMMAND setarch x86_64 -R $<TARGET_FILE:te_net_timestamp_test>)
else()
    add_test(NAME te_net_timestamp_test COMMAND te_net_timestamp_test)
endif()

add_executable(te_net_thread_test base/thread_test.cc)
set_target_properties(te_net_thread_test PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(te_net_thread_test PRIVATE te::net)
target_compile_options(te_net_thread_test PRIVATE -Wall -Wextra -Wpedantic -Werror)

if(TE_NET_ENABLE_TSAN)
    add_test(NAME te_net_thread_test COMMAND setarch x86_64 -R $<TARGET_FILE:te_net_thread_test>)
else()
    add_test(NAME te_net_thread_test COMMAND te_net_thread_test)
endif()

add_executable(te_net_logging_test base/logging_test.cc)
set_target_properties(te_net_logging_test PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(te_net_logging_test PRIVATE te::net)
target_compile_options(te_net_logging_test PRIVATE -Wall -Wextra -Wpedantic -Werror)

if(TE_NET_ENABLE_TSAN)
    add_test(NAME te_net_logging_test COMMAND setarch x86_64 -R $<TARGET_FILE:te_net_logging_test>)
else()
    add_test(NAME te_net_logging_test COMMAND te_net_logging_test)
endif()

add_executable(te_net_utilities_test base/utilities_test.cc)
set_target_properties(te_net_utilities_test PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(te_net_utilities_test PRIVATE te::net)
target_compile_options(te_net_utilities_test PRIVATE -Wall -Wextra -Wpedantic -Werror)

if(TE_NET_ENABLE_TSAN)
    add_test(NAME te_net_utilities_test COMMAND setarch x86_64 -R $<TARGET_FILE:te_net_utilities_test>)
else()
    add_test(NAME te_net_utilities_test COMMAND te_net_utilities_test)
endif()

add_executable(te_net_thread_pool_test base/thread_pool_test.cc)
set_target_properties(te_net_thread_pool_test PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(te_net_thread_pool_test PRIVATE te::net)
target_compile_options(te_net_thread_pool_test PRIVATE -Wall -Wextra -Wpedantic -Werror)

if(TE_NET_ENABLE_TSAN)
    add_test(NAME te_net_thread_pool_test COMMAND setarch x86_64 -R $<TARGET_FILE:te_net_thread_pool_test>)
else()
    add_test(NAME te_net_thread_pool_test COMMAND te_net_thread_pool_test)
endif()

add_executable(te_net_async_logging_test base/async_logging_test.cc)
set_target_properties(te_net_async_logging_test PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(te_net_async_logging_test PRIVATE te::net)
target_compile_options(te_net_async_logging_test PRIVATE -Wall -Wextra -Wpedantic -Werror)

if(TE_NET_ENABLE_TSAN)
    add_test(NAME te_net_async_logging_test COMMAND setarch x86_64 -R $<TARGET_FILE:te_net_async_logging_test>)
else()
    add_test(NAME te_net_async_logging_test COMMAND te_net_async_logging_test)
endif()

add_executable(te_net_inet_address_test net/inet_address_test.cc)
set_target_properties(te_net_inet_address_test PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(te_net_inet_address_test PRIVATE te::net)
target_compile_options(te_net_inet_address_test PRIVATE -Wall -Wextra -Wpedantic -Werror)

if(TE_NET_ENABLE_TSAN)
    add_test(NAME te_net_inet_address_test COMMAND setarch x86_64 -R $<TARGET_FILE:te_net_inet_address_test>)
else()
    add_test(NAME te_net_inet_address_test COMMAND te_net_inet_address_test)
endif()

add_executable(te_net_socket_test net/socket_test.cc)
set_target_properties(te_net_socket_test PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(te_net_socket_test PRIVATE te::net)
target_compile_options(te_net_socket_test PRIVATE -Wall -Wextra -Wpedantic -Werror)

if(TE_NET_ENABLE_TSAN)
    add_test(NAME te_net_socket_test COMMAND setarch x86_64 -R $<TARGET_FILE:te_net_socket_test>)
else()
    add_test(NAME te_net_socket_test COMMAND te_net_socket_test)
endif()

# Future tests may use GoogleTest; smoke_test stays framework-free for standalone builds.
