add_executable(media_buffer_tests bounded_buffer_test.cpp)
target_link_libraries(media_buffer_tests PRIVATE media_buffer)

foreach(case IN ITEMS caps_and_gaps reject_without_eviction wait_and_cancel seal_and_abort
                      failure_and_sideband move_and_parallel_order parallel_reader_and_eviction)
    add_test(NAME media_buffer.${case} COMMAND media_buffer_tests ${case})
    set_tests_properties(media_buffer.${case} PROPERTIES TIMEOUT 5)
endforeach()
