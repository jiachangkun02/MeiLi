find_path(MEILI_OPUS_INCLUDE_DIR opus/opus.h REQUIRED)
find_library(MEILI_OPUS_LIBRARY NAMES opus REQUIRED)
find_path(MEILI_REM_INCLUDE_DIR rem/rem_g711.h REQUIRED)
# Only the immutable G.711 lookup tables are used. Pull their object from the
# archive when available, so audio-only consumers need no SIP runtime libraries.
find_library(MEILI_REM_LIBRARY NAMES "${CMAKE_STATIC_LIBRARY_PREFIX}rem${CMAKE_STATIC_LIBRARY_SUFFIX}" rem REQUIRED)
add_library(meili_audio_codec audio_codec.cpp)
target_include_directories(meili_audio_codec SYSTEM PRIVATE "${MEILI_OPUS_INCLUDE_DIR}" "${MEILI_REM_INCLUDE_DIR}")
target_link_libraries(meili_audio_codec PUBLIC media_contract PRIVATE "${MEILI_OPUS_LIBRARY}" "${MEILI_REM_LIBRARY}")
if(BUILD_TESTING)
    add_subdirectory(../../tests/audio_codec "${CMAKE_CURRENT_BINARY_DIR}/tests")
endif()
