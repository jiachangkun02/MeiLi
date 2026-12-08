add_executable(ipc_test_peer ipc_test_peer.cpp)
target_link_libraries(ipc_test_peer PRIVATE core_runtime)

add_executable(ipc_tests ipc_test.cpp)
target_link_libraries(ipc_tests PRIVATE core_runtime GTest::gtest_main)
target_compile_definitions(ipc_tests PRIVATE MEILI_IPC_TEST_PEER="$<TARGET_FILE:ipc_test_peer>")
add_dependencies(ipc_tests ipc_test_peer)

include(GoogleTest)
gtest_discover_tests(ipc_tests DISCOVERY_MODE PRE_TEST
    EXTRA_ARGS --gtest_fail_if_no_test_selected PROPERTIES TIMEOUT 10)
