add_library(meili_websocket websocket.cpp)
target_compile_features(meili_websocket PUBLIC cxx_std_20)
target_include_directories(meili_websocket PUBLIC "${CMAKE_CURRENT_LIST_DIR}/../../include")
target_link_libraries(meili_websocket PRIVATE Boost::headers Threads::Threads)
