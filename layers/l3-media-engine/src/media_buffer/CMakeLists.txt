add_library(media_buffer bounded_buffer.cpp)
target_include_directories(media_buffer PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_features(media_buffer PUBLIC cxx_std_20)
target_link_libraries(media_buffer PUBLIC media_contract Threads::Threads PRIVATE rigtorp_spscqueue)
