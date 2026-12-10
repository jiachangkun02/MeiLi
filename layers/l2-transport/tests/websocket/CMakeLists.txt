add_executable(websocket_tests websocket_test.cpp websocket_peer_test.cpp)
target_link_libraries(websocket_tests PRIVATE meili_websocket Boost::headers Threads::Threads GTest::gtest_main)

include(GoogleTest)
gtest_discover_tests(websocket_tests DISCOVERY_MODE PRE_TEST
    EXTRA_ARGS --gtest_fail_if_no_test_selected PROPERTIES TIMEOUT 15)
add_dependencies(l2_tests websocket_tests)
