add_executable(alsa_capture_tests alsa_capture_test.cpp)
target_link_libraries(alsa_capture_tests PRIVATE alsa_capture alsa_playback)
target_compile_definitions(alsa_capture_tests PRIVATE MEILI_CAPTURE_TEST_CONFIG="${CMAKE_CURRENT_SOURCE_DIR}/capture-pcm.conf")

# The linker intercepts selected ALSA calls only in this executable. The public
# capture-to-playback test above links the production libraries.
add_executable(alsa_capture_fault_tests alsa_capture_fault_test.cpp
    "${CMAKE_CURRENT_LIST_DIR}/../../src/alsa_capture/alsa_capture.cpp")
target_compile_features(alsa_capture_fault_tests PRIVATE cxx_std_20)
target_include_directories(alsa_capture_fault_tests PRIVATE "${CMAKE_CURRENT_LIST_DIR}/../../include")
target_link_libraries(alsa_capture_fault_tests PRIVATE ALSA::ALSA)
target_link_options(alsa_capture_fault_tests PRIVATE
    "LINKER:--wrap=snd_pcm_open"
    "LINKER:--wrap=snd_pcm_readi" "LINKER:--wrap=snd_pcm_set_params" "LINKER:--wrap=snd_pcm_close")

include(GoogleTest)
foreach(target IN ITEMS alsa_capture_tests alsa_capture_fault_tests)
  target_link_libraries(${target} PRIVATE GTest::gtest_main)
  gtest_discover_tests(${target} DISCOVERY_MODE PRE_TEST
      EXTRA_ARGS --gtest_fail_if_no_test_selected PROPERTIES TIMEOUT 10)
endforeach()
add_dependencies(l2_tests alsa_capture_tests alsa_capture_fault_tests)
