add_library(alsa_capture alsa_capture.cpp)
target_compile_features(alsa_capture PUBLIC cxx_std_20)
target_include_directories(alsa_capture PUBLIC "${CMAKE_CURRENT_LIST_DIR}/../../include")
target_link_libraries(alsa_capture PRIVATE ALSA::ALSA)

if(BUILD_TESTING)
  add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/../../tests/alsa_capture" "${CMAKE_CURRENT_BINARY_DIR}/tests")
endif()
