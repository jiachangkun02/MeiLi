add_executable(local_ports_tests local_ports_test.cpp)
target_link_libraries(local_ports_tests PRIVATE local_ports Threads::Threads)

foreach(case IN ITEMS borrowed ingress egress notification_close input_queue_stats output_queue_stats)
  add_test(NAME local_ports_${case} COMMAND local_ports_tests ${case})
  set_tests_properties(local_ports_${case} PROPERTIES TIMEOUT 10)
endforeach()
