add_library(alsa_playback alsa_playback.cpp)
target_compile_features(alsa_playback PUBLIC cxx_std_20)
target_include_directories(alsa_playback PUBLIC "${CMAKE_CURRENT_LIST_DIR}/../../include")
target_link_libraries(alsa_playback PRIVATE ALSA::ALSA)

if(BUILD_TESTING)
  add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/../../tests/alsa_playback" "${CMAKE_CURRENT_BINARY_DIR}/tests")
endif()
