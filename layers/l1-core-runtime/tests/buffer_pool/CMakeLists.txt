add_executable(buffer_pool_tests buffer_pool_test.cpp)
target_link_libraries(buffer_pool_tests PRIVATE core_runtime GTest::gtest_main Threads::Threads)
include(GoogleTest)
gtest_discover_tests(buffer_pool_tests DISCOVERY_MODE PRE_TEST
    EXTRA_ARGS --gtest_fail_if_no_test_selected PROPERTIES TIMEOUT 10)
