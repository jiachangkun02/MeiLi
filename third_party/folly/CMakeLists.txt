# Folly v2026.12.07.00 (5b47ae4a27477c59c313c6c2212ddb5665919d69).
# Its installed config does not identify the weekly release. An embedding
# application supplying a target or a package selects the matching build.
option(MEILI_USE_SYSTEM_FOLLY "Use the installed Folly XLOG package instead of the bundled release" OFF)
if(MEILI_USE_SYSTEM_FOLLY AND NOT TARGET Folly::folly_logging_logging)
  find_package(folly CONFIG REQUIRED)
endif()

add_library(meili_xlog INTERFACE)
if(TARGET Folly::folly_logging_logging)
  target_link_libraries(meili_xlog INTERFACE Folly::folly_logging_logging)
  return()
endif()
if(MEILI_USE_SYSTEM_FOLLY)
  message(FATAL_ERROR "The Folly package must export Folly::folly_logging_logging (v2026.12.07.00)")
endif()

include(FetchContent)
# Upstream looks up these dependencies first and fetches the versions in its
# manifests if absent. Supply those same archives for offline configuration.
function(meili_folly_archive name archive sha256)
  FetchContent_Declare(${name}
    URL "${CMAKE_CURRENT_SOURCE_DIR}/${archive}"
    URL_HASH "SHA256=${sha256}")
endfunction()
meili_folly_archive(fmt fmt-12.1.0.tar.gz ea7de4299689e12b6dddd392f9896f08fb0777ac7168897a244a6d6085043fea)
meili_folly_archive(glog glog-3411d58.tar.gz 9763e0361317b83375167ee8a75e3cdf4839231b24f72038953de4f827669b0c)
meili_folly_archive(libevent libevent-4d9b432.tar.gz 9541d012975839fd37d77a1d7ce197f0aa22750d1881efd1865613a0ea3e8e16)
meili_folly_archive(FastFloat fast_float-8.0.0.tar.gz f312f2dc34c61e665f4b132c0307d6f70ad9420185fa831911bc24408acf625d)
meili_folly_archive(meili_folly folly-5b47ae4.tar.gz 4d4e8f45a0019e32c47a77533e2fb3b76e74b1779552db278cba8760e2efd5d9)

# Directory-local settings keep third-party tests and warning policies separate
# from MeiLi and its parent when used via add_subdirectory().
set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
set(BUILD_TESTING OFF)
set(BUILD_TESTS OFF)
set(BUILD_BENCHMARKS OFF)
set(BUILD_SHARED_LIBS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(FOLLY_BUILD_OPENSSL OFF)
set(FOLLY_FETCH_BOOST OFF)
# Folly configures with try_compile probes as well as ordinary targets;
# both must accept upstream warnings, including unused parameters in probes.
enable_language(C)
foreach(language IN ITEMS C CXX)
  if(MSVC)
    string(APPEND CMAKE_${language}_FLAGS " /WX-")
  elseif(CMAKE_${language}_COMPILER_ID MATCHES "GNU|Clang")
    string(APPEND CMAKE_${language}_FLAGS " -Wno-error")
  endif()
endforeach()
FetchContent_MakeAvailable(meili_folly)
target_link_libraries(meili_xlog INTERFACE Folly::folly_logging_logging)
