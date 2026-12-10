add_library(media_session session.cpp)
target_link_libraries(media_session PUBLIC media_contract media_buffer Threads::Threads PRIVATE meili_xlog)
