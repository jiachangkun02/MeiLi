add_library(local_ports local_ports.cpp)
target_include_directories(local_ports PRIVATE ../media_contract)
target_link_libraries(local_ports PUBLIC media_contract PRIVATE media_buffer Threads::Threads)
