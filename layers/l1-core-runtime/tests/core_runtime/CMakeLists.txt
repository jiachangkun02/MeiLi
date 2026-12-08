add_executable(event_loop_tests event_loop_test.cpp event_loop_shutdown_test.cpp event_loop_wakeup_test.cpp)
target_link_libraries(event_loop_tests PRIVATE core_runtime Threads::Threads GTest::gtest_main)

include(GoogleTest)
gtest_discover_tests(event_loop_tests
    DISCOVERY_MODE PRE_TEST
    EXTRA_ARGS --gtest_fail_if_no_test_selected
    PROPERTIES TIMEOUT 10)
