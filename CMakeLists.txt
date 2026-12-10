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
add_subdirectory(layers/l1-core-runtime)
add_subdirectory(layers/l2-transport)
