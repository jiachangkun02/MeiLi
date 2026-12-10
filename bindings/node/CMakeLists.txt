find_program(MEILI_NODE_EXECUTABLE NAMES node nodejs)
if(MEILI_NODE_EXECUTABLE)
  get_filename_component(node_path "${MEILI_NODE_EXECUTABLE}" REALPATH)
  get_filename_component(node_bin "${node_path}" DIRECTORY)
endif()
find_path(MEILI_NODE_INCLUDE_DIR node_api.h HINTS "${node_bin}/../include"
          PATH_SUFFIXES node nodejs/src REQUIRED)

# All static objects linked into the loadable module need position-independent code.
set_target_properties(media_contract meili_resampler meili_speech_framer
                      PROPERTIES POSITION_INDEPENDENT_CODE ON)
add_library(meili_speech_node MODULE speech_framer.cpp)
target_compile_definitions(meili_speech_node PRIVATE NAPI_VERSION=8)
target_include_directories(meili_speech_node SYSTEM PRIVATE "${MEILI_NODE_INCLUDE_DIR}")
target_link_libraries(meili_speech_node PRIVATE meili_speech_framer)
set_target_properties(meili_speech_node PROPERTIES PREFIX "" OUTPUT_NAME "meili_speech" SUFFIX ".node")

if(TARGET alsa_playback)
  set_target_properties(alsa_playback PROPERTIES POSITION_INDEPENDENT_CODE ON)
  target_link_libraries(meili_speech_node PRIVATE alsa_playback)
  target_compile_definitions(meili_speech_node PRIVATE MEILI_NODE_PLAYBACK)
endif()

if(MEILI_ENABLE_NODE_CAPTURE)
  find_package(Protobuf REQUIRED)
  set(capture_proto "${CMAKE_CURRENT_SOURCE_DIR}/../proto/capture_control.proto")
  add_custom_command(
      OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/capture_control.pb.cc" "${CMAKE_CURRENT_BINARY_DIR}/capture_control.pb.h"
      COMMAND protobuf::protoc "--proto_path=${CMAKE_CURRENT_SOURCE_DIR}/../proto"
              "--cpp_out=${CMAKE_CURRENT_BINARY_DIR}" "${capture_proto}"
      DEPENDS "${capture_proto}" protobuf::protoc VERBATIM)
  target_sources(meili_speech_node PRIVATE speech_capture.cpp capture_control.cpp
                 "${CMAKE_CURRENT_BINARY_DIR}/capture_control.pb.cc")
  target_include_directories(meili_speech_node PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
  target_compile_definitions(meili_speech_node PRIVATE MEILI_NODE_CAPTURE)
  set_target_properties(alsa_capture PROPERTIES POSITION_INDEPENDENT_CODE ON)
  target_link_libraries(meili_speech_node PRIVATE alsa_capture Threads::Threads protobuf::libprotobuf-lite)
endif()

if(APPLE)
  target_link_options(meili_speech_node PRIVATE "LINKER:-undefined,dynamic_lookup")
elseif(WIN32)
  find_library(MEILI_NODE_IMPORT_LIBRARY node HINTS "${node_bin}" REQUIRED)
  target_link_libraries(meili_speech_node PRIVATE "${MEILI_NODE_IMPORT_LIBRARY}")
endif()

if(BUILD_TESTING)
  if(NOT MEILI_NODE_EXECUTABLE)
    message(FATAL_ERROR "Speech binding tests require a Node.js executable")
  endif()
  add_test(NAME speech_node_binding COMMAND "${CMAKE_COMMAND}" -E env
           "MEILI_SPEECH_ADDON=$<TARGET_FILE:meili_speech_node>" "${MEILI_NODE_EXECUTABLE}"
           --test "${CMAKE_CURRENT_SOURCE_DIR}/tests/speech_framer.test.cjs"
                  "${CMAKE_CURRENT_SOURCE_DIR}/tests/playback_audio.test.ts"
                  "${CMAKE_CURRENT_SOURCE_DIR}/tests/realtime_audio.test.ts")
  if(TARGET alsa_playback)
    add_test(NAME reply_playback_node_binding COMMAND "${CMAKE_COMMAND}" -E env
        "MEILI_SPEECH_ADDON=$<TARGET_FILE:meili_speech_node>" "${MEILI_NODE_EXECUTABLE}"
        --test "${CMAKE_CURRENT_SOURCE_DIR}/tests/reply_playback.test.ts")
    set_tests_properties(reply_playback_node_binding PROPERTIES TIMEOUT 30)
  endif()
  if(MEILI_ENABLE_NODE_CAPTURE)
    add_test(NAME microphone_node_binding COMMAND "${CMAKE_COMMAND}" -E env
        "MEILI_SPEECH_ADDON=$<TARGET_FILE:meili_speech_node>"
        "${MEILI_NODE_EXECUTABLE}" --test "${CMAKE_CURRENT_SOURCE_DIR}/tests/capture_control.test.cjs"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/microphone_capture.test.ts")
    set_tests_properties(microphone_node_binding PROPERTIES TIMEOUT 30)
  endif()
endif()
