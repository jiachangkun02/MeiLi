add_executable(alsa_playback_tests alsa_playback_test.cpp)
target_link_libraries(alsa_playback_tests PRIVATE alsa_playback)

# Link the production translation unit here so fault injection also works when
# the normal library is shared. The other executable uses the unmodified library.
add_executable(alsa_playback_fault_tests alsa_failure_test.cpp "${CMAKE_CURRENT_LIST_DIR}/../../src/alsa_playback/alsa_playback.cpp")
target_include_directories(alsa_playback_fault_tests PRIVATE "${CMAKE_CURRENT_LIST_DIR}/../../include")
target_link_libraries(alsa_playback_fault_tests PRIVATE ALSA::ALSA)
target_link_options(alsa_playback_fault_tests PRIVATE
    "LINKER:--wrap=snd_pcm_writei" "LINKER:--wrap=snd_pcm_drain"
    "LINKER:--wrap=snd_pcm_drop" "LINKER:--wrap=snd_pcm_close" "LINKER:--wrap=snd_pcm_delay")

include(GoogleTest)
foreach(target IN ITEMS alsa_playback_tests alsa_playback_fault_tests)
  target_link_libraries(${target} PRIVATE GTest::gtest_main)
  gtest_discover_tests(${target} DISCOVERY_MODE PRE_TEST EXTRA_ARGS --gtest_fail_if_no_test_selected PROPERTIES TIMEOUT 10)
endforeach()

add_dependencies(l2_tests alsa_playback_tests alsa_playback_fault_tests)
