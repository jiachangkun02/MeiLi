# Upstream v1.18.0 (063de7e9578f82b369302001269680b4b1553359).
# Keep a local release archive so clean test builds also work offline.
include(FetchContent)
set(BUILD_GMOCK OFF)
set(INSTALL_GTEST OFF)
FetchContent_Declare(googletest
  URL "${CMAKE_CURRENT_SOURCE_DIR}/googletest-1.18.0.tar.gz"
  URL_HASH SHA256=6e3191c1455468b3fc35a417fb565c1c5071aee1b7e7f85e30cf48a98d37d8b5)
FetchContent_MakeAvailable(googletest)
