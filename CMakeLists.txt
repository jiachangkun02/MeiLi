cmake_minimum_required(VERSION 3.26)
project(realtime_media_core VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
find_package(Threads REQUIRED)
include(CTest)

if(BUILD_TESTING)
  add_subdirectory(third_party/googletest)
endif()

add_library(rigtorp_spscqueue INTERFACE)
target_include_directories(rigtorp_spscqueue SYSTEM INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/rigtorp-spscqueue/include")

add_subdirectory(third_party/boost-pool)
add_subdirectory(third_party/folly EXCLUDE_FROM_ALL SYSTEM)
add_subdirectory(layers/l1-core-runtime)
add_subdirectory(layers/l2-transport)
add_subdirectory(layers/l3-media-engine)

option(MEILI_ENABLE_NODE_BINDING "Build the Node-API speech audio binding" OFF)
option(MEILI_ENABLE_NODE_CAPTURE "Include ALSA microphone capture and Protobuf controls in the Node binding" OFF)
if(MEILI_ENABLE_NODE_CAPTURE AND (NOT MEILI_ENABLE_NODE_BINDING OR NOT TARGET alsa_capture))
  message(FATAL_ERROR "Node microphone capture requires MEILI_ENABLE_NODE_BINDING and MEILI_ENABLE_ALSA")
endif()
if(MEILI_ENABLE_NODE_BINDING)
  if(NOT TARGET meili_speech_framer)
    message(FATAL_ERROR "Enable MEILI_ENABLE_RESAMPLER to build the speech audio binding")
  endif()
  add_subdirectory(bindings/node)
  if(BUILD_TESTING)
    find_program(MEILI_NODE_EXECUTABLE NAMES node REQUIRED)
    execute_process(COMMAND "${MEILI_NODE_EXECUTABLE}" -p "process.versions.node"
        OUTPUT_VARIABLE node_version OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
    if(node_version VERSION_LESS 24)
      message(FATAL_ERROR "L4 speech tests require Node.js 24 or newer (found ${node_version})")
    endif()
    foreach(test_name IN ITEMS native_asr native_tts native_realtime openai_realtime openai_realtime_turns)
      add_test(NAME l4.${test_name} COMMAND ${CMAKE_COMMAND} -E env
          "MEILI_SPEECH_ADDON=$<TARGET_FILE:meili_speech_node>"
          "${MEILI_NODE_EXECUTABLE}" --test
          "${CMAKE_CURRENT_SOURCE_DIR}/layers/l4-model-interface/tests/${test_name}.test.ts")
      set_tests_properties(l4.${test_name} PROPERTIES TIMEOUT 30)
    endforeach()
  endif()
endif()
