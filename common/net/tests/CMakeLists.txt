add_executable(te_net_smoke_test smoke_test.cc)
target_link_libraries(te_net_smoke_test PRIVATE te::net)
target_compile_options(te_net_smoke_test PRIVATE -Wall -Wextra -Wpedantic -Werror)

if(TE_NET_ENABLE_TSAN)
    add_test(NAME te_net_smoke_test COMMAND setarch x86_64 -R $<TARGET_FILE:te_net_smoke_test>)
else()
    add_test(NAME te_net_smoke_test COMMAND te_net_smoke_test)
endif()

# Future tests may use GoogleTest; smoke_test stays framework-free for standalone builds.
