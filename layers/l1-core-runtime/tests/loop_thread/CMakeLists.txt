add_executable(loop_thread_tests loop_thread_test.cpp)
target_link_libraries(loop_thread_tests PRIVATE core_runtime GTest::gtest_main Threads::Threads)
include(GoogleTest)
gtest_discover_tests(loop_thread_tests
    DISCOVERY_MODE PRE_TEST
    EXTRA_ARGS --gtest_fail_if_no_test_selected
    PROPERTIES TIMEOUT 10)
